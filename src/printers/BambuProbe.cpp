#include "printers/BambuProbe.h"
#include "printers/BambuDiscovery.h"
#include "printers/BambuMqtt.h"
#include "printers/PrinterSendJob.h"

#include <QAbstractSocket>
#include <QJsonDocument>
#include <QMqttSubscription>
#include <QSslConfiguration>
#include <QSslSocket>

#include <stdexcept>

BambuProbe::BambuProbe(const QJsonObject &connection)
{
    const auto url = PrinterSendJob::connectionUrl(connection, "mqtts", 8883);
    host = url.host();
    port = url.port();
    serial = connection.value("serial_number").toString().trimmed();
    accessCode = connection.value("access_code").toString().trimmed();
    if (serial.isEmpty() || serial.contains('/') || serial.contains('+') || serial.contains('#') || accessCode.isEmpty())
        throw std::runtime_error("Bambu LAN requires serial_number and access_code from the printer's LAN settings.");
    deadline.setSingleShot(true);
    connect(&deadline, &QTimer::timeout, this, [this] {
        if (mqtt.state() == QMqttClient::Connected)
            finish(ProbeResult::Outcome::WrongPrinter, QString("The printer at %1:%2 accepted the access code but didn’t report as "
                "serial %3. Check the serial number.").arg(host).arg(port).arg(serial));
        else
            finish(ProbeResult::Outcome::Unreachable, QString("Nothing answered at %1:%2. Check the printer’s address and that it’s "
                "on this network, in LAN mode.").arg(host).arg(port));
    });
}

BambuProbe::~BambuProbe()
{
    mqtt.disconnect(this);
    mqtt.disconnectFromHost();
}

void BambuProbe::start()
{
    mqtt.setHostname(host);
    mqtt.setPort(port);
    mqtt.setProtocolVersion(QMqttClient::MQTT_3_1_1);
    mqtt.setUsername("bblp");
    mqtt.setPassword(accessCode);
    const auto report = QMqttTopicName("device/" + serial + "/report");
    connect(&mqtt, &QMqttClient::connected, this, [this] {
        mqtt.subscribe(QMqttTopicFilter("device/" + serial + "/report"));
        mqtt.publish(QMqttTopicName("device/" + serial + "/request"), QJsonDocument(QJsonObject{{"pushing",
            QJsonObject{{"command", "pushall"}, {"sequence_id", "0"}, {"version", 1}, {"push_target", 1}}}})
            .toJson(QJsonDocument::Compact));
    });
    connect(&mqtt, &QMqttClient::messageReceived, this, [this, report](const QByteArray &, const QMqttTopicName &topic) {
        if (topic == report)
            finish(ProbeResult::Outcome::Confirmed, QString("Bambu printer %1 answered at %2.").arg(serial, host));
    });
    connect(&mqtt, &QMqttClient::errorChanged, this, [this](QMqttClient::ClientError error) {
        if (error == QMqttClient::NoError) return;
        // Nothing answered only when the connection itself failed; a failed TLS handshake or a
        // dropped session means something answered that isn't a Bambu, as does a rejected login.
        const auto *socket = qobject_cast<const QAbstractSocket *>(mqtt.transport());
        const auto socketError = socket ? socket->error() : QAbstractSocket::UnknownSocketError;
        const auto unreachable = error == QMqttClient::TransportInvalid && (socketError == QAbstractSocket::ConnectionRefusedError
            || socketError == QAbstractSocket::HostNotFoundError || socketError == QAbstractSocket::NetworkError
            || socketError == QAbstractSocket::SocketTimeoutError);
        // A sleeping printer refuses or ignores connections until woken.
        if (unreachable && attempts < BambuWakeAttempts) {
            wakeBambu(host);
            QTimer::singleShot(BambuWakeDelay, this, [this] { if (!done) connectMqtt(); });
            return;
        }
        finish(unreachable ? ProbeResult::Outcome::Unreachable : ProbeResult::Outcome::WrongPrinter, bambuMqttError(mqtt, error));
    });
    // Time for every wake attempt, then the usual wait on the last.
    deadline.start(timeoutMs + (BambuWakeAttempts - 1) * BambuWakeDelay);
    tls = QSslConfiguration::defaultConfiguration();
    tls.setPeerVerifyMode(QSslSocket::VerifyNone);
    connectMqtt();
}

void BambuProbe::connectMqtt()
{
    ++attempts;
    mqtt.connectToHostEncrypted(tls);
}

void BambuProbe::finish(ProbeResult::Outcome outcome, const QString &detail)
{
    if (done) return;
    done = true;
    deadline.stop();
    mqtt.disconnect(this);
    mqtt.disconnectFromHost();
    emit finished({outcome, detail});
}
