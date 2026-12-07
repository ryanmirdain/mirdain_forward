#pragma once

#include <QByteArray>
#include <QObject>
#include <QSslSocket>
#include <QTimer>

// A Bambu P1/A1 chamber camera: JPEG frames over TLS on port 6000, after an 80-byte login
// with the LAN access code. X1 and H2 cameras stream RTSP on port 322 instead.
class BambuCamera : public QObject {
    Q_OBJECT

public:
    BambuCamera(const QString &host, const QString &accessCode);
    ~BambuCamera() override;
    void start();
    QByteArray frame() const { return latest; }
    qint64 frameAt() const { return latestAt; }
    bool connected() const { return socket.state() == QAbstractSocket::ConnectedState && !latest.isEmpty(); }

signals:
    void failed(const QString &message);

private:
    QSslSocket socket;
    QTimer stalled;
    QString host;
    QString accessCode;
    QByteArray buffer;
    QByteArray latest;
    qint64 latestAt = 0;
    bool done = false;

    void read();
    void finish(const QString &error);
};
