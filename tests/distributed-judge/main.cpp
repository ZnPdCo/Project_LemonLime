/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "base/LemonLog.hpp"
#include "base/settings.h"
#include "core/contest.h"
#include "core/contestant.h"
#include "core/distributedjudgeprotocol.h"
#include "core/judgingcontroller.h"
#include "core/remotejudgeclient.h"
#include "core/remotejudgeserver.h"
#include "core/task.h"
#include "core/taskjudger.h"
#include "core/testcase.h"

#include "spdlog/sinks/stdout_color_sinks.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {
	bool writeFile(const QString &name, const QByteArray &contents) {
		QFile file(name);
		return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
	}
} // namespace

class DistributedJudgeTests : public QObject {
	Q_OBJECT

  private slots:
	void initTestCase() {
		Lemon::base::logger = spdlog::stdout_color_mt("distributed-judge-tests");
		qRegisterMetaType<TaskResult>("TaskResult");
	}

	void frameRoundTrip() {
		const QJsonObject first{{QStringLiteral("kind"), QStringLiteral("first")}};
		const QJsonObject second{{QStringLiteral("kind"), QStringLiteral("second")}};
		const QByteArray encoded =
		    DistributedJudge::encodeFrame(first) + DistributedJudge::encodeFrame(second);

		QByteArray buffer = encoded;
		buffer.chop(1);

		QJsonObject message;
		QVERIFY(DistributedJudge::takeFrame(buffer, message) == DistributedJudge::FrameStatus::Message);
		QCOMPARE(message.value(QStringLiteral("kind")).toString(), QStringLiteral("first"));
		QVERIFY(DistributedJudge::takeFrame(buffer, message) == DistributedJudge::FrameStatus::Incomplete);

		buffer.append(encoded.right(1));
		QVERIFY(DistributedJudge::takeFrame(buffer, message) == DistributedJudge::FrameStatus::Message);
		QCOMPARE(message.value(QStringLiteral("kind")).toString(), QStringLiteral("second"));
		QVERIFY(DistributedJudge::takeFrame(buffer, message) == DistributedJudge::FrameStatus::Incomplete);
	}

	void taskResultRoundTrip() {
		TaskResult original;
		original.judged = true;
		original.compileState = CompileSuccessfully;
		original.compileMessage = QStringLiteral("compiled");
		original.sourceFile = QStringLiteral("program.cpp");
		original.inputFiles = {{QStringLiteral("1.in")}, {QStringLiteral("2.in")}};
		original.result = {{CorrectAnswer, WrongAnswer}, {TimeLimitExceeded}};
		original.message = {{QString(), QStringLiteral("bad")}, {QStringLiteral("slow")}};
		original.score = {{100, 0}, {30}};
		original.timeUsed = {{10, 20}, {1000}};
		original.memoryUsed = {{1024}, {2048, 4096}};

		TaskResult restored;
		QString error;
		QVERIFY2(DistributedJudge::taskResultFromJson(DistributedJudge::taskResultToJson(original), restored,
		                                              &error),
		         qPrintable(error));
		QCOMPARE(restored.judged, original.judged);
		QCOMPARE(restored.compileState, original.compileState);
		QCOMPARE(restored.compileMessage, original.compileMessage);
		QCOMPARE(restored.sourceFile, original.sourceFile);
		QVERIFY(restored.inputFiles == original.inputFiles);
		QVERIFY(restored.result == original.result);
		QVERIFY(restored.message == original.message);
		QVERIFY(restored.score == original.score);
		QVERIFY(restored.timeUsed == original.timeUsed);
		QVERIFY(restored.memoryUsed == original.memoryUsed);
	}

	void digestIgnoresCompilerConfiguration() {
		Task task(nullptr, Task::Traditional, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("aplusb"));
		TestCase testCase;
		testCase.setFullScore(100);
		testCase.setTimeLimit(1000);
		testCase.setMemoryLimit(512);
		testCase.addSingleCase("aplusb/1.in", "aplusb/1.ans");
		task.addTestCase(&testCase);

		const QString original = DistributedJudge::taskDigest(task);
		task.setCompilerConfiguration(QStringLiteral("g++"), QStringLiteral("disable"));
		QCOMPARE(DistributedJudge::taskDigest(task), original);

		task.setProblemTitle(QStringLiteral("changed"));
		QVERIFY(DistributedJudge::taskDigest(task) != original);
	}

	void endToEnd() {
		QTemporaryDir directory(QCoreApplication::applicationDirPath() +
		                        QStringLiteral("/distributed-judge-XXXXXX"));
		QVERIFY(directory.isValid());
		const QString previousDirectory = QDir::currentPath();
		QVERIFY(QDir::setCurrent(directory.path()));
		QVERIFY(QDir().mkpath(QStringLiteral("data")));
		QVERIFY(QDir().mkpath(QStringLiteral("source/user")));
		QVERIFY(writeFile(QStringLiteral("data/input.txt"), "1 2\n"));
		QVERIFY(writeFile(QStringLiteral("data/output.txt"), "3\n"));
		QVERIFY(writeFile(QStringLiteral("source/user/input.out"), "3\n"));

		Settings settings;
		settings.setMaxJudgingThreads(2);
		settings.setRejudgeTimes(0);
		settings.setDefaultExtraTimeRatio(0.0);
		settings.setCompileTimeLimit(10000);
		settings.setSpecialJudgeTimeLimit(10000);
		settings.setFileSizeLimit(50);

		Task task(nullptr, Task::AnswersOnly, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("A+B"));
		task.setSourceFileName(QStringLiteral("input"));
		task.setInputFileName(QStringLiteral("input.txt"));
		task.setOutputFileName(QStringLiteral("output.txt"));
		task.setAnswerFileExtension(QStringLiteral("out"));
		TestCase testCase;
		testCase.setFullScore(100);
		testCase.setTimeLimit(1000);
		testCase.setMemoryLimit(512);
		testCase.addSingleCase(QStringLiteral("input.txt"), QStringLiteral("output.txt"));
		task.addTestCase(&testCase);

		Contest contest;
		contest.setSettings(&settings);
		contest.addTask(&task);

		RemoteJudgeServer server;
		QString listenError;
		QVERIFY2(server.listen(0, QStringLiteral("secret"), &listenError), qPrintable(listenError));
		server.setContestIdentity(contest.getContestTitle(),
		                          DistributedJudge::contestDigest(contest.getTaskList()));

		RemoteJudgeClient client;
		client.setProviders([&settings] { return &settings; }, [&contest] { return &contest; });

		QSignalSpy results(&server, &RemoteJudgeServer::jobResult);
		QSignalSpy failures(&server, &RemoteJudgeServer::jobFailed);

		QString error;
		QVERIFY2(client.connectToServer(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("worker"),
		                                QStringLiteral("secret"), &error),
		         qPrintable(error));
		QTRY_COMPARE_WITH_TIMEOUT(server.workerCount(), 1, 5000);
		QTRY_VERIFY_WITH_TIMEOUT(server.hasIdleSlot(), 5000);

		const int jobId = server.submitJob(task, QStringLiteral("user"), 0, settings);
		QVERIFY(jobId > 0);

		QTRY_COMPARE_WITH_TIMEOUT(results.size() + failures.size(), 1, 10000);
		QCOMPARE(failures.size(), 0);
		QCOMPARE(results.size(), 1);

		const QList<QVariant> arguments = results.takeFirst();
		QCOMPARE(arguments.at(0).toInt(), jobId);
		const TaskResult result = qvariant_cast<TaskResult>(arguments.at(1));
		QVERIFY(result.judged);
		// Answers-only tasks never compile, so the original TaskJudger also keeps
		// NoValidSourceFile here.
		QCOMPARE(result.compileState, NoValidSourceFile);
		QVERIFY(result.result == QList<QList<ResultState>>{{CorrectAnswer}});
		QVERIFY(result.score == QList<QList<int>>{{100}});
		QCOMPARE(result.timeUsed.size(), 1);
		QCOMPARE(result.timeUsed.value(0).size(), 1);
		QTRY_COMPARE_WITH_TIMEOUT(client.activeJobCount(), 0, 5000);

		client.disconnectFromServer();
		server.close();
		QVERIFY(QDir::setCurrent(previousDirectory));
	}

	void controllerDispatchesToWorker() {
		QTemporaryDir directory(QCoreApplication::applicationDirPath() +
		                        QStringLiteral("/distributed-judge-XXXXXX"));
		QVERIFY(directory.isValid());
		const QString previousDirectory = QDir::currentPath();
		QVERIFY(QDir::setCurrent(directory.path()));
		QVERIFY(QDir().mkpath(QStringLiteral("data")));
		QVERIFY(QDir().mkpath(QStringLiteral("source/user")));
		QVERIFY(writeFile(QStringLiteral("data/input.txt"), "1 2\n"));
		QVERIFY(writeFile(QStringLiteral("data/output.txt"), "3\n"));
		QVERIFY(writeFile(QStringLiteral("source/user/input.out"), "3\n"));

		Settings settings;
		settings.setMaxJudgingThreads(2);
		settings.setPreventSleepWhileJudging(false);
		settings.setRejudgeTimes(0);
		settings.setDefaultExtraTimeRatio(0.0);

		Task task(nullptr, Task::AnswersOnly, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("A+B"));
		task.setSourceFileName(QStringLiteral("input"));
		task.setAnswerFileExtension(QStringLiteral("out"));
		TestCase testCase;
		testCase.setFullScore(100);
		testCase.setTimeLimit(1000);
		testCase.setMemoryLimit(512);
		testCase.addSingleCase(QStringLiteral("input.txt"), QStringLiteral("output.txt"));
		task.addTestCase(&testCase);

		Contest contest;
		contest.setSettings(&settings);
		contest.addTask(&task);

		RemoteJudgeServer server;
		QString listenError;
		QVERIFY2(server.listen(0, QStringLiteral("secret"), &listenError), qPrintable(listenError));
		server.setContestIdentity(contest.getContestTitle(),
		                          DistributedJudge::contestDigest(contest.getTaskList()));

		RemoteJudgeClient client;
		client.setProviders([&settings] { return &settings; }, [&contest] { return &contest; });
		QSignalSpy serverResults(&server, &RemoteJudgeServer::jobResult);
		QVERIFY(client.connectToServer(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("worker"),
		                               QStringLiteral("secret")));
		QTRY_COMPARE_WITH_TIMEOUT(server.workerCount(), 1, 5000);

		Contestant contestant;
		contestant.setContestantName(QStringLiteral("user"));
		contestant.addTask();

		auto *judger = new TaskJudger;
		judger->setSettings(&settings);
		judger->setTask(&task);
		judger->setContestantName(contestant.getContestantName());

		JudgingController controller(&settings);
		controller.setRemoteJudgeServer(&server);
		controller.addTask(judger, &contestant, 0);
		QSignalSpy judged(&controller, &JudgingController::taskJudged);
		QSignalSpy finished(&controller, &JudgingController::judgeFinished);
		controller.start();

		QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
		QCOMPARE(judged.size(), 1);
		QCOMPARE(serverResults.size(), 1);
		QVERIFY(contestant.getCheckJudged(0));
		QVERIFY(contestant.getResult(0) == QList<QList<ResultState>>{{CorrectAnswer}});
		QVERIFY(contestant.getScore(0) == QList<QList<int>>{{100}});

		client.disconnectFromServer();
		server.close();
		QVERIFY(QDir::setCurrent(previousDirectory));
	}

	void remoteFailureFallsBackLocally() {
		QTemporaryDir directory(QCoreApplication::applicationDirPath() +
		                        QStringLiteral("/distributed-judge-XXXXXX"));
		QVERIFY(directory.isValid());
		const QString previousDirectory = QDir::currentPath();
		QVERIFY(QDir::setCurrent(directory.path()));

		Settings settings;
		settings.setMaxJudgingThreads(1);
		settings.setPreventSleepWhileJudging(false);

		Task task(nullptr, Task::Traditional, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("missing-source"));
		task.setSourceFileName(QStringLiteral("program"));
		TestCase testCase;
		testCase.setFullScore(100);
		testCase.setTimeLimit(1000);
		testCase.setMemoryLimit(512);
		testCase.addSingleCase(QStringLiteral("1.in"), QStringLiteral("1.ans"));
		task.addTestCase(&testCase);

		Contest contest;
		contest.setSettings(&settings);
		contest.addTask(&task);

		RemoteJudgeServer server;
		QString listenError;
		QVERIFY2(server.listen(0, QString(), &listenError), qPrintable(listenError));
		server.setContestIdentity(contest.getContestTitle(),
		                          DistributedJudge::contestDigest(contest.getTaskList()));

		RemoteJudgeClient client;
		client.setProviders([&settings] { return &settings; }, [&contest] { return &contest; });
		QSignalSpy failures(&server, &RemoteJudgeServer::jobFailed);
		QSignalSpy results(&server, &RemoteJudgeServer::jobResult);
		QSignalSpy compileErrors(&server, &RemoteJudgeServer::compileError);
		QVERIFY(client.connectToServer(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("worker"),
		                               QString()));
		QTRY_COMPARE_WITH_TIMEOUT(server.workerCount(), 1, 5000);

		Contestant contestant;
		contestant.setContestantName(QStringLiteral("user"));
		contestant.addTask();

		auto *judger = new TaskJudger;
		judger->setSettings(&settings);
		judger->setTask(&task);
		judger->setContestantName(contestant.getContestantName());

		JudgingController controller(&settings);
		controller.setRemoteJudgeServer(&server);
		controller.addTask(judger, &contestant, 0);
		QSignalSpy judged(&controller, &JudgingController::taskJudged);
		QSignalSpy finished(&controller, &JudgingController::judgeFinished);
		controller.start();

		// The first worker attempt fails (missing source).  The job must come
		// back to the server's local thread pool once, not bounce forever.
		QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 10000);
		QCOMPARE(judged.size(), 1);
		QCOMPARE(failures.size(), 1);
		QCOMPARE(results.size(), 0);
		// The worker's compile failure is not streamed as progress; the local
		// retry is the only execution that may report compile progress.
		QCOMPARE(compileErrors.size(), 0);
		QVERIFY(contestant.getCheckJudged(0));
		QTRY_COMPARE_WITH_TIMEOUT(client.activeJobCount(), 0, 5000);

		client.disconnectFromServer();
		server.close();
		QVERIFY(QDir::setCurrent(previousDirectory));
	}

	void workerWithoutCompilerReportsFailure() {
		Settings settings;
		settings.setMaxJudgingThreads(1);
		Task task(nullptr, Task::Traditional, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("compile-me"));
		task.setSourceFileName(QStringLiteral("program"));
		TestCase testCase;
		testCase.setFullScore(100);
		testCase.setTimeLimit(1000);
		testCase.setMemoryLimit(512);
		testCase.addSingleCase(QStringLiteral("1.in"), QStringLiteral("1.ans"));
		task.addTestCase(&testCase);

		Contest contest;
		contest.setSettings(&settings);
		contest.addTask(&task);

		RemoteJudgeServer server;
		QString listenError;
		QVERIFY2(server.listen(0, QString(), &listenError), qPrintable(listenError));
		server.setContestIdentity(contest.getContestTitle(),
		                          DistributedJudge::contestDigest(contest.getTaskList()));

		RemoteJudgeClient client;
		client.setProviders([&settings] { return &settings; }, [&contest] { return &contest; });
		QSignalSpy failures(&server, &RemoteJudgeServer::jobFailed);
		QSignalSpy results(&server, &RemoteJudgeServer::jobResult);
		QSignalSpy compileErrors(&server, &RemoteJudgeServer::compileError);
		QVERIFY(client.connectToServer(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("worker"),
		                               QString()));
		QTRY_COMPARE_WITH_TIMEOUT(server.workerCount(), 1, 5000);

		QVERIFY(server.submitJob(task, QStringLiteral("user"), 0, settings) > 0);
		QTRY_COMPARE_WITH_TIMEOUT(failures.size(), 1, 10000);
		QCOMPARE(results.size(), 0);
		QVERIFY(! failures.first().at(1).toString().isEmpty());
		QTRY_COMPARE_WITH_TIMEOUT(client.activeJobCount(), 0, 5000);

		client.disconnectFromServer();
		server.close();
	}

	void rejectsMismatchedContest() {
		QTemporaryDir directory(QCoreApplication::applicationDirPath() +
		                        QStringLiteral("/distributed-judge-XXXXXX"));
		QVERIFY(directory.isValid());
		const QString previousDirectory = QDir::currentPath();
		QVERIFY(QDir::setCurrent(directory.path()));

		Settings settings;
		Task task(nullptr, Task::Traditional, Task::IgnoreSpacesMode);
		task.setProblemTitle(QStringLiteral("server-task"));
		TestCase testCase;
		testCase.addSingleCase(QStringLiteral("a.in"), QStringLiteral("a.ans"));
		task.addTestCase(&testCase);
		Contest contest;
		contest.setSettings(&settings);
		contest.addTask(&task);

		RemoteJudgeServer server;
		QVERIFY(server.listen(0));
		server.setContestIdentity(QStringLiteral("contest"),
		                          DistributedJudge::contestDigest(contest.getTaskList()));

		Task differentTask(nullptr, Task::Traditional, Task::IgnoreSpacesMode);
		differentTask.setProblemTitle(QStringLiteral("worker-task"));
		TestCase differentCase;
		differentCase.addSingleCase(QStringLiteral("a.in"), QStringLiteral("a.ans"));
		differentTask.addTestCase(&differentCase);
		Contest workerContest;
		workerContest.setSettings(&settings);
		workerContest.addTask(&differentTask);

		RemoteJudgeClient client;
		client.setProviders([&settings] { return &settings; }, [&workerContest] { return &workerContest; });

		QString error;
		QVERIFY(client.connectToServer(QStringLiteral("127.0.0.1"), server.port(), QStringLiteral("worker"),
		                               QString(), &error));
		QTRY_VERIFY_WITH_TIMEOUT(client.state() == RemoteJudgeClient::State::Disconnected, 5000);
		QCOMPARE(server.workerCount(), 0);

		client.disconnectFromServer();
		server.close();
		QVERIFY(QDir::setCurrent(previousDirectory));
	}
};

QTEST_GUILESS_MAIN(DistributedJudgeTests)

#include "main.moc"
