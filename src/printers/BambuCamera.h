#pragma once

#include "printers/CameraFeed.h"

#include <QSslSocket>
#include <QTimer>

// A Bambu P1/A1 chamber camera: JPEG frames over TLS on port 6000, after an 80-byte login
// with the LAN access code. X1, H2 and X2 cameras stream RTSP on port 322 instead (RtspCamera).
class BambuCamera : public CameraFeed {
public:
    BambuCamera(const QString &host, const QString &accessCode);
    ~BambuCamera() override;
    void start() override;
    QByteArray frame() const override { return latest; }
    qint64 frameAt() const override { return latestAt; }
    bool connected() const override { return socket.state() == QAbstractSocket::ConnectedState && !latest.isEmpty(); }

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
