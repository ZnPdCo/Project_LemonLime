/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QThreadPool>

#include <functional>

class Contest;
class QJsonObject;
class Settings;

// Worker side of distributed judging.
//
// A worker opens the same contest directory as the server (same data and source
// trees), connects to the server, and judges the tasks it receives.  The task
// definition is sent by the server but is validated against the worker's local
// contest through a digest, so unrelated contests can never be mixed.
class RemoteJudgeClient : public QObject {
	Q_OBJECT

  public:
	enum class State { Disconnected, Connecting, Handshaking, Ready };
	Q_ENUM(State)

	using SettingsProvider = std::function<const Settings *()>;
	using ContestProvider = std::function<Contest *()>;

	explicit RemoteJudgeClient(QObject *parent = nullptr);
	~RemoteJudgeClient() override;

	void setProviders(SettingsProvider settingsProvider, ContestProvider contestProvider);

	bool connectToServer(const QString &host, quint16 port, const QString &name, const QString &secret,
	                     QString *error = nullptr);
	void disconnectFromServer();

	State state() const;
	bool isReady() const;
	int activeJobCount() const;
	int slotCount() const;
	QString serverName() const;

  signals:
	void stateChanged();
	void logMessage(const QString &message);
	void jobStarted(int jobId, const QString &contestant, const QString &taskTitle);
	void jobFinished(int jobId, const QString &contestant, const QString &taskTitle, bool success);

  private:
	struct Job;

	void setState(State state);
	void readMessages();
	void handleMessage(const QJsonObject &message);
	void startJob(const QJsonObject &message);
	void finishJob(int jobId);
	void endSession(const QString &reason);
	void send(const QJsonObject &message);
	void sendProgress(int jobId, const QJsonObject &progress);
	void sendJobError(int jobId, const QString &reason);

	QTcpSocket socket;
	QByteArray buffer;
	QThreadPool threadPool;
	QHash<int, Job *> jobs;
	SettingsProvider settingsProvider;
	ContestProvider contestProvider;
	State stateValue = State::Disconnected;
	QString serverNameValue;
	QString workerName;
	QString sharedSecret;
	int slotCountValue = 1;
};
