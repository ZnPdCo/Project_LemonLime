/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#pragma once

#include "core/taskresult.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>

class Settings;
class Task;

// Wire format shared by the distributed judging server and its workers.
//
// A frame is a 4-byte big-endian payload length followed by a compact JSON
// object.  The contest data and the submissions are *not* transferred: every
// machine is expected to have an identical contest directory (the same data and
// source trees).  Only the task definition, per-job judging settings and the
// resulting TaskResult travel over the network.
//
// The transport is intentionally isolated from the job semantics.  Replacing
// QTcpServer/QTcpSocket with an HTTP/WebSocket transport does not change these
// JSON messages or the result format.
namespace DistributedJudge {

	enum class FrameStatus { Incomplete, Message, Error };

	constexpr int ProtocolVersion = 1;
	constexpr quint32 MaximumFrameSize = 64 * 1024 * 1024;

	QByteArray encodeFrame(const QJsonObject &message);
	FrameStatus takeFrame(QByteArray &buffer, QJsonObject &message, QString *error = nullptr);

	QJsonObject taskToJson(const Task &task);

	// Digests ignore compilerConfiguration on purpose: each machine may use its
	// own locally configured compiler with the same task/data set.
	QString taskDigest(const Task &task);
	QString contestDigest(const QList<Task *> &tasks);

	QJsonObject taskResultToJson(const TaskResult &result);
	bool taskResultFromJson(const QJsonObject &json, TaskResult &result, QString *error = nullptr);

	QJsonObject judgeSettingsToJson(const Settings &settings);
	void applyJudgeSettings(Settings &settings, const QJsonObject &json);

} // namespace DistributedJudge
