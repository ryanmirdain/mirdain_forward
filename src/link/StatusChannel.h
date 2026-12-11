#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QLocalSocket>
#include <QTimer>

// Link's side of LinkStatus.h's local socket: sends the app every printer's state. Without the
// app listening (Link running on its own), it tries again every few seconds and sends nothing.
// The latest list goes out whenever it connects, so the app never misses the current state.
class StatusChannel : public QObject {
public:
    StatusChannel();
    void start();
    void send(const QJsonArray &printers, const QString &error);
    // A task's step, sent only while the app is connected; it isn't kept for later.
    void sendTask(const QJsonObject &event);
    // A notice (LinkStatus.h's notice line), sent only while the app is connected.
    void sendNotice(const QJsonObject &notice);
    // The organization's printers changed; sent only while the app is connected.
    void sendPrintersChanged();

private:
    QLocalSocket socket;
    QTimer retry;
    QJsonArray latest;
    QString latestError;
    // Nothing goes out before Link first lists its printers, so the app shows it still looking.
    bool listed = false;
    void write();
};
