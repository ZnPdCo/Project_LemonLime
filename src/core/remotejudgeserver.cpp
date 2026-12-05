/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "core/remotejudgeserver.h"

#include "base/settings.h"
#include "core/distributedjudgeprotocol.h"
#include "core/task.h"

#include <QAbstractSocket>
#include <QHostAddress>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QSysInfo>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>

struct RemoteJudgeServer::Worker {
	QTcpSocket *socket = nullptr;
	QByteArray buffer;
	QString name;
	QString address;
	QSet<int> jobs;
	int slotCount = 1;
	bool ready = false;
};

struct RemoteJudgeServer::Job {
	Worker *worker = nullptr;
	QString contestant;
	int taskIndex = -1;
	bool canceled = false;
};

RemoteJudgeServer::RemoteJudgeServer(QObject *parent) : QObject(parent) {
	connect(&tcpServer, &QTcpServer::newConnection, this, &RemoteJudgeServer::acceptConnections);
}

RemoteJudgeServer::~RemoteJudgeServer() {
	blockSignals(true);
	close();
}

bool RemoteJudgeServer::listen(quint16 listenPort, const QString &secret, QString *error) {
	close();
	sharedSecret = secret;

	if (! tcpServer.listen(QHostAddress::Any, listenPort)) {
		if (error)
			*error = tcpServer.errorString();
		return false;
	}

	emit logMessage(tr("Listening on port %1").arg(tcpServer.serverPort()));
	return true;
}

void RemoteJudgeServer::close() {
	if (closing) {
		tcpServer.close();
		return;
	}

	closing = true;
	tcpServer.close();

	for (Worker *worker : workers) {
		if (! worker->socket)
			continue;
		if (worker->ready)
			send(worker, QJsonObject{{QStringLiteral("type"), QStringLiteral("shutdown")}});
		worker->socket->blockSignals(true);
		worker->socket->disconnectFromHost();
	}

	// Collect the failures and clean everything up before notifying listeners:
	// a jobFailed handler may immediately try to dispatch the job again.
	QList<QPair<int, QString>> failedJobs;
	const QList<int> jobIds = jobs.keys();
	for (int jobId : jobIds) {
		Job *job = jobs.take(jobId);
		if (! job)
			continue;
		if (job->worker)
			job->worker->jobs.remove(jobId);
		if (! job->canceled)
			failedJobs.append({jobId, tr("Server stopped")});
		delete job;
	}

	for (Worker *worker : workers) {
		if (worker->socket) {
			worker->socket->abort();
			worker->socket->deleteLater();
		}
		delete worker;
	}
	workers.clear();

	closing = false;
	emit workerListChanged();
	for (const auto &[jobId, reason] : failedJobs)
		emit jobFailed(jobId, reason);
}

bool RemoteJudgeServer::isListening() const { return tcpServer.isListening(); }

quint16 RemoteJudgeServer::port() const { return tcpServer.serverPort(); }

int RemoteJudgeServer::workerCount() const {
	int count = 0;
	for (const Worker *worker : workers) {
		if (worker->ready)
			++count;
	}
	return count;
}

int RemoteJudgeServer::idleSlotCount() const {
	int count = 0;
	for (const Worker *worker : workers) {
		if (worker->ready)
			count += std::max(0, worker->slotCount - int(worker->jobs.size()));
	}
	return count;
}

bool RemoteJudgeServer::hasIdleSlot() const { return ! closing && idleSlotCount() > 0; }

QList<RemoteJudgeServer::WorkerInfo> RemoteJudgeServer::workerInfos() const {
	QList<WorkerInfo> infos;
	infos.reserve(workers.size());
	for (const Worker *worker : workers) {
		if (! worker->ready)
			continue;
		infos.append({worker->name, worker->address, worker->slotCount, int(worker->jobs.size())});
	}
	return infos;
}

void RemoteJudgeServer::setContestIdentity(const QString &title, const QString &digest) {
	if (contestTitle == title && contestDigest == digest)
		return;

	const bool changedAfterWorkersConnected = contestDigest != digest;
	contestTitle = title;
	contestDigest = digest;
	emit logMessage(tr("Contest identity set to \"%1\"").arg(title));

	if (! changedAfterWorkersConnected)
		return;

	const QList<Worker *> oldWorkers = workers;
	if (oldWorkers.isEmpty())
		return;

	emit logMessage(tr("Contest data changed; disconnecting workers. Reconnect them after the "
	                   "contest is finalized."));
	for (Worker *worker : oldWorkers) {
		if (! workers.contains(worker))
			continue;
		send(worker, QJsonObject{{QStringLiteral("type"), QStringLiteral("reject")},
		                         {QStringLiteral("message"),
		                          tr("The contest changed on the server; reconnect the worker")}});
		if (worker->socket)
			worker->socket->flush();
		removeWorker(worker, tr("Contest data changed"));
	}
}

void RemoteJudgeServer::acceptConnections() {
	if (closing)
		return;

	while (tcpServer.hasPendingConnections()) {
		QTcpSocket *socket = tcpServer.nextPendingConnection();
		if (! socket)
			break;

		socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
		auto *worker = new Worker;
		worker->socket = socket;
		worker->address =
		    QStringLiteral("%1:%2").arg(socket->peerAddress().toString()).arg(socket->peerPort());
		workers.append(worker);

		connect(socket, &QTcpSocket::readyRead, this, [this, worker] { readFromWorker(worker); });
		connect(socket, &QTcpSocket::disconnected, this,
		        [this, worker] { removeWorker(worker, tr("Connection closed")); });
		connect(socket, &QTcpSocket::errorOccurred, this, [this, worker](QAbstractSocket::SocketError) {
			removeWorker(worker, worker->socket ? worker->socket->errorString() : tr("Socket error"));
		});

		emit logMessage(tr("Connection from %1").arg(worker->address));
	}
}

void RemoteJudgeServer::readFromWorker(Worker *worker) {
	if (! worker || ! worker->socket || ! workers.contains(worker))
		return;

	worker->buffer.append(worker->socket->readAll());

	while (true) {
		QJsonObject message;
		QString error;
		const auto status = DistributedJudge::takeFrame(worker->buffer, message, &error);
		if (status == DistributedJudge::FrameStatus::Incomplete)
			break;
		if (status == DistributedJudge::FrameStatus::Error) {
			removeWorker(worker, error);
			return;
		}

		if (! worker->ready)
			handleHello(worker, message);
		else
			handleMessage(worker, message);

		if (! workers.contains(worker))
			return;
	}
}

void RemoteJudgeServer::handleHello(Worker *worker, const QJsonObject &message) {
	const auto reject = [this, worker](const QString &reason) {
		send(worker, QJsonObject{{QStringLiteral("type"), QStringLiteral("reject")},
		                         {QStringLiteral("message"), reason}});
		if (worker->socket)
			worker->socket->flush();
		removeWorker(worker, reason);
	};

	if (message.value(QStringLiteral("type")).toString() != QStringLiteral("hello")) {
		reject(tr("Protocol error: expected hello"));
		return;
	}
	if (message.value(QStringLiteral("protocol")).toInt() != DistributedJudge::ProtocolVersion) {
		reject(tr("Protocol version mismatch"));
		return;
	}

	const QString secret = message.value(QStringLiteral("secret")).toString();
	if (! sharedSecret.isEmpty() && secret != sharedSecret) {
		reject(tr("Authentication failed"));
		return;
	}

	const QString digest = message.value(QStringLiteral("contestDigest")).toString();
	if (! contestDigest.isEmpty() && digest != contestDigest) {
		reject(tr("Contest mismatch: the worker has a different contest/data set"));
		return;
	}

	worker->name = message.value(QStringLiteral("name")).toString().trimmed().left(64);
	if (worker->name.isEmpty())
		worker->name = worker->address;
	worker->slotCount = qBound(1, message.value(QStringLiteral("slots")).toInt(1), 64);
	worker->ready = true;

	send(worker, QJsonObject{{QStringLiteral("type"), QStringLiteral("welcome")},
	                         {QStringLiteral("protocol"), DistributedJudge::ProtocolVersion},
	                         {QStringLiteral("serverName"), QSysInfo::machineHostName()},
	                         {QStringLiteral("contestTitle"), contestTitle}});

	emit logMessage(tr("Worker \"%1\" joined (%2, %3 slot(s))")
	                    .arg(worker->name, worker->address)
	                    .arg(worker->slotCount));
	emit workerListChanged();
}

void RemoteJudgeServer::handleMessage(Worker *worker, const QJsonObject &message) {
	const QString type = message.value(QStringLiteral("type")).toString();
	if (type == QStringLiteral("ping")) {
		send(worker, QJsonObject{{QStringLiteral("type"), QStringLiteral("pong")}});
		return;
	}
	if (type == QStringLiteral("pong") || type == QStringLiteral("bye"))
		return;

	const int jobId = message.value(QStringLiteral("jobId")).toInt(-1);
	Job *job = jobs.value(jobId, nullptr);
	if (! job || job->worker != worker) {
		emit logMessage(tr("Ignoring message for unknown job %1 from %2").arg(jobId).arg(worker->name));
		return;
	}

	if (type == QStringLiteral("progress")) {
		// Progress from a job that was already canceled must not leak into the
		// next judging session's progress bar.
		if (! job->canceled)
			handleProgress(worker, *job, message);
		return;
	}

	if (type == QStringLiteral("result")) {
		TaskResult result;
		QString error;
		if (! DistributedJudge::taskResultFromJson(message.value(QStringLiteral("result")).toObject(), result,
		                                           &error)) {
			finishJob(jobId, error, nullptr);
			return;
		}
		finishJob(jobId, QString(), &result);
		return;
	}

	if (type == QStringLiteral("jobError")) {
		finishJob(jobId, message.value(QStringLiteral("message")).toString(tr("Worker failed")), nullptr);
		return;
	}

	if (type == QStringLiteral("canceled")) {
		finishJob(jobId, QString(), nullptr);
		return;
	}

	emit logMessage(tr("Unknown message type \"%1\" from %2").arg(type, worker->name));
}

void RemoteJudgeServer::handleProgress(Worker *worker, const Job &job, const QJsonObject &message) {
	Q_UNUSED(worker)
	const QString event = message.value(QStringLiteral("event")).toString();

	if (event == QStringLiteral("started")) {
		emit judgingStarted(message.value(QStringLiteral("taskName")).toString());
	} else if (event == QStringLiteral("case")) {
		emit singleCaseFinished(
		    job.contestant, message.value(QStringLiteral("progress")).toInt(),
		    message.value(QStringLiteral("x")).toInt(), message.value(QStringLiteral("y")).toInt(),
		    message.value(QStringLiteral("result")).toInt(), message.value(QStringLiteral("score")).toInt(),
		    message.value(QStringLiteral("timeUsed")).toInt(),
		    static_cast<qint64>(message.value(QStringLiteral("memoryUsed")).toDouble()));
	} else if (event == QStringLiteral("subtask")) {
		emit singleSubtaskDependenceFinished(message.value(QStringLiteral("x")).toInt(),
		                                     message.value(QStringLiteral("y")).toInt(),
		                                     message.value(QStringLiteral("status")).toInt());
	} else if (event == QStringLiteral("compileError")) {
		emit compileError(message.value(QStringLiteral("progress")).toInt(),
		                  message.value(QStringLiteral("compileState")).toInt());
	} else if (event == QStringLiteral("alert")) {
		emit dialogAlert(message.value(QStringLiteral("message")).toString());
	}
}

void RemoteJudgeServer::removeWorker(Worker *worker, const QString &reason) {
	if (! worker || ! workers.removeOne(worker))
		return;

	const QList<int> jobIds = jobs.keys();
	for (int jobId : jobIds) {
		Job *job = jobs.value(jobId, nullptr);
		if (job && job->worker == worker)
			finishJob(jobId, reason, nullptr);
	}

	emit logMessage(
	    tr("Worker \"%1\" left: %2").arg(worker->name.isEmpty() ? worker->address : worker->name, reason));

	if (worker->socket) {
		worker->socket->blockSignals(true);
		worker->socket->disconnectFromHost();
		worker->socket->deleteLater();
	}
	delete worker;
	emit workerListChanged();
}

void RemoteJudgeServer::finishJob(int jobId, const QString &reason, const TaskResult *result) {
	Job *job = jobs.take(jobId);
	if (! job)
		return;

	if (job->worker)
		job->worker->jobs.remove(jobId);

	const bool canceled = job->canceled;
	delete job;

	if (! canceled) {
		if (result)
			emit jobResult(jobId, *result);
		else
			emit jobFailed(jobId, reason.isEmpty() ? tr("Worker failed") : reason);
	}

	emit workerListChanged();
}

void RemoteJudgeServer::send(Worker *worker, const QJsonObject &message) {
	if (! worker || ! worker->socket || worker->socket->state() != QAbstractSocket::ConnectedState)
		return;
	worker->socket->write(DistributedJudge::encodeFrame(message));
}

int RemoteJudgeServer::submitJob(const Task &task, const QString &contestantName, int taskIndex,
                                 const Settings &settings) {
	if (closing)
		return -1;

	Worker *best = nullptr;
	for (Worker *worker : workers) {
		if (! worker->ready || int(worker->jobs.size()) >= worker->slotCount)
			continue;
		if (! best || worker->jobs.size() < best->jobs.size())
			best = worker;
	}

	if (! best)
		return -1;

	const int jobId = nextJobId++;
	auto *job = new Job;
	job->worker = best;
	job->contestant = contestantName;
	job->taskIndex = taskIndex;
	jobs.insert(jobId, job);
	best->jobs.insert(jobId);

	send(best, QJsonObject{{QStringLiteral("type"), QStringLiteral("job")},
	                       {QStringLiteral("jobId"), jobId},
	                       {QStringLiteral("contestant"), contestantName},
	                       {QStringLiteral("taskIndex"), taskIndex},
	                       {QStringLiteral("task"), DistributedJudge::taskToJson(task)},
	                       {QStringLiteral("digest"), DistributedJudge::taskDigest(task)},
	                       {QStringLiteral("settings"), DistributedJudge::judgeSettingsToJson(settings)}});

	emit workerListChanged();
	return jobId;
}

void RemoteJudgeServer::cancelJob(int jobId) {
	Job *job = jobs.value(jobId, nullptr);
	if (! job || job->canceled)
		return;

	job->canceled = true;
	send(job->worker,
	     QJsonObject{{QStringLiteral("type"), QStringLiteral("cancel")}, {QStringLiteral("jobId"), jobId}});

	// A worker which never answers must not leak its slot forever.
	QTimer::singleShot(15000, this, [this, jobId] {
		Job *pending = jobs.value(jobId, nullptr);
		if (pending)
			finishJob(jobId, tr("Cancellation timed out"), nullptr);
	});
}
