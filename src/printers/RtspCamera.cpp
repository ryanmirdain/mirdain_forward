#include "printers/RtspCamera.h"

#include <QDateTime>
#include <QMetaObject>

#include <chrono>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

// The stream sends many frames a second; silence this long means it stopped.
constexpr qint64 StallTimeout = 20000;
// One JPEG a second, as the port 6000 cameras send, at most this wide.
constexpr qint64 FrameInterval = 1000;
constexpr int MaxWidth = 1280;

static qint64 steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static QString ffmpegError(int code)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return QString::fromUtf8(text);
}

RtspCamera::RtspCamera(const QUrl &url, const QString &name, const QString &openHint)
    : url(url), name(name), openHint(openHint)
{
}

RtspCamera::~RtspCamera()
{
    stopping = true;
    if (reader.joinable()) reader.join();
}

void RtspCamera::start()
{
    reader = std::thread([this] { read(); });
}

QByteArray RtspCamera::frame() const
{
    QMutexLocker lock(&mutex);
    return latest;
}

qint64 RtspCamera::frameAt() const
{
    QMutexLocker lock(&mutex);
    return latestAt;
}

bool RtspCamera::connected() const
{
    QMutexLocker lock(&mutex);
    return latestAt && QDateTime::currentMSecsSinceEpoch() - latestAt < StallTimeout;
}

// Reports on the camera's thread; the monitor hears it on its own and replaces this camera.
void RtspCamera::fail(const QString &message)
{
    if (stopping) return;
    QMetaObject::invokeMethod(this, [this, message] { emit failed(message); }, Qt::QueuedConnection);
}

void RtspCamera::read()
{
    const auto where = QString("%1:%2").arg(url.host()).arg(url.port(url.scheme() == "rtsps" ? 322 : 554));
    // Blocking FFmpeg calls give up when the camera is closed or the stream stalls.
    std::atomic<qint64> activity = steadyMs();
    struct Interrupt { RtspCamera *camera; std::atomic<qint64> *activity; } interrupt{this, &activity};

    AVFormatContext *format = avformat_alloc_context();
    format->interrupt_callback = {[](void *opaque) -> int {
        const auto *self = static_cast<Interrupt *>(opaque);
        return self->camera->stopping || steadyMs() - *self->activity > StallTimeout;
    }, &interrupt};
    AVDictionary *options = nullptr;
    av_dict_set(&options, "rtsp_transport", "tcp", 0);
    // Printers' LAN cameras, such as Bambu's, use self-signed certificates.
    av_dict_set(&options, "tls_verify", "0", 0);
    av_dict_set(&options, "timeout", "10000000", 0);
    av_dict_set(&options, "fflags", "nobuffer", 0);
    int result = avformat_open_input(&format, url.toString(QUrl::FullyEncoded).toUtf8().constData(), nullptr, &options);
    av_dict_free(&options);
    if (result < 0) {
        // avformat_open_input frees the context when it fails.
        fail(QString("Couldn’t open the %1 stream at %2 (%3). %4").arg(name, where, ffmpegError(result), openHint));
        return;
    }

    const AVCodec *decoder = nullptr;
    AVCodecContext *decoding = nullptr, *encoding = nullptr;
    SwsContext *scaler = nullptr;
    AVPacket *packet = av_packet_alloc(), *jpeg = av_packet_alloc();
    AVFrame *decoded = av_frame_alloc(), *scaled = av_frame_alloc();
    QString error;
    int stream = -1;
    qint64 lastJpeg = 0;

    if ((result = avformat_find_stream_info(format, nullptr)) < 0
        || (stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0)) < 0) {
        error = QString("The %1 at %2 sent no video stream (%3).").arg(name, where, ffmpegError(result < 0 ? result : stream));
    } else {
        decoding = avcodec_alloc_context3(decoder);
        avcodec_parameters_to_context(decoding, format->streams[stream]->codecpar);
        decoding->thread_count = 2;
        if ((result = avcodec_open2(decoding, decoder, nullptr)) < 0)
            error = QString("Couldn’t decode the %1's video (%2).").arg(name, ffmpegError(result));
    }

    while (error.isEmpty() && !stopping) {
        if ((result = av_read_frame(format, packet)) < 0) {
            error = stopping ? QString() : steadyMs() - activity > StallTimeout
                ? QString("The %1 at %2 sent no image. Check that the camera is on.").arg(name, where)
                : QString("The %1 stream at %2 ended (%3).").arg(name, where, ffmpegError(result));
            break;
        }
        activity = steadyMs();
        if (packet->stream_index == stream && avcodec_send_packet(decoding, packet) >= 0) {
            while (avcodec_receive_frame(decoding, decoded) >= 0) {
                if (steadyMs() - lastJpeg < FrameInterval) continue;
                lastJpeg = steadyMs();
                // Scaled once to its JPEG size, at most MaxWidth wide and even in both dimensions.
                const int width = qMin(decoded->width, MaxWidth) & ~1;
                const int height = int(qint64(decoded->height) * width / decoded->width) & ~1;
                if (!encoding || encoding->width != width || encoding->height != height) {
                    avcodec_free_context(&encoding);
                    encoding = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MJPEG));
                    encoding->width = width;
                    encoding->height = height;
                    // Full-range YUV, as JPEG stores it.
                    encoding->pix_fmt = AV_PIX_FMT_YUV420P;
                    encoding->color_range = AVCOL_RANGE_JPEG;
                    encoding->time_base = {1, 1};
                    encoding->flags |= AV_CODEC_FLAG_QSCALE;
                    if ((result = avcodec_open2(encoding, encoding->codec, nullptr)) < 0) {
                        error = QString("Couldn’t encode the %1's image (%2).").arg(name, ffmpegError(result));
                        break;
                    }
                    av_frame_unref(scaled);
                    scaled->format = AV_PIX_FMT_YUV420P;
                    scaled->color_range = AVCOL_RANGE_JPEG;
                    scaled->width = width;
                    scaled->height = height;
                    av_frame_get_buffer(scaled, 0);
                }
                scaler = sws_getCachedContext(scaler, decoded->width, decoded->height, AVPixelFormat(decoded->format),
                    width, height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
                // From the video's range to full range.
                const auto *coefficients = sws_getCoefficients(SWS_CS_DEFAULT);
                sws_setColorspaceDetails(scaler, coefficients, decoded->color_range == AVCOL_RANGE_JPEG,
                    coefficients, 1, 0, 1 << 16, 1 << 16);
                sws_scale(scaler, decoded->data, decoded->linesize, 0, decoded->height, scaled->data, scaled->linesize);
                // Quality 5 of 2 (best) to 31.
                scaled->quality = 5 * FF_QP2LAMBDA;
                if (avcodec_send_frame(encoding, scaled) >= 0 && avcodec_receive_packet(encoding, jpeg) >= 0) {
                    QMutexLocker lock(&mutex);
                    latest = QByteArray(reinterpret_cast<const char *>(jpeg->data), jpeg->size);
                    latestAt = QDateTime::currentMSecsSinceEpoch();
                    av_packet_unref(jpeg);
                }
            }
        }
        av_packet_unref(packet);
    }

    sws_freeContext(scaler);
    av_frame_free(&decoded);
    av_frame_free(&scaled);
    av_packet_free(&packet);
    av_packet_free(&jpeg);
    avcodec_free_context(&encoding);
    avcodec_free_context(&decoding);
    avformat_close_input(&format);
    if (!error.isEmpty()) fail(error);
}
