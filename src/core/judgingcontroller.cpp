/*
 * SPDX-FileCopyrightText: 2021-2022 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "judgingcontroller.h"
#include "base/settings.h"
#include "core/contestant.h"
#include "core/remotejudgeserver.h"
#include "core/task.h"
#include "core/taskjudger.h"
#include "sleepinhibitor.h"

#include <QtConcurrent/QtConcurrentRun>

JudgingController::JudgingController(const Settings *settings, QObject *parent)
    : QObject(parent), settings(settings), preventSleepWhileJudging(settings->getPreventSleepWhileJudging()) {
	threadPool.setMaxThreadCount(qMax(1, settings->getMaxJudgingThreads()));
}

JudgingController::~JudgingController() {
	stop();
	threadPool.waitForDone();
}

void JudgingController::addTask(TaskJudger *judger, Contestant *contestant, int taskId) {
	judger->setParent(this);
	queuingTasks.enqueue({judger, contestant, taskId});
}

void JudgingController::setRemoteJudgeServer(RemoteJudgeServer *server) {
	if (remoteServer == server)
		return;

	if (remoteServer)
		disconnect(remoteServer, nullptr, this, nullptr);

	remoteServer = server;

	if (remoteServer) {
		connect(remoteServer, &RemoteJudgeServer::jobResult, this, &JudgingController::finishRemoteTask);
		connect(remoteServer, &RemoteJudgeServer::jobFailed, this, &JudgingController::failRemoteTask);
	}
}

void JudgingController::assign() {
	while (isJudging && ! queuingTasks.isEmpty()) {
		// Prefer remote workers; the server machine itself remains a local worker
		// and is used when all remote slots are busy (or no worker is connected).
		// Tasks that already failed remotely are pinned to the local worker so a
		// broken worker cannot trap a job in an endless retry loop.
		if (! queuingTasks.head().forceLocal && remoteServer && remoteServer->hasIdleSlot()) {
			const PendingTask task = queuingTasks.dequeue();
			const int jobId = remoteServer->submitJob(
			    *task.judger->getTask(), task.contestant->getContestantName(), task.taskId, *settings);
			if (jobId > 0) {
				remoteTasks.insert(jobId, task);
				continue;
			}
			queuingTasks.prepend(task);
		}

		if (runningTasks.size() >= threadPool.maxThreadCount())
			break;

		const auto task = queuingTasks.dequeue();
		auto *watcher = new QFutureWatcher<TaskResult>(this);
		connect(watcher, &QFutureWatcher<TaskResult>::finished, this,
		        [this, watcher] { finishTask(watcher); });
		runningTasks.insert(watcher, task);
		watcher->setFuture(
		    QtConcurrent::run(&threadPool, [judger = task.judger](QPromise<TaskResult> &promise) {
			    promise.addResult(judger->judgeIt(promise));
		    }));
	}
}

void JudgingController::finishTask(QFutureWatcher<TaskResult> *watcher) {
	const auto task = runningTasks.take(watcher);
	if (watcher->isCanceled()) {
		task.contestant->setCheckJudged(task.taskId, false);
	} else {
		task.contestant->applyResult(task.taskId, watcher->result());
	}
	delete task.judger;
	watcher->deleteLater();
	emit taskJudged();
	assign();
	maybeFinish();
}

void JudgingController::finishRemoteTask(int jobId, const TaskResult &result) {
	const auto it = remoteTasks.find(jobId);
	if (it == remoteTasks.end())
		return;

	const PendingTask task = it.value();
	remoteTasks.erase(it);

	if (! isJudging) {
		delete task.judger;
		maybeFinish();
		return;
	}

	task.contestant->applyResult(task.taskId, result);
	delete task.judger;
	emit taskJudged();
	assign();
	maybeFinish();
}

void JudgingController::failRemoteTask(int jobId, const QString &reason) {
	const auto it = remoteTasks.find(jobId);
	if (it == remoteTasks.end())
		return;

	const PendingTask task = it.value();
	remoteTasks.erase(it);
	qWarning() << "Remote judging job" << jobId << "failed:" << reason;

	if (! isJudging) {
		delete task.judger;
		maybeFinish();
		return;
	}

	// Retry locally so a lost connection or a worker missing the source/compiler
	// never drops a submission, and never immediately bounces it back to the
	// same worker (which would loop forever).
	PendingTask retry = task;
	retry.forceLocal = true;
	queuingTasks.prepend(retry);
	assign();
	maybeFinish();
}

void JudgingController::maybeFinish() {
	if (! sessionActive)
		return;
	if (! runningTasks.isEmpty() || ! remoteTasks.isEmpty() || ! queuingTasks.isEmpty())
		return;

	sessionActive = false;
	isJudging = false;
	sleepInhibitor.reset();
	emit judgeFinished();
}

void JudgingController::start() {
	if (queuingTasks.isEmpty()) {
		emit judgeFinished();
		return;
	}
	if (preventSleepWhileJudging)
		sleepInhibitor = std::make_unique<SleepInhibitor>(tr("Judging submissions"));
	isJudging = true;
	sessionActive = true;
	assign();
}

void JudgingController::stop() {
	isJudging = false;
	while (! queuingTasks.isEmpty())
		delete queuingTasks.dequeue().judger;
	for (auto *watcher : runningTasks.keys()) {
		// Preserve results that finished before the stop request reached the GUI.
		if (! watcher->isFinished())
			watcher->cancel();
	}

	const QList<int> remoteJobIds = remoteTasks.keys();
	for (int jobId : remoteJobIds)
		if (remoteServer)
			remoteServer->cancelJob(jobId);
	for (const PendingTask &task : remoteTasks)
		delete task.judger;
	remoteTasks.clear();

	maybeFinish();
}
