#include "printers/MirdainSender.h"
#include "printers/UploadProgress.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrlQuery>

std::unique_ptr<PrinterSendJob> MirdainSender::createJob(const QJsonObject &connection) const
{
    return std::make_unique<MirdainSendJob>(connection, autoLevelBedEnabled());
}

MirdainSendJob::MirdainSendJob(const QJsonObject &connection, bool autoLevelBed)
    : PrinterSendJob(autoLevelBed)
{
    origin = connectionUrl(connection, "http", 8780);
}

// One request uploads the G-code and starts it; the client answers 409 while it prints.
void MirdainSendJob::send(PrinterFile file)
{
    report(SendStage::Uploading, "Sending to Mirdain Link Client…");
    auto url = origin;
    url.setPath("/print");
    url.setQuery(QUrlQuery{{"filename", file.filename}});
    QNetworkRequest request(url);
    request.setTransferTimeout(0);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "text/x-gcode");
    auto *reply = network.post(request, file.data);
    reportUploadProgress(this, reply, "G-code", file.data.size());
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError) {
            emit completed();
            return;
        }
        auto reason = QJsonDocument::fromJson(reply->readAll()).object().value("error").toString();
        emit failed("Mirdain Link Client didn't start the print: " + (reason.isEmpty() ? reply->errorString() : reason));
    });
}
