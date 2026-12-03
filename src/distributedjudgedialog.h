/*
 * SPDX-FileCopyrightText: 2026 Project LemonLime
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 */

#pragma once

#include <QDialog>

#include <functional>

class Contest;
class QCloseEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class RemoteJudgeClient;
class RemoteJudgeServer;

// One dialog to configure the two modes of the same executable: listen as a
// judging server, or connect to one as a worker.  The server/client objects live
// in LemonLime, so hiding the dialog keeps the session running.
class DistributedJudgeDialog : public QDialog {
	Q_OBJECT

  public:
	DistributedJudgeDialog(RemoteJudgeServer *server, RemoteJudgeClient *client,
	                       std::function<Contest *()> contestProvider, QWidget *parent = nullptr);

	void showServerTab();
	void showWorkerTab();

  protected:
	void closeEvent(QCloseEvent *event) override;

  private:
	void startServer();
	void stopServer();
	void connectWorker();
	void disconnectWorker();
	void refreshServer();
	void refreshWorker();
	void appendLog(QPlainTextEdit *log, const QString &message);

	RemoteJudgeServer *server;
	RemoteJudgeClient *client;
	std::function<Contest *()> contestProvider;

	QTabWidget *tabs{};
	QSpinBox *serverPort{};
	QLineEdit *serverSecret{};
	QPushButton *serverButton{};
	QLabel *serverStatus{};
	QListWidget *workerList{};
	QPlainTextEdit *serverLog{};

	QLineEdit *workerHost{};
	QSpinBox *workerPort{};
	QLineEdit *workerName{};
	QLineEdit *workerSecret{};
	QPushButton *workerButton{};
	QLabel *workerStatus{};
	QLabel *workerContest{};
	QPlainTextEdit *workerLog{};
};
