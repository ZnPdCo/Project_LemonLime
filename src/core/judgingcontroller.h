/*
 * SPDX-FileCopyrightText: 2021-2022 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */
#pragma once

#include "taskresult.h"

#include <QFutureWatcher>
#include <QHash>
#include <QMap>
#include <QObject>
#include <QQueue>
#include <QThreadPool>
#include <memory>

class Contestant;
class RemoteJudgeServer;
class Settings;
class SleepInhibitor;
class TaskJudger;

class JudgingController : public QObject {
	Q_OBJECT

  public:
	explicit JudgingController(const Settings *settings, QObject *parent = nullptr);
	~JudgingController() override;
	void addTask(TaskJudger *judger, Contestant *contestant, int taskId);
	void setRemoteJudgeServer(RemoteJudgeServer *server);

  public slots:
	void start();
	void stop();

  signals:
	void taskJudged();
	void judgeFinished();

  private:
	struct PendingTask {
		TaskJudger *judger;
		Contestant *contestant;
		int taskId;
		// A task that already failed on a worker is retried locally, never by
		// immediately dispatching it to the same (possibly broken) worker again.
		bool forceLocal = false;
	};

	void assign();
	void finishTask(QFutureWatcher<TaskResult> *watcher);
	void finishRemoteTask(int jobId, const TaskResult &result);
	void failRemoteTask(int jobId, const QString &reason);
	void maybeFinish();

	const Settings *settings{};
	RemoteJudgeServer *remoteServer{};
	QThreadPool threadPool;
	QQueue<PendingTask> queuingTasks;
	QMap<QFutureWatcher<TaskResult> *, PendingTask> runningTasks;
	QHash<int, PendingTask> remoteTasks;
	bool isJudging = false;
	bool sessionActive = false;
	bool preventSleepWhileJudging;
	std::unique_ptr<SleepInhibitor> sleepInhibitor;
};
