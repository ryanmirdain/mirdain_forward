#include "printers/BambuDiscovery.h"

#include <QCoreApplication>
#include <QHostInfo>
#include <QNetworkDatagram>
#include <QTimer>
#include <QUdpSocket>

#include <memory>

static QByteArray search(int port)
{
    return "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:" + QByteArray::number(port) + "\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
        "ST: urn:bambulab-com:device:3dprinter:1\r\n\r\n";
}

static QString usn(const QByteArray &packet)
{
    for (const auto &line : packet.split('\n')) {
        const auto colon = line.indexOf(':');
        if (colon > 0 && line.left(colon).trimmed().compare("USN", Qt::CaseInsensitive) == 0)
            return QString::fromUtf8(line.mid(colon + 1)).trimmed();
    }
    return {};
}

void wakeBambu(const QString &host)
{
    QHostInfo::lookupHost(host, QCoreApplication::instance(), [](const QHostInfo &info) {
        for (const auto &address : info.addresses())
            if (address.protocol() == QAbstractSocket::IPv4Protocol) {
                QUdpSocket socket;
                for (const auto port : {2021, 1990}) socket.writeDatagram(search(port), address, port);
                return;
            }
    });
}

void findBambuSerial(const QString &host, QObject *context, std::function<void(const QString &serial)> done)
{
    QHostInfo::lookupHost(host, context, [context, done](const QHostInfo &info) {
        QHostAddress printer;
        for (const auto &address : info.addresses())
            if (address.protocol() == QAbstractSocket::IPv4Protocol) { printer = address; break; }
        if (printer.isNull()) {
            done({});
            return;
        }
        auto *socket = new QUdpSocket(context);
        auto *retry = new QTimer(socket);
        auto *timeout = new QTimer(socket);
        auto finished = std::make_shared<bool>(false);
        const auto finish = [socket, done, finished](const QString &serial) {
            if (*finished) return;
            *finished = true;
            socket->deleteLater();
            done(serial);
        };
        QObject::connect(socket, &QUdpSocket::readyRead, socket, [socket, printer, finish] {
            while (socket->hasPendingDatagrams()) {
                const auto datagram = socket->receiveDatagram();
                if (!datagram.senderAddress().isEqual(printer, QHostAddress::TolerantConversion)) continue;
                const auto serial = usn(datagram.data());
                if (!serial.isEmpty()) return finish(serial);
            }
        });
        QObject::connect(timeout, &QTimer::timeout, socket, [finish] { finish({}); });
        socket->bind(QHostAddress::AnyIPv4, 0);
        // UDP can drop a packet, and an idle P1P's Wi-Fi can sleep until the network wakes it.
        // Ask BambuWakeAttempts times BambuWakeDelay apart, like the other Bambu connections.
        auto attempts = std::make_shared<int>(0);
        const auto ask = [socket, printer, retry, attempts] {
            for (const auto port : {2021, 1990}) socket->writeDatagram(search(port), printer, port);
            if (++*attempts >= BambuWakeAttempts) retry->stop();
        };
        QObject::connect(retry, &QTimer::timeout, socket, ask);
        ask();
        retry->start(BambuWakeDelay);
        timeout->setSingleShot(true);
        timeout->start((BambuWakeAttempts - 1) * BambuWakeDelay + 3000);
    });
}
