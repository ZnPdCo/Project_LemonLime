/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#include "distributedjudgedialog.h"

#include "core/contest.h"
#include "core/remotejudgeclient.h"
#include "core/remotejudgeserver.h"

#include <QCloseEvent>
#include <QDateTime>
#include <QDir>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QSysInfo>
#include <QTabWidget>
#include <QVBoxLayout>

#include <utility>

DistributedJudgeDialog::DistributedJudgeDialog(RemoteJudgeServer *server, RemoteJudgeClient *client,
                                               std::function<Contest *()> contestProvider, QWidget *parent)
    : QDialog(parent), server(server), client(client), contestProvider(std::move(contestProvider)) {
	setWindowTitle(tr("Multi-machine Judging"));
	setMinimumSize(640, 480);

	tabs = new QTabWidget(this);
	auto *layout = new QVBoxLayout(this);
	layout->addWidget(tabs);

	// ---------------------------------------------------------------- server
	auto *serverPage = new QWidget(tabs);
	auto *serverLayout = new QVBoxLayout(serverPage);

	auto *serverForm = new QFormLayout();
	serverPort = new QSpinBox(serverPage);
	serverPort->setRange(1024, 65535);
	serverPort->setValue(19198);
	serverSecret = new QLineEdit(serverPage);
	serverSecret->setEchoMode(QLineEdit::Password);
	serverSecret->setPlaceholderText(tr("Optional shared secret"));
	serverForm->addRow(tr("Listen port:"), serverPort);
	serverForm->addRow(tr("Shared secret:"), serverSecret);
	serverLayout->addLayout(serverForm);

	auto *serverButtons = new QHBoxLayout();
	serverButton = new QPushButton(tr("Start Server"), serverPage);
	serverStatus = new QLabel(serverPage);
	serverStatus->setWordWrap(true);
	serverButtons->addWidget(serverButton);
	serverButtons->addWidget(serverStatus, 1);
	serverLayout->addLayout(serverButtons);

	serverLayout->addWidget(new QLabel(tr("Connected workers:"), serverPage));
	workerList = new QListWidget(serverPage);
	workerList->setMaximumHeight(120);
	serverLayout->addWidget(workerList);

	serverLog = new QPlainTextEdit(serverPage);
	serverLog->setReadOnly(true);
	serverLayout->addWidget(serverLog, 1);
	tabs->addTab(serverPage, tr("Server"));

	// ---------------------------------------------------------------- worker
	auto *workerPage = new QWidget(tabs);
	auto *workerLayout = new QVBoxLayout(workerPage);

	auto *workerForm = new QFormLayout();
	workerHost = new QLineEdit(QStringLiteral("127.0.0.1"), workerPage);
	workerPort = new QSpinBox(workerPage);
	workerPort->setRange(1024, 65535);
	workerPort->setValue(19198);
	workerName = new QLineEdit(QSysInfo::machineHostName(), workerPage);
	workerSecret = new QLineEdit(workerPage);
	workerSecret->setEchoMode(QLineEdit::Password);
	workerSecret->setPlaceholderText(tr("Optional shared secret"));
	workerForm->addRow(tr("Server address:"), workerHost);
	workerForm->addRow(tr("Server port:"), workerPort);
	workerForm->addRow(tr("Worker name:"), workerName);
	workerForm->addRow(tr("Shared secret:"), workerSecret);
	workerLayout->addLayout(workerForm);

	auto *workerButtons = new QHBoxLayout();
	workerButton = new QPushButton(tr("Connect"), workerPage);
	workerStatus = new QLabel(workerPage);
	workerStatus->setWordWrap(true);
	workerButtons->addWidget(workerButton);
	workerButtons->addWidget(workerStatus, 1);
	workerLayout->addLayout(workerButtons);

	workerContest = new QLabel(workerPage);
	workerContest->setWordWrap(true);
	workerLayout->addWidget(workerContest);

	workerLog = new QPlainTextEdit(workerPage);
	workerLog->setReadOnly(true);
	workerLayout->addWidget(workerLog, 1);
	tabs->addTab(workerPage, tr("Worker"));

	connect(serverButton, &QPushButton::clicked, this, [this] {
		if (this->server->isListening())
			stopServer();
		else
			startServer();
	});
	connect(workerButton, &QPushButton::clicked, this, [this] {
		if (this->client->state() == RemoteJudgeClient::State::Ready)
			disconnectWorker();
		else
			connectWorker();
	});
	connect(server, &RemoteJudgeServer::workerListChanged, this, &DistributedJudgeDialog::refreshServer);
	connect(server, &RemoteJudgeServer::logMessage, this, [this](const QString &message) {
		appendLog(serverLog, message);
		refreshServer();
	});
	connect(client, &RemoteJudgeClient::stateChanged, this, [this] { refreshWorker(); });
	connect(client, &RemoteJudgeClient::logMessage, this,
	        [this](const QString &message) { appendLog(workerLog, message); });
	connect(client, &RemoteJudgeClient::jobStarted, this,
	        [this](int jobId, const QString &contestant, const QString &taskTitle) {
		        appendLog(workerLog, tr("Started #%1: %2 / %3").arg(jobId).arg(contestant, taskTitle));
		        refreshWorker();
	        });
	connect(client, &RemoteJudgeClient::jobFinished, this,
	        [this](int jobId, const QString &contestant, const QString &taskTitle, bool success) {
		        appendLog(workerLog,
		                  success ? tr("Finished #%1: %2 / %3").arg(jobId).arg(contestant, taskTitle)
		                          : tr("Not finished #%1: %2 / %3").arg(jobId).arg(contestant, taskTitle));
		        refreshWorker();
	        });

	refreshServer();
	refreshWorker();
}

void DistributedJudgeDialog::showServerTab() {
	tabs->setCurrentIndex(0);
	refreshServer();
	show();
	raise();
	activateWindow();
}

void DistributedJudgeDialog::showWorkerTab() {
	tabs->setCurrentIndex(1);
	refreshWorker();
	show();
	raise();
	activateWindow();
}

void DistributedJudgeDialog::closeEvent(QCloseEvent *event) {
	// The session is intentionally kept alive while the dialog is hidden.
	event->ignore();
	hide();
}

void DistributedJudgeDialog::startServer() {
	QString error;
	if (! server->listen(static_cast<quint16>(serverPort->value()), serverSecret->text(), &error)) {
		QMessageBox::warning(this, tr("Multi-machine Judging"),
		                     tr("Cannot listen on port %1: %2").arg(serverPort->value()).arg(error));
		return;
	}
	refreshServer();
}

void DistributedJudgeDialog::stopServer() {
	server->close();
	refreshServer();
}

void DistributedJudgeDialog::connectWorker() {
	QString error;
	if (! client->connectToServer(workerHost->text(), static_cast<quint16>(workerPort->value()),
	                              workerName->text(), workerSecret->text(), &error)) {
		QMessageBox::warning(this, tr("Multi-machine Judging"), error);
		return;
	}
	refreshWorker();
}

void DistributedJudgeDialog::disconnectWorker() {
	client->disconnectFromServer();
	refreshWorker();
}

void DistributedJudgeDialog::refreshServer() {
	const bool listening = server->isListening();
	serverButton->setText(listening ? tr("Stop Server") : tr("Start Server"));
	serverPort->setEnabled(! listening);
	serverSecret->setEnabled(! listening);

	if (listening) {
		serverStatus->setText(tr("Listening on port %1 — %2 worker(s), %3 idle slot(s)")
		                          .arg(server->port())
		                          .arg(server->workerCount())
		                          .arg(server->idleSlotCount()));
	} else {
		serverStatus->setText(tr("Not listening"));
	}

	workerList->clear();
	const auto infos = server->workerInfos();
	for (const auto &info : infos) {
		workerList->addItem(
		    tr("%1 (%2) — %3/%4 busy").arg(info.name, info.address).arg(info.busy).arg(info.slotCount));
	}
	if (infos.isEmpty())
		workerList->addItem(tr("No worker connected"));
}

void DistributedJudgeDialog::refreshWorker() {
	const auto state = client->state();
	const bool disconnected = state == RemoteJudgeClient::State::Disconnected;
	const bool ready = state == RemoteJudgeClient::State::Ready;

	workerHost->setEnabled(disconnected);
	workerPort->setEnabled(disconnected);
	workerName->setEnabled(disconnected);
	workerSecret->setEnabled(disconnected);
	workerButton->setEnabled(disconnected || ready);
	workerButton->setText(ready ? tr("Disconnect") : tr("Connect"));

	switch (state) {
		case RemoteJudgeClient::State::Disconnected:
			workerStatus->setText(tr("Not connected"));
			break;
		case RemoteJudgeClient::State::Connecting:
			workerStatus->setText(tr("Connecting..."));
			workerButton->setEnabled(false);
			break;
		case RemoteJudgeClient::State::Handshaking:
			workerStatus->setText(tr("Checking contest and authenticating..."));
			workerButton->setEnabled(false);
			break;
		case RemoteJudgeClient::State::Ready:
			workerStatus->setText(tr("Connected to %1 — %2 slot(s), %3 active job(s)")
			                          .arg(client->serverName())
			                          .arg(client->slotCount())
			                          .arg(client->activeJobCount()));
			break;
	}

	Contest *contest = contestProvider ? contestProvider() : nullptr;
	if (contest) {
		workerContest->setText(tr("Contest: %1 (%2 task(s))\nWorking directory: %3")
		                           .arg(contest->getContestTitle())
		                           .arg(contest->getTaskList().size())
		                           .arg(QDir::currentPath()));
	} else {
		workerContest->setText(
		    tr("No contest is open. Open the same contest directory (with data and source) as the "
		       "server before connecting."));
	}
}

void DistributedJudgeDialog::appendLog(QPlainTextEdit *log, const QString &message) {
	log->appendPlainText(QStringLiteral("[%1] %2").arg(
	    QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss")), message));
}
