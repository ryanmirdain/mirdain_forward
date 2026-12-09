#pragma once

#include "printers/CameraFeed.h"

#include <QMutex>
#include <QUrl>

#include <atomic>
#include <thread>

// An RTSP or RTSPS camera, such as a Bambu X1, H2 or X2 chamber camera or a Prusa Buddy3D. FFmpeg
// reads and decodes the stream on its own thread and keeps a JPEG of the latest frame, about one a
// second.
class RtspCamera : public CameraFeed {
public:
    // url: the stream, with any credentials. name: the camera in messages, such as "Bambu camera".
    // openHint: what to check when the stream won't open, added to that message.
    RtspCamera(const QUrl &url, const QString &name, const QString &openHint);
    ~RtspCamera() override;
    void start() override;
    QByteArray frame() const override;
    qint64 frameAt() const override;
    bool connected() const override;

private:
    QUrl url;
    QString name;
    QString openHint;
    std::thread reader;
    std::atomic_bool stopping = false;
    mutable QMutex mutex;
    QByteArray latest;
    qint64 latestAt = 0;

    void read();
    void fail(const QString &message);
};
