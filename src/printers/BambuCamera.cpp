#include "printers/BambuCamera.h"

#include <QDateTime>
#include <QSslConfiguration>
#include <QtEndian>

constexpr int CameraPort = 6000;
// The camera sends about one frame a second; silence this long means it stopped.
constexpr int StallTimeout = 20000;

BambuCamera::BambuCamera(const QString &host, const QString &accessCode)
    : host(host), accessCode(accessCode)
{
    stalled.setSingleShot(true);
    connect(&stalled, &QTimer::timeout, this, [this] {
        finish(QString("The Bambu camera at %1:%2 sent no image. Check that the camera is on.").arg(this->host).arg(CameraPort));
    });
}

BambuCamera::~BambuCamera()
{
    socket.disconnect(this);
    socket.abort();
}

void BambuCamera::start()
{
    connect(&socket, &QSslSocket::encrypted, this, [this] {
        // Login: 0x40, 0x3000, two zero words, then the user and access code, each padded to 32 bytes.
        QByteArray login(80, '\0');
        qToLittleEndian<quint32>(0x40, login.data());
        qToLittleEndian<quint32>(0x3000, login.data() + 4);
        login.replace(16, 4, "bblp");
        login.replace(48, qMin(accessCode.toUtf8().size(), 32), accessCode.toUtf8().left(32));
        socket.write(login);
    });
    connect(&socket, &QSslSocket::readyRead, this, &BambuCamera::read);
    connect(&socket, &QSslSocket::errorOccurred, this, [this] {
        finish(QString("Couldn’t read the Bambu camera at %1:%2: %3").arg(host).arg(CameraPort).arg(socket.errorString()));
    });
    connect(&socket, &QSslSocket::disconnected, this, [this] { finish("The Bambu camera disconnected."); });
    // Bambu LAN services use the printer's self-signed certificate.
    auto tls = QSslConfiguration::defaultConfiguration();
    tls.setPeerVerifyMode(QSslSocket::VerifyNone);
    socket.setSslConfiguration(tls);
    stalled.start(StallTimeout);
    socket.connectToHostEncrypted(host, CameraPort);
}

// Each frame is a 16-byte header, starting with the little-endian JPEG size, then the JPEG.
void BambuCamera::read()
{
    buffer += socket.readAll();
    while (buffer.size() >= 16) {
        const auto size = qFromLittleEndian<quint32>(buffer.constData());
        if (size == 0 || size > 16 * 1024 * 1024) {
            finish("The Bambu camera sent data Forward does not recognize.");
            return;
        }
        if (buffer.size() < 16 + qsizetype(size)) return;
        const auto jpeg = buffer.mid(16, size);
        buffer.remove(0, 16 + size);
        if (!jpeg.startsWith("\xFF\xD8") || !jpeg.endsWith("\xFF\xD9")) {
            finish("The Bambu camera sent an image Forward could not read.");
            return;
        }
        latest = jpeg;
        latestAt = QDateTime::currentMSecsSinceEpoch();
        stalled.start(StallTimeout);
    }
}

void BambuCamera::finish(const QString &error)
{
    if (done) return;
    done = true;
    stalled.stop();
    socket.disconnect(this);
    socket.abort();
    emit failed(error);
}
