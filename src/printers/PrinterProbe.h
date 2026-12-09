#pragma once

#include "printers/PrinterMonitor.h"

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QTimer>

#include <memory>

// What a probe learned about the printer at a connection's address.
struct ProbeResult {
    enum class Outcome {
        // The printer answered its protocol, as the printer the connection names where the
        // protocol says which one it is (a Bambu serial number).
        Confirmed,
        // Something accepts connections at the address, but this protocol has no way to confirm
        // it is the printer.
        Reachable,
        // Something answered, but not as this printer: another device, rejected credentials, or
        // another printer's serial number.
        WrongPrinter,
        // Nothing answered at the address.
        Unreachable,
    };
    Outcome outcome;
    QString detail;

    // "confirmed", "reachable", "wrong_printer" or "unreachable".
    QString outcomeName() const;
};

// One check that a printer answers at its connection, doing as little as the protocol allows and
// closing what it opened. Constructing a probe does not connect (it may validate the connection
// object and throw std::runtime_error); start() does, and finished follows once, within about
// 6 seconds.
class PrinterProbe : public QObject {
    Q_OBJECT

public:
    static constexpr int timeoutMs = 6000;
    virtual void start() = 0;

signals:
    void finished(const ProbeResult &result);
};

// Opens a TCP connection to the address and closes it: the least a probe can learn, for printers
// whose protocol has no read-only request to identify them. Reachable or Unreachable.
class ReachabilityProbe : public PrinterProbe {
public:
    ReachabilityProbe(const QString &host, int port);
    void start() override;

protected:
    QString host;
    int port;
    QTcpSocket socket;
    QTimer deadline;
    // Called once the address accepts the connection; the default reports Reachable.
    virtual void reachable();
    void finish(ProbeResult::Outcome outcome, const QString &detail);

private:
    bool done = false;
};

// Checks the address accepts connections, then starts the protocol's monitor and waits for its
// first report: Confirmed once the printer reports, WrongPrinter if it fails or stays silent.
// The monitor is destroyed as soon as the probe finishes, closing its connections.
class MonitorProbe : public ReachabilityProbe {
public:
    MonitorProbe(const QString &host, int port, std::unique_ptr<PrinterMonitor> monitor);

protected:
    void reachable() override;

private:
    std::unique_ptr<PrinterMonitor> monitor;
    QTimer poll;
    QElapsedTimer elapsed;
};
