#pragma once

#include <QByteArray>
#include <QObject>

// A printer camera's latest frame as JPEG. It emits failed once and stops; the monitor starts a
// new one to try again.
class CameraFeed : public QObject {
    Q_OBJECT

public:
    virtual void start() = 0;
    virtual QByteArray frame() const = 0;
    virtual qint64 frameAt() const = 0;
    virtual bool connected() const = 0;

signals:
    void failed(const QString &message);
};
