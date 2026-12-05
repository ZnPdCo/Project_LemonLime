/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "core/remotejudgeclient.h"

#include "base/settings.h"
#include "core/contest.h"
#include "core/distributedjudgeprotocol.h"
#include "core/task.h"
#include "core/taskjudger.h"
#include "core/testcase.h"

#include <QAbstractSocket>
#include <QFutureWatcher>
#include <QJsonObject>
#include <QSysInfo>
#include <QtConcurrent/QtConcurrentRun>

#include <memory>
#include <utility>

struct RemoteJudgeClient::Job {
	~Job() {
		delete judger;
		// Task::readFromJson creates heap test cases but Task has no destructor.
		if (task)
			for (TestCase *testCase : task->getTestCaseList())
				delete testCase;
	}

	int id = -1;
	QString contestant;
	QString taskTitle;
	QString digest;
	std::unique_ptr<Task> task;
	std::unique_ptr<Settings> settings;
	TaskJudger *judger = nullptr;
	QFutureWatcher<TaskResult> *watcher = nullptr;
	bool canceled = false;
};

RemoteJudgeClient::RemoteJudgeClient(QObject *parent) : QObject(parent) {
	threadPool.setMaxThreadCount(1);

	connect(&socket, &QTcpSocket::connected, this, [this] {
		if (stateValue != State::Connecting)
			return;

		const Settings *baseSettings = settingsProvider ? settingsProvider() : nullptr;
		Contest *contest = contestProvider ? contestProvider() : nullptr;
		if (! baseSettings || ! contest) {
			socket.blockSignals(true);
			socket.abort();
			socket.blockSignals(false);
			endSession(tr("Open a contest before connecting to a server"));
			return;
		}

		slotCountValue = qBound(1, baseSettings->getMaxJudgingThreads(), 64);
		threadPool.setMaxThreadCount(slotCountValue);
		setState(State::Handshaking);

		send(QJsonObject{
		    {QStringLiteral("type"), QStringLiteral("hello")},
		    {QStringLiteral("protocol"), DistributedJudge::ProtocolVersion},
		    {QStringLiteral("name"), workerName},
		    {QStringLiteral("slots"), slotCountValue},
		    {QStringLiteral("secret"), sharedSecret},
		    {QStringLiteral("contestTitle"), contest->getContestTitle()},
		    {QStringLiteral("contestDigest"), DistributedJudge::contestDigest(contest->getTaskList())}});
	});

	connect(&socket, &QTcpSocket::readyRead, this, &RemoteJudgeClient::readMessages);
	connect(&socket, &QTcpSocket::disconnected, this,
	        [this] { endSession(tr("Disconnected from the judging server")); });
	connect(&socket, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
		emit logMessage(socket.errorString());
		if (socket.state() == QAbstractSocket::UnconnectedState)
			endSession(socket.errorString());
	});
}

RemoteJudgeClient::~RemoteJudgeClient() { disconnectFromServer(); }

void RemoteJudgeClient::setProviders(SettingsProvider settingsProvider, ContestProvider contestProvider) {
	this->settingsProvider = std::move(settingsProvider);
	this->contestProvider = std::move(contestProvider);
}

bool RemoteJudgeClient::connectToServer(const QString &host, quint16 port, const QString &name,
                                        const QString &secret, QString *error) {
	if (host.trimmed().isEmpty()) {
		if (error)
			*error = tr("The server address is empty");
		return false;
	}
	if (! contestProvider || ! contestProvider()) {
		if (error)
			*error = tr("Open the contest (with data and source) before connecting");
		return false;
	}
	if (! settingsProvider || ! settingsProvider()) {
		if (error)
			*error = tr("No settings are available");
		return false;
	}

	if (stateValue != State::Disconnected)
		disconnectFromServer();

	buffer.clear();
	workerName = name.trimmed().isEmpty() ? QSysInfo::machineHostName() : name.trimmed();
	sharedSecret = secret;
	setState(State::Connecting);
	socket.setSocketOption(QAbstractSocket::KeepAliveOption, 1);
	socket.connectToHost(host.trimmed(), port);
	return true;
}

void RemoteJudgeClient::disconnectFromServer() {
	if (stateValue == State::Disconnected && jobs.isEmpty() &&
	    socket.state() == QAbstractSocket::UnconnectedState)
		return;

	socket.blockSignals(true);
	socket.abort();
	socket.blockSignals(false);

	endSession(tr("Disconnected from the judging server"));
}

RemoteJudgeClient::State RemoteJudgeClient::state() const { return stateValue; }

bool RemoteJudgeClient::isReady() const { return stateValue == State::Ready; }

int RemoteJudgeClient::activeJobCount() const { return int(jobs.size()); }

int RemoteJudgeClient::slotCount() const { return slotCountValue; }

QString RemoteJudgeClient::serverName() const { return serverNameValue; }

void RemoteJudgeClient::setState(State state) {
	if (stateValue == state)
		return;
	stateValue = state;
	emit stateChanged();
}

void RemoteJudgeClient::readMessages() {
	if (stateValue == State::Disconnected)
		return;

	buffer.append(socket.readAll());

	while (true) {
		QJsonObject message;
		QString error;
		const auto status = DistributedJudge::takeFrame(buffer, message, &error);
		if (status == DistributedJudge::FrameStatus::Incomplete)
			break;
		if (status == DistributedJudge::FrameStatus::Error) {
			emit logMessage(error);
			socket.blockSignals(true);
			socket.abort();
			socket.blockSignals(false);
			endSession(error);
			return;
		}

		handleMessage(message);
		if (stateValue == State::Disconnected)
			return;
	}
}

void RemoteJudgeClient::handleMessage(const QJsonObject &message) {
	const QString type = message.value(QStringLiteral("type")).toString();

	if (type == QStringLiteral("ping")) {
		send(QJsonObject{{QStringLiteral("type"), QStringLiteral("pong")}});
		return;
	}
	if (type == QStringLiteral("pong"))
		return;

	if (type == QStringLiteral("welcome")) {
		if (message.value(QStringLiteral("protocol")).toInt() != DistributedJudge::ProtocolVersion) {
			socket.blockSignals(true);
			socket.abort();
			socket.blockSignals(false);
			endSession(tr("The server uses an incompatible protocol version"));
			return;
		}
		serverNameValue = message.value(QStringLiteral("serverName")).toString();
		setState(State::Ready);
		emit logMessage(tr("Connected to \"%1\" (%2 slot(s))").arg(serverNameValue).arg(slotCountValue));
		return;
	}

	if (type == QStringLiteral("reject")) {
		const QString reason = message.value(QStringLiteral("message")).toString(tr("Rejected"));
		socket.blockSignals(true);
		socket.abort();
		socket.blockSignals(false);
		endSession(tr("Server rejected the worker: %1").arg(reason));
		return;
	}

	if (type == QStringLiteral("shutdown")) {
		socket.blockSignals(true);
		socket.abort();
		socket.blockSignals(false);
		endSession(tr("The judging server stopped"));
		return;
	}

	if (type == QStringLiteral("job")) {
		startJob(message);
		return;
	}

	if (type == QStringLiteral("cancel")) {
		const int jobId = message.value(QStringLiteral("jobId")).toInt(-1);
		Job *job = jobs.value(jobId, nullptr);
		if (job && job->watcher) {
			job->canceled = true;
			job->watcher->cancel();
		}
		return;
	}

	emit logMessage(tr("Unknown message type from server: %1").arg(type));
}

void RemoteJudgeClient::startJob(const QJsonObject &message) {
	const int jobId = message.value(QStringLiteral("jobId")).toInt(-1);
	if (jobId < 0 || jobs.contains(jobId)) {
		sendJobError(jobId, tr("Invalid job id"));
		return;
	}

	Contest *contest = contestProvider ? contestProvider() : nullptr;
	const Settings *baseSettings = settingsProvider ? settingsProvider() : nullptr;
	if (! contest || ! baseSettings) {
		sendJobError(jobId, tr("No contest is open on this worker"));
		return;
	}

	const int taskIndex = message.value(QStringLiteral("taskIndex")).toInt(-1);
	if (taskIndex < 0 || taskIndex >= contest->getTaskList().size()) {
		sendJobError(jobId, tr("The contest on this worker has no task #%1").arg(taskIndex));
		return;
	}

	auto task = std::make_unique<Task>();
	// Task has no destructor (some callers use stack test cases), so clean up the
	// heap test cases explicitly if this job is rejected before it owns them.
	const auto discardTask = [&task] {
		if (! task)
			return;
		for (TestCase *testCase : task->getTestCaseList())
			delete testCase;
	};

	if (task->readFromJson(message.value(QStringLiteral("task")).toObject()) == -1) {
		discardTask();
		sendJobError(jobId, tr("Cannot parse the task sent by the server"));
		return;
	}

	const QString digest = message.value(QStringLiteral("digest")).toString();
	if (digest != DistributedJudge::taskDigest(*task)) {
		discardTask();
		sendJobError(jobId, tr("The task sent by the server is corrupted"));
		return;
	}

	const Task *localTask = contest->getTask(taskIndex);
	if (! localTask || DistributedJudge::taskDigest(*localTask) != digest) {
		discardTask();
		sendJobError(jobId, tr("Contest mismatch: task #%1 is different on this worker. "
		                       "Open the same contest directory (data and source) on every machine.")
		                        .arg(taskIndex));
		return;
	}

	auto settings = std::make_unique<Settings>();
	settings->copyFrom(const_cast<Settings *>(baseSettings));
	DistributedJudge::applyJudgeSettings(*settings, message.value(QStringLiteral("settings")).toObject());
	task->refreshCompilerConfiguration(settings.get());

	auto *job = new Job;
	job->id = jobId;
	job->contestant = message.value(QStringLiteral("contestant")).toString();
	job->taskTitle = task->getProblemTitle();
	job->digest = digest;
	job->task = std::move(task);
	job->settings = std::move(settings);

	auto *judger = new TaskJudger(this);
	judger->setTask(job->task.get());
	judger->setSettings(job->settings.get());
	judger->setContestantName(job->contestant);
	job->judger = judger;

	connect(judger, &TaskJudger::judgingStarted, this, [this, jobId](const QString &name) {
		sendProgress(jobId, QJsonObject{{QStringLiteral("event"), QStringLiteral("started")},
		                                {QStringLiteral("taskName"), name}});
	});
	connect(judger, &TaskJudger::dialogAlert, this, [this, jobId](const QString &text) {
		sendProgress(jobId, QJsonObject{{QStringLiteral("event"), QStringLiteral("alert")},
		                                {QStringLiteral("message"), text}});
	});
	connect(judger, &TaskJudger::singleSubtaskDependenceFinished, this,
	        [this, jobId](int x, int y, int status) {
		        sendProgress(jobId, QJsonObject{{QStringLiteral("event"), QStringLiteral("subtask")},
		                                        {QStringLiteral("x"), x},
		                                        {QStringLiteral("y"), y},
		                                        {QStringLiteral("status"), status}});
	        });
	connect(judger, &TaskJudger::compileError, this, [this, jobId](int progress, int compileState) {
		// These states are reported as jobError and retried locally.  Sending
		// their compile progress would add the task's time limit twice to the
		// server progress bar (once for the failed worker, once for the retry).
		if (compileState == NoValidSourceFile || compileState == InvalidCompiler ||
		    compileState == NoValidGraderFile)
			return;

		sendProgress(jobId, QJsonObject{{QStringLiteral("event"), QStringLiteral("compileError")},
		                                {QStringLiteral("progress"), progress},
		                                {QStringLiteral("compileState"), compileState}});
	});
	connect(judger, &TaskJudger::singleCaseFinished, this,
	        [this, jobId](const QString &contestant, int progress, int x, int y, int result, int score,
	                      int timeUsed, qint64 memoryUsed) {
		        sendProgress(jobId, QJsonObject{{QStringLiteral("event"), QStringLiteral("case")},
		                                        {QStringLiteral("contestant"), contestant},
		                                        {QStringLiteral("progress"), progress},
		                                        {QStringLiteral("x"), x},
		                                        {QStringLiteral("y"), y},
		                                        {QStringLiteral("result"), result},
		                                        {QStringLiteral("score"), score},
		                                        {QStringLiteral("timeUsed"), timeUsed},
		                                        {QStringLiteral("memoryUsed"), double(memoryUsed)}});
	        });

	auto *watcher = new QFutureWatcher<TaskResult>(this);
	job->watcher = watcher;
	connect(watcher, &QFutureWatcher<TaskResult>::finished, this, [this, jobId] { finishJob(jobId); });
	jobs.insert(jobId, job);

	watcher->setFuture(QtConcurrent::run(&threadPool, [judger](QPromise<TaskResult> &promise) {
		promise.addResult(judger->judgeIt(promise));
	}));

	emit jobStarted(jobId, job->contestant, job->taskTitle);
}

void RemoteJudgeClient::finishJob(int jobId) {
	Job *job = jobs.take(jobId);
	if (! job)
		return;

	const bool canceled = job->canceled || (job->watcher && job->watcher->isCanceled());
	QString workerFailure;
	if (canceled) {
		send(QJsonObject{{QStringLiteral("type"), QStringLiteral("canceled")},
		                 {QStringLiteral("jobId"), jobId}});
	} else if (job->watcher) {
		const TaskResult result = job->watcher->result();
		// A worker may not have the right compiler or may be missing the source
		// file.  Do not turn that into a final verdict: let the server retry the
		// job locally (or on another worker).
		if (! result.judged) {
			workerFailure = tr("The worker did not produce a judging result");
		} else if (job->task && job->task->getTaskType() != Task::AnswersOnly) {
			switch (result.compileState) {
				case NoValidSourceFile:
					workerFailure = tr("The worker cannot find a valid source file or compiler");
					break;
				case InvalidCompiler:
					workerFailure = tr("The worker has no usable compiler");
					break;
				case NoValidGraderFile:
					workerFailure = tr("The worker cannot find the grader files");
					break;
				default:
					break;
			}
		}

		if (! workerFailure.isEmpty()) {
			send(QJsonObject{{QStringLiteral("type"), QStringLiteral("jobError")},
			                 {QStringLiteral("jobId"), jobId},
			                 {QStringLiteral("message"), workerFailure}});
		} else {
			send(QJsonObject{{QStringLiteral("type"), QStringLiteral("result")},
			                 {QStringLiteral("jobId"), jobId},
			                 {QStringLiteral("result"), DistributedJudge::taskResultToJson(result)}});
		}
	}

	emit jobFinished(jobId, job->contestant, job->taskTitle, ! canceled && workerFailure.isEmpty());

	if (job->watcher)
		job->watcher->deleteLater();
	delete job;
}

void RemoteJudgeClient::endSession(const QString &reason) {
	if (stateValue == State::Disconnected && jobs.isEmpty())
		return;

	const bool changed = stateValue != State::Disconnected;
	stateValue = State::Disconnected;
	serverNameValue.clear();

	const QList<Job *> currentJobs = jobs.values();
	for (Job *job : currentJobs) {
		if (job->watcher)
			job->watcher->cancel();
	}
	threadPool.waitForDone();

	const QList<Job *> oldJobs = jobs.values();
	jobs.clear();
	for (Job *job : oldJobs) {
		delete job->watcher;
		delete job;
	}
	buffer.clear();

	if (! reason.isEmpty())
		emit logMessage(reason);
	if (changed)
		emit stateChanged();
}

void RemoteJudgeClient::send(const QJsonObject &message) {
	if (socket.state() != QAbstractSocket::ConnectedState)
		return;
	socket.write(DistributedJudge::encodeFrame(message));
}

void RemoteJudgeClient::sendProgress(int jobId, const QJsonObject &progress) {
	if (! jobs.contains(jobId) || stateValue != State::Ready)
		return;

	QJsonObject message = progress;
	message.insert(QStringLiteral("type"), QStringLiteral("progress"));
	message.insert(QStringLiteral("jobId"), jobId);
	send(message);
}

void RemoteJudgeClient::sendJobError(int jobId, const QString &reason) {
	if (jobId >= 0) {
		send(QJsonObject{{QStringLiteral("type"), QStringLiteral("jobError")},
		                 {QStringLiteral("jobId"), jobId},
		                 {QStringLiteral("message"), reason}});
	}
	emit logMessage(reason);
}
