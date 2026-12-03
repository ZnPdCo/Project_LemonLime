/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "core/distributedjudgeprotocol.h"

#include "base/LemonUtils.hpp"
#include "base/settings.h"
#include "core/task.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>

namespace DistributedJudge {

	QByteArray encodeFrame(const QJsonObject &message) {
		const QByteArray payload = QJsonDocument(message).toJson(QJsonDocument::Compact);
		const quint32 size = static_cast<quint32>(payload.size());
		QByteArray frame;
		frame.reserve(4 + payload.size());
		frame.append(static_cast<char>((size >> 24) & 0xff));
		frame.append(static_cast<char>((size >> 16) & 0xff));
		frame.append(static_cast<char>((size >> 8) & 0xff));
		frame.append(static_cast<char>(size & 0xff));
		frame.append(payload);
		return frame;
	}

	FrameStatus takeFrame(QByteArray &buffer, QJsonObject &message, QString *error) {
		if (buffer.size() < 4)
			return FrameStatus::Incomplete;

		const auto byte = [&buffer](int index) {
			return static_cast<quint32>(static_cast<unsigned char>(buffer.at(index)));
		};
		const quint32 length = (byte(0) << 24) | (byte(1) << 16) | (byte(2) << 8) | byte(3);

		if (length == 0 || length > MaximumFrameSize) {
			if (error)
				*error = QStringLiteral("Invalid distributed judging frame length: %1").arg(length);
			buffer.clear();
			return FrameStatus::Error;
		}

		if (static_cast<quint32>(buffer.size() - 4) < length)
			return FrameStatus::Incomplete;

		const QByteArray payload = buffer.mid(4, static_cast<int>(length));
		buffer.remove(0, static_cast<int>(4 + length));

		QJsonParseError parseError{};
		const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
		if (parseError.error != QJsonParseError::NoError || ! document.isObject()) {
			if (error)
				*error =
				    QStringLiteral("Invalid distributed judging message: %1").arg(parseError.errorString());
			return FrameStatus::Error;
		}

		message = document.object();
		return FrameStatus::Message;
	}

	QJsonObject taskToJson(const Task &task) {
		QJsonObject json;
		task.writeToJson(json);
		return json;
	}

	namespace {
		QByteArray canonicalTaskJson(const Task &task) {
			QJsonObject json = taskToJson(task);
			// Compiler names and compiler choices are machine-local.
			json.remove(QStringLiteral("compilerConfiguration"));
			return QJsonDocument(json).toJson(QJsonDocument::Compact);
		}

		QString sha256(const QByteArray &data) {
			return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
		}
	} // namespace

	QString taskDigest(const Task &task) { return sha256(canonicalTaskJson(task)); }

	QString contestDigest(const QList<Task *> &tasks) {
		QJsonArray array;
		for (const Task *task : tasks) {
			if (! task)
				continue;
			QJsonObject json = taskToJson(*task);
			json.remove(QStringLiteral("compilerConfiguration"));
			array.append(json);
		}
		return sha256(QJsonDocument(array).toJson(QJsonDocument::Compact));
	}

	QJsonObject taskResultToJson(const TaskResult &result) {
		QJsonObject json;
		json.insert(QStringLiteral("judged"), result.judged);
		json.insert(QStringLiteral("compileState"), static_cast<int>(result.compileState));
		json.insert(QStringLiteral("compileMessage"), result.compileMessage);
		json.insert(QStringLiteral("sourceFile"), result.sourceFile);
		Lemon::writeJson(result.inputFiles, QStringLiteral("inputFiles"), json);
		Lemon::writeJson(result.result, QStringLiteral("result"), json);
		Lemon::writeJson(result.message, QStringLiteral("message"), json);
		Lemon::writeJson(result.score, QStringLiteral("score"), json);
		Lemon::writeJson(result.timeUsed, QStringLiteral("timeUsed"), json);
		Lemon::writeJson(result.memoryUsed, QStringLiteral("memoryUsed"), json);
		return json;
	}

	bool taskResultFromJson(const QJsonObject &json, TaskResult &result, QString *error) {
		const auto fail = [error](const QString &message) {
			if (error)
				*error = message;
			return false;
		};

		if (! json.value(QStringLiteral("judged")).isBool())
			return fail(QStringLiteral("Task result is missing the judged flag"));
		if (! json.value(QStringLiteral("compileState")).isDouble())
			return fail(QStringLiteral("Task result is missing the compile state"));

		result = TaskResult{};
		result.judged = json.value(QStringLiteral("judged")).toBool();
		result.compileState = static_cast<CompileState>(json.value(QStringLiteral("compileState")).toInt());
		result.compileMessage = json.value(QStringLiteral("compileMessage")).toString();
		result.sourceFile = json.value(QStringLiteral("sourceFile")).toString();

		if (Lemon::readJson(result.inputFiles, QStringLiteral("inputFiles"), json) == -1)
			return fail(QStringLiteral("Task result has invalid input file list"));
		if (Lemon::readJson(result.result, QStringLiteral("result"), json) == -1)
			return fail(QStringLiteral("Task result has invalid result list"));
		if (Lemon::readJson(result.message, QStringLiteral("message"), json) == -1)
			return fail(QStringLiteral("Task result has invalid message list"));
		if (Lemon::readJson(result.score, QStringLiteral("score"), json) == -1)
			return fail(QStringLiteral("Task result has invalid score list"));
		if (Lemon::readJson(result.timeUsed, QStringLiteral("timeUsed"), json) == -1)
			return fail(QStringLiteral("Task result has invalid time list"));
		if (Lemon::readJson(result.memoryUsed, QStringLiteral("memoryUsed"), json) == -1)
			return fail(QStringLiteral("Task result has invalid memory list"));
		return true;
	}

	QJsonObject judgeSettingsToJson(const Settings &settings) {
		QJsonObject json;
		json.insert(QStringLiteral("compileTimeLimit"), settings.getCompileTimeLimit());
		json.insert(QStringLiteral("specialJudgeTimeLimit"), settings.getSpecialJudgeTimeLimit());
		json.insert(QStringLiteral("fileSizeLimit"), settings.getFileSizeLimit());
		json.insert(QStringLiteral("rejudgeTimes"), settings.getRejudgeTimes());
		json.insert(QStringLiteral("defaultExtraTimeRatio"), settings.getDefaultExtraTimeRatio());
		return json;
	}

	void applyJudgeSettings(Settings &settings, const QJsonObject &json) {
		const auto intValue = [&json](const QString &key, int &value) {
			const QJsonValue candidate = json.value(key);
			if (candidate.isDouble())
				value = candidate.toInt();
		};
		const auto doubleValue = [&json](const QString &key, double &value) {
			const QJsonValue candidate = json.value(key);
			if (candidate.isDouble())
				value = candidate.toDouble();
		};

		int compileTimeLimit = settings.getCompileTimeLimit();
		int specialJudgeTimeLimit = settings.getSpecialJudgeTimeLimit();
		int fileSizeLimit = settings.getFileSizeLimit();
		int rejudgeTimes = settings.getRejudgeTimes();
		double extraTimeRatio = settings.getDefaultExtraTimeRatio();

		intValue(QStringLiteral("compileTimeLimit"), compileTimeLimit);
		intValue(QStringLiteral("specialJudgeTimeLimit"), specialJudgeTimeLimit);
		intValue(QStringLiteral("fileSizeLimit"), fileSizeLimit);
		intValue(QStringLiteral("rejudgeTimes"), rejudgeTimes);
		doubleValue(QStringLiteral("defaultExtraTimeRatio"), extraTimeRatio);

		settings.setCompileTimeLimit(compileTimeLimit);
		settings.setSpecialJudgeTimeLimit(specialJudgeTimeLimit);
		settings.setFileSizeLimit(fileSizeLimit);
		settings.setRejudgeTimes(rejudgeTimes);
		settings.setDefaultExtraTimeRatio(extraTimeRatio);
	}

} // namespace DistributedJudge
