#pragma once

#include "printers/PrinterProbe.h"

#include <QJsonObject>
#include <QMqttClient>
#include <QSslConfiguration>
#include <QTimer>

#include <memory>

// Logs in to the printer's LAN MQTT with the access code and asks the serial number's report
// topic for a status push. Confirmed once a report arrives there; a rejected login or a printer
// that never reports under that serial is WrongPrinter. A printer that doesn't answer may be
// asleep: like Forward's other Bambu connections, the probe wakes it and tries again, up to
// BambuWakeAttempts connections BambuWakeDelay apart, before calling it Unreachable. Never opens
// the camera.
class BambuProbe : public PrinterProbe {
public:
    explicit BambuProbe(const QJsonObject &connection);
    ~BambuProbe() override;
    void start() override;

private:
    QString host;
    int port;
    QString serial;
    QString accessCode;
    QMqttClient mqtt;
    QTimer deadline;
    QSslConfiguration tls;
    int attempts = 0;
    bool done = false;

    void connectMqtt();
    void finish(ProbeResult::Outcome outcome, const QString &detail);
};
