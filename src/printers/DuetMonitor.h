#pragma once

#include "printers/PrinterMonitor.h"

#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

#include <functional>

class QNetworkReply;

// Polls a RepRapFirmware 3 printer's object model, standalone (rr_ requests) or with an SBC
// (DSF), as DuetSender connects to it. Duet boards have no camera.
class DuetMonitor : public PrinterMonitor {
public:
    explicit DuetMonitor(const QJsonObject &connection);
    ~DuetMonitor() override;
    void start() override;
    QJsonObject status() const override;
    void control(const QJsonObject &command) override;

private:
    QNetworkAccessManager network;
    QUrl origin;
    QString password;
    QByteArray sessionKey;
    bool sbc = false;
    QTimer poller;
    QTimer reconnect;
    int retries = 0; // Reconnects since the printer last reported.
    bool online = false;
    bool cancelAfterPause = false;
    QJsonObject report; // The object model keys Forward reads.
    QString error;
    qint64 updatedAt = 0;

    QNetworkRequest request(const QString &path, const QString &query = {}) const;
    // Calls next with the body after HTTP success; otherwise fails the connection when polling,
    // or only records the error for a control command.
    void call(QNetworkReply *reply, const QString &action, bool polling, std::function<void(const QByteArray &)> next);
    void connectBoard();
    void poll();
    void pollKey(int index, QJsonObject model);
    void receive(const QJsonObject &model);
    void fail(const QString &message);
    void sendGcode(QStringList lines);
};
