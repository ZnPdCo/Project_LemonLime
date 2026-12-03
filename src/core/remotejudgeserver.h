/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#pragma once

#include "core/taskresult.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QTcpServer>

class QJsonObject;
class QTcpSocket;
class Settings;
class Task;

// Server side of distributed judging.
//
// The server keeps listening while the user works normally.  Whenever a task is
// judged, JudgingController asks this object for an idle worker slot first and
// only falls back to the local thread pool when no worker is available.  Both
// the server machine and every connected worker must have the same contest
// directory (data + source); only task descriptions, progress and results are
// transferred.
class RemoteJudgeServer : public QObject {
	Q_OBJECT

  public:
	struct WorkerInfo {
		QString name;
		QString address;
		int slotCount = 0;
		int busy = 0;
	};

	explicit RemoteJudgeServer(QObject *parent = nullptr);
	~RemoteJudgeServer() override;

	bool listen(quint16 port, const QString &sharedSecret = {}, QString *error = nullptr);
	void close();
	bool isListening() const;
	quint16 port() const;

	int workerCount() const;
	int idleSlotCount() const;
	bool hasIdleSlot() const;
	QList<WorkerInfo> workerInfos() const;

	// The identity is checked during the worker handshake so that two unrelated
	// contests are never mixed.  The digest intentionally ignores compiler
	// configuration; every machine may use its own local compilers.
	void setContestIdentity(const QString &contestTitle, const QString &digest);

	// Returns the new job id, or -1 when no worker slot is available.
	int submitJob(const Task &task, const QString &contestantName, int taskIndex, const Settings &settings);
	void cancelJob(int jobId);

  signals:
	void workerListChanged();
	void jobResult(int jobId, const TaskResult &result);
	void jobFailed(int jobId, const QString &reason);
	void logMessage(const QString &message);

	void singleCaseFinished(QString contestantName, int progress, int x, int y, int result, int score,
	                        int timeUsed, qint64 memoryUsed);
	void singleSubtaskDependenceFinished(int x, int y, int status);
	void judgingStarted(QString taskName);
	void dialogAlert(QString message);
	void compileError(int progress, int compileState);

  private:
	struct Worker;
	struct Job;

	void acceptConnections();
	void readFromWorker(Worker *worker);
	void handleHello(Worker *worker, const QJsonObject &message);
	void handleMessage(Worker *worker, const QJsonObject &message);
	void handleProgress(Worker *worker, const Job &job, const QJsonObject &message);
	void removeWorker(Worker *worker, const QString &reason);
	void finishJob(int jobId, const QString &reason, const TaskResult *result);
	void send(Worker *worker, const QJsonObject &message);

	QTcpServer tcpServer;
	QList<Worker *> workers;
	QHash<int, Job *> jobs;
	QString sharedSecret;
	QString contestTitle;
	QString contestDigest;
	int nextJobId = 1;
	bool closing = false;
};
