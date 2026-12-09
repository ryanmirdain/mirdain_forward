#include "printers/PrinterProbe.h"

QString ProbeResult::outcomeName() const
{
    switch (outcome) {
    case Outcome::Confirmed: return "confirmed";
    case Outcome::Reachable: return "reachable";
    case Outcome::WrongPrinter: return "wrong_printer";
    case Outcome::Unreachable: return "unreachable";
    }
    return {};
}

ReachabilityProbe::ReachabilityProbe(const QString &host, int port)
    : host(host), port(port)
{
    deadline.setSingleShot(true);
    connect(&deadline, &QTimer::timeout, this, [this] {
        finish(ProbeResult::Outcome::Unreachable, QString("Nothing answered at %1:%2.").arg(this->host).arg(this->port));
    });
    connect(&socket, &QTcpSocket::connected, this, [this] {
        // Closing it must not report an error.
        socket.disconnect(this);
        socket.abort();
        reachable();
    });
    connect(&socket, &QTcpSocket::errorOccurred, this, [this] {
        finish(ProbeResult::Outcome::Unreachable,
            QString("Couldn’t connect to %1:%2: %3.").arg(this->host).arg(this->port).arg(socket.errorString()));
    });
}

void ReachabilityProbe::start()
{
    deadline.start(timeoutMs);
    socket.connectToHost(host, quint16(port));
}

void ReachabilityProbe::reachable()
{
    finish(ProbeResult::Outcome::Reachable,
        QString("Something accepts connections at %1:%2, but this kind of printer can’t confirm which device it is.")
            .arg(host).arg(port));
}

void ReachabilityProbe::finish(ProbeResult::Outcome outcome, const QString &detail)
{
    if (done) return;
    done = true;
    deadline.stop();
    socket.disconnect(this);
    socket.abort();
    emit finished({outcome, detail});
}

MonitorProbe::MonitorProbe(const QString &host, int port, std::unique_ptr<PrinterMonitor> monitor)
    : ReachabilityProbe(host, port), monitor(std::move(monitor))
{
    poll.setInterval(200);
    connect(&poll, &QTimer::timeout, this, [this] {
        const auto status = this->monitor->status();
        const auto error = status.value("error").toString();
        if (status.value("connected").toBool()) {
            finish(ProbeResult::Outcome::Confirmed, QString("The printer at %1 answered.").arg(this->host));
        } else if (!error.isEmpty()) {
            finish(ProbeResult::Outcome::WrongPrinter, error);
        } else if (elapsed.elapsed() >= timeoutMs) {
            finish(ProbeResult::Outcome::WrongPrinter,
                QString("Something accepts connections at %1:%2, but it didn’t answer as this printer.").arg(this->host).arg(this->port));
        } else return;
        poll.stop();
        this->monitor.reset();
    });
}

void MonitorProbe::reachable()
{
    // The port check spent part of the time; the monitor gets the full timeout of its own.
    deadline.stop();
    elapsed.start();
    monitor->start();
    poll.start();
}
