#include "media_engine.h"
#include "gpu_effects.h"

#include <signalsmith-stretch/signalsmith-stretch.h>

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QPainter>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>

namespace simpli {
namespace {

// Render positions use 90 kHz ticks for precise clip boundaries. MPEG-4 Part 2
// rejects a 1/90000 encoder time base because its time-increment field is limited
// to 16 bits, so timestamps are rescaled at the encoder boundary.
constexpr AVRational kRenderTimeBase{1, 90000};

QString ffmpegError(int code)
{
    char message[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, message, sizeof(message));
    return QString::fromUtf8(message);
}

struct InputFile {
    AVFormatContext *format = nullptr;
    ~InputFile() { avformat_close_input(&format); }
};

struct Decoder {
    AVCodecContext *context = nullptr;
    ~Decoder() { avcodec_free_context(&context); }
};

struct Frame {
    AVFrame *value = av_frame_alloc();
    ~Frame() { av_frame_free(&value); }
};

struct Packet {
    AVPacket *value = av_packet_alloc();
    ~Packet() { av_packet_free(&value); }
};

double srgbToLinear(double value) { return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4); }
double linearToSrgb(double value) { value = std::max(0.0, value); return value <= 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055; }
double labForward(double value) { return value > 0.0088564517 ? std::cbrt(value) : 7.787037 * value + 0.137931; }
double labInverse(double value) { return value > 0.20689655 ? value * value * value : (value - 0.137931) / 7.787037; }

std::array<double, 3> rgbToLab(const std::array<double, 3> &rgb)
{
    const double r = srgbToLinear(rgb[0]), g = srgbToLinear(rgb[1]), b = srgbToLinear(rgb[2]);
    const double x = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    const double y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    const double z = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    const double fx = labForward(x / 0.95047), fy = labForward(y), fz = labForward(z / 1.08883);
    return {(116.0 * fy - 16.0) / 100.0, 500.0 * (fx - fy) / 128.0, 200.0 * (fy - fz) / 128.0};
}

std::array<double, 3> labToRgb(double lightness, double a, double b)
{
    const double fy = (lightness * 100.0 + 16.0) / 116.0;
    const double x = 0.95047 * labInverse(fy + a * 128.0 / 500.0);
    const double y = labInverse(fy);
    const double z = 1.08883 * labInverse(fy - b * 128.0 / 200.0);
    const double r = 3.2404542 * x - 1.5371385 * y - 0.4985314 * z;
    const double g = -0.9692660 * x + 1.8760108 * y + 0.0415560 * z;
    const double blue = 0.0556434 * x - 0.2040259 * y + 1.0572252 * z;
    return {std::clamp(linearToSrgb(r), 0.0, 1.0), std::clamp(linearToSrgb(g), 0.0, 1.0), std::clamp(linearToSrgb(blue), 0.0, 1.0)};
}

double evaluateCurve(const std::vector<CurvePoint> &points, double x, bool smooth)
{
    if (points.size() < 2) return x;
    const auto upper = std::upper_bound(points.begin(), points.end(), x,
        [](double value, const CurvePoint &point) { return value < point.x; });
    if (upper == points.begin()) return points.front().y;
    if (upper == points.end()) return points.back().y;
    const size_t i = size_t(upper - points.begin() - 1);
    const CurvePoint &a = points[i], &b = points[i + 1];
    const double t = std::clamp((x - a.x) / std::max(1e-9, b.x - a.x), 0.0, 1.0);
    if (!smooth) return std::clamp(a.y + (b.y - a.y) * t, 0.0, 1.0);
    const double y0 = points[i == 0 ? i : i - 1].y;
    const double y3 = points[std::min(i + 2, points.size() - 1)].y;
    const double t2 = t * t, t3 = t2 * t;
    const double value = 0.5 * ((2.0 * a.y) + (-y0 + b.y) * t + (2.0 * y0 - 5.0 * a.y + 4.0 * b.y - y3) * t2
        + (-y0 + 3.0 * a.y - 3.0 * b.y + y3) * t3);
    return std::clamp(value, 0.0, 1.0);
}

bool openInput(const QString &path, InputFile &input, QString *error)
{
    const QByteArray nativePath = QFile::encodeName(path);
    int result = avformat_open_input(&input.format, nativePath.constData(), nullptr, nullptr);
    if (result < 0) {
        if (error) *error = QStringLiteral("FFmpeg could not open media: %1").arg(ffmpegError(result));
        return false;
    }
    result = avformat_find_stream_info(input.format, nullptr);
    if (result < 0) {
        if (error) *error = QStringLiteral("FFmpeg could not read stream information: %1").arg(ffmpegError(result));
        return false;
    }
    return true;
}

bool openDecoder(AVFormatContext *format, AVMediaType type, int &streamIndex, Decoder &decoder, QString *error,
    bool multithreaded = false)
{
    streamIndex = av_find_best_stream(format, type, -1, -1, nullptr, 0);
    if (streamIndex < 0) {
        if (error) *error = type == AVMEDIA_TYPE_VIDEO ? QStringLiteral("This file has no video stream.") : QStringLiteral("This file has no audio stream.");
        return false;
    }
    AVStream *stream = format->streams[streamIndex];
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        if (error) *error = QStringLiteral("No FFmpeg decoder is available for this stream.");
        return false;
    }
    decoder.context = avcodec_alloc_context3(codec);
    if (!decoder.context) {
        if (error) *error = QStringLiteral("Could not allocate the FFmpeg decoder.");
        return false;
    }
    int result = avcodec_parameters_to_context(decoder.context, stream->codecpar);
    if (multithreaded) {
        // Export decodes whole clips, so let FFmpeg use every core. (Single-frame previews stay single-threaded.)
        decoder.context->thread_count = 0;
        decoder.context->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    }
    if (result >= 0) result = avcodec_open2(decoder.context, codec, nullptr);
    if (result < 0) {
        if (error) *error = QStringLiteral("Could not start the FFmpeg decoder: %1").arg(ffmpegError(result));
        return false;
    }
    return true;
}

} // namespace

MediaInfo MediaEngine::inspect(const QString &path)
{
    MediaInfo info;
    info.path = path;
    InputFile input;
    if (!openInput(path, input, nullptr)) return info;
    if (input.format->duration != AV_NOPTS_VALUE) info.durationUs = input.format->duration;
    if (input.format->iformat && input.format->iformat->name) info.format = QString::fromLatin1(input.format->iformat->name);
    for (unsigned int i = 0; i < input.format->nb_streams; ++i) {
        const AVCodecParameters *parameters = input.format->streams[i]->codecpar;
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO && !info.hasVideo) {
            info.hasVideo = true;
            info.width = parameters->width;
            info.height = parameters->height;
            const AVStream *stream = input.format->streams[i];
            if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0)
                info.videoDurationUs = av_rescale_q(stream->duration, stream->time_base, AV_TIME_BASE_Q);
        } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO && !info.hasAudio) {
            info.hasAudio = true;
            info.audioChannels = parameters->ch_layout.nb_channels;
            info.audioSampleRate = parameters->sample_rate;
        }
    }
    if (info.hasVideo && info.videoDurationUs <= 0) info.videoDurationUs = info.durationUs;
    return info;
}

QImage MediaEngine::decodeFirstVideoFrame(const QString &path)
{
    return decodeVideoFrame(path, 0);
}

QImage MediaEngine::decodeVideoFrame(const QString &path, qint64 timestampUs)
{
    InputFile input;
    if (!openInput(path, input, nullptr)) return {};
    int videoIndex = -1;
    Decoder decoder;
    if (!openDecoder(input.format, AVMEDIA_TYPE_VIDEO, videoIndex, decoder, nullptr)) return {};
    AVStream *videoStream = input.format->streams[videoIndex];
    const int64_t targetTimestamp = av_rescale_q(std::max<qint64>(0, timestampUs), AV_TIME_BASE_Q, videoStream->time_base);
    if (timestampUs > 0) {
        if (av_seek_frame(input.format, videoIndex, targetTimestamp, AVSEEK_FLAG_BACKWARD) < 0) return {};
        avcodec_flush_buffers(decoder.context);
    }
    Frame frame;
    Packet packet;
    if (!frame.value || !packet.value) return {};
    int result = AVERROR_EOF;
    bool found = false;
    while ((result = av_read_frame(input.format, packet.value)) >= 0 && !found) {
        if (packet.value->stream_index == videoIndex) {
            result = avcodec_send_packet(decoder.context, packet.value);
            av_packet_unref(packet.value);
            if (result < 0 && result != AVERROR(EAGAIN)) return {};
            while ((result = avcodec_receive_frame(decoder.context, frame.value)) == 0) {
                const int64_t frameTimestamp = frame.value->best_effort_timestamp;
                if (timestampUs <= 0 || frameTimestamp == AV_NOPTS_VALUE || frameTimestamp >= targetTimestamp) {
                    found = true;
                    break;
                }
                av_frame_unref(frame.value);
            }
            if (!found && result != AVERROR(EAGAIN) && result != AVERROR_EOF) return {};
        } else {
            av_packet_unref(packet.value);
        }
    }
    if (!found && result < 0) {
        avcodec_send_packet(decoder.context, nullptr);
        while ((result = avcodec_receive_frame(decoder.context, frame.value)) == 0) {
            const int64_t frameTimestamp = frame.value->best_effort_timestamp;
            if (timestampUs <= 0 || frameTimestamp == AV_NOPTS_VALUE || frameTimestamp >= targetTimestamp) {
                found = true;
                break;
            }
            av_frame_unref(frame.value);
        }
    }
    if (!found) return {};
    QImage image(frame.value->width, frame.value->height, QImage::Format_RGBA8888);
    SwsContext *scaler = sws_getContext(frame.value->width, frame.value->height,
        static_cast<AVPixelFormat>(frame.value->format), frame.value->width, frame.value->height,
        AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!scaler) return {};
    uint8_t *destination[4] = {image.bits(), nullptr, nullptr, nullptr};
    int destinationStride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
    sws_scale(scaler, frame.value->data, frame.value->linesize, 0, frame.value->height, destination, destinationStride);
    sws_freeContext(scaler);
    return image;
}

QImage MediaEngine::applyVideoEffects(const QImage &source, const std::vector<VideoEffect> &effects, double timeSeconds)
{
    if (source.isNull()) return {};
    QImage image = source.convertToFormat(QImage::Format_ARGB32);
    const int width = image.width();
    const int height = image.height();
    for (const VideoEffect &effect : effects) {
        if (effect.type == QStringLiteral("HSL Adjust")) {
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    QColor color = QColor::fromRgba(line[x]);
                    float hue = 0, saturation = 0, lightness = 0, alpha = 0;
                    color.getHslF(&hue, &saturation, &lightness, &alpha);
                    if (hue >= 0) hue = std::fmod(hue + effect.hue, 1.0);
                    line[x] = QColor::fromHslF(hue, std::clamp(saturation * effect.saturation, 0.0, 1.0),
                        std::clamp(lightness * effect.luminance, 0.0, 1.0), alpha).rgba();
                }
            }
        } else if (effect.type == QStringLiteral("LAB Adjust")) {
            const double lightness = std::clamp(effect.labLightness, 0.0, 2.0);
            const double adjustmentA = std::clamp(effect.labA, -1.0, 1.0);
            const double adjustmentB = std::clamp(effect.labB, -1.0, 1.0);
            const double desaturate = std::clamp(effect.labDesaturate, 0.0, 1.0);
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb pixel = line[x];
                    auto lab = rgbToLab({qRed(pixel) / 255.0, qGreen(pixel) / 255.0, qBlue(pixel) / 255.0});
                    lab[0] = std::clamp(lab[0] * lightness, 0.0, 1.0);
                    if (effect.invertLuminance) lab[0] = 1.0 - lab[0];
                    lab[1] = (lab[1] + adjustmentA) * (1.0 - desaturate);
                    lab[2] = (lab[2] + adjustmentB) * (1.0 - desaturate);
                    const auto rgb = labToRgb(lab[0], lab[1], lab[2]);
                    line[x] = qRgba(qRound(rgb[0] * 255.0), qRound(rgb[1] * 255.0), qRound(rgb[2] * 255.0), qAlpha(pixel));
                }
            }
        } else if (effect.type == QStringLiteral("Color Curves")) {
            std::array<std::array<int, 256>, 4> lookup{};
            for (int channel = 0; channel < 4; ++channel) {
                for (int i = 0; i < 256; ++i) {
                    lookup[size_t(channel)][size_t(i)] = qRound(evaluateCurve(effect.curves[size_t(channel)], i / 255.0, effect.smoothCurves) * 255.0);
                }
            }
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb pixel = line[x];
                    const int red = lookup[1][size_t(lookup[0][size_t(qRed(pixel))])];
                    const int green = lookup[2][size_t(lookup[0][size_t(qGreen(pixel))])];
                    const int blue = lookup[3][size_t(lookup[0][size_t(qBlue(pixel))])];
                    line[x] = qRgba(red, green, blue, qAlpha(pixel));
                }
            }
        } else if (effect.type == QStringLiteral("Color Corrector (Secondary)")) {
            const double angle = std::clamp(effect.hue, 0.0, 360.0) * 3.14159265358979323846 / 180.0;
            const double cosine = std::cos(angle);
            const double sine = std::sin(angle);
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb pixel = line[x];
                    const double red = qRed(pixel) / 255.0;
                    const double green = qGreen(pixel) / 255.0;
                    const double blue = qBlue(pixel) / 255.0;
                    const double luma = 0.299 * red + 0.587 * green + 0.114 * blue;
                    const double chromaU = 0.5 - 0.14713 * red - 0.28886 * green + 0.436 * blue;
                    const double chromaV = 0.5 + 0.615 * red - 0.51499 * green - 0.10001 * blue;
                    const double u = chromaU - 0.5;
                    const double v = chromaV - 0.5;
                    const double rotatedU = u * cosine - v * sine;
                    const double rotatedV = u * sine + v * cosine;
                    const double outRed = luma + 1.13983 * rotatedV;
                    const double outGreen = luma - 0.39465 * rotatedU - 0.58060 * rotatedV;
                    const double outBlue = luma + 2.03211 * rotatedU;
                    line[x] = qRgba(qRound(std::clamp(outRed, 0.0, 1.0) * 255.0),
                        qRound(std::clamp(outGreen, 0.0, 1.0) * 255.0),
                        qRound(std::clamp(outBlue, 0.0, 1.0) * 255.0), qAlpha(pixel));
                }
            }
        } else if (effect.type == QStringLiteral("Invert")) {
            const double mix = std::clamp(effect.blend, 0.0, 1.0);
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb pixel = line[x];
                    const int r = qRed(pixel), g = qGreen(pixel), b = qBlue(pixel);
                    line[x] = qRgba(qRound(r * (1 - mix) + (255 - r) * mix),
                        qRound(g * (1 - mix) + (255 - g) * mix),
                        qRound(b * (1 - mix) + (255 - b) * mix), qAlpha(pixel));
                }
            }
        } else if (effect.type == QStringLiteral("Swirl")) {
            const QImage copy = image.copy();
            const double centerX = std::clamp(effect.centerX, 0.0, 1.0) * (width - 1);
            const double centerY = std::clamp(effect.centerY, 0.0, 1.0) * (height - 1);
            const double radiusX = std::max(1.0, (width - 1) * 0.5 * std::clamp(effect.scaleX, 0.05, 1.0));
            const double scaleY = effect.proportional ? effect.scaleX : effect.scaleY;
            const double radiusY = std::max(1.0, (height - 1) * 0.5 * std::clamp(scaleY, 0.05, 1.0));
            for (int y = 0; y < height; ++y) {
                auto *destination = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const double nx = (x - centerX) / radiusX;
                    const double ny = (y - centerY) / radiusY;
                    const double radius = std::sqrt(nx * nx + ny * ny);
                    if (radius >= 1.0) continue;
                    const double angle = effect.amount * 3.141592653589793 * (1.0 - radius) * (1.0 - radius);
                    const double sourceX = centerX + (nx * std::cos(angle) - ny * std::sin(angle)) * radiusX;
                    const double sourceY = centerY + (nx * std::sin(angle) + ny * std::cos(angle)) * radiusY;
                    const int sx = std::clamp(qRound(sourceX), 0, width - 1);
                    const int sy = std::clamp(qRound(sourceY), 0, height - 1);
                    destination[x] = reinterpret_cast<const QRgb *>(copy.constScanLine(sy))[sx];
                }
            }
        } else if (effect.type == QStringLiteral("Wave")) {
            const QImage copy = image.copy();
            const double twoPi = 6.283185307179586;
            const double verticalWaves = std::clamp(effect.verticalWaves, 0.0, 32.0);
            const double horizontalWaves = std::clamp(effect.horizontalWaves, 0.0, 32.0);
            const double verticalAmplitude = std::clamp(effect.verticalAmplitude, 0.0, 0.5) * height;
            const double horizontalAmplitude = std::clamp(effect.horizontalAmplitude, 0.0, 0.5) * width;
            for (int y = 0; y < height; ++y) {
                auto *destination = reinterpret_cast<QRgb *>(image.scanLine(y));
                const double horizontalShift = horizontalAmplitude * std::sin((height > 1 ? double(y) / (height - 1) : 0.0) * horizontalWaves * twoPi + effect.horizontalPhase);
                for (int x = 0; x < width; ++x) {
                    const double verticalShift = verticalAmplitude * std::sin((width > 1 ? double(x) / (width - 1) : 0.0) * verticalWaves * twoPi + effect.verticalPhase);
                    const int sx = std::clamp(qRound(x + horizontalShift), 0, width - 1);
                    const int sy = std::clamp(qRound(y + verticalShift), 0, height - 1);
                    destination[x] = reinterpret_cast<const QRgb *>(copy.constScanLine(sy))[sx];
                }
            }
        } else if (effect.type == QStringLiteral("Mirror")) {
            const QImage copy = image.copy();
            const double centerX = std::clamp(effect.centerX, 0.0, 1.0) * (width - 1);
            const double centerY = std::clamp(effect.centerY, 0.0, 1.0) * (height - 1);
            const double angle = effect.angle * 3.141592653589793 / 180.0;
            const double normalX = std::cos(angle);
            const double normalY = std::sin(angle);
            const QRgb background = effect.background.rgba();
            for (int y = 0; y < height; ++y) {
                auto *destination = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const double dx = x - centerX;
                    const double dy = y - centerY;
                    const double distance = dx * normalX + dy * normalY;
                    const double sourceX = distance < 0.0 ? x - 2.0 * distance * normalX : x;
                    const double sourceY = distance < 0.0 ? y - 2.0 * distance * normalY : y;
                    const int sx = qRound(sourceX);
                    const int sy = qRound(sourceY);
                    destination[x] = sx >= 0 && sx < width && sy >= 0 && sy < height
                        ? reinterpret_cast<const QRgb *>(copy.constScanLine(sy))[sx] : background;
                }
            }
        } else if (effect.type == QStringLiteral("Pinch/Punch")) {
            const QImage copy = image.copy();
            const double centerX = std::clamp(effect.centerX, 0.0, 1.0) * width;
            const double centerY = std::clamp(effect.centerY, 0.0, 1.0) * height;
            const double radiusX = std::max(1.0, width * std::clamp(effect.scaleX, 0.0, 1.0));
            const double scaleY = effect.proportional ? effect.scaleX : effect.scaleY;
            const double radiusY = std::max(1.0, height * std::clamp(scaleY, 0.0, 1.0));
            const double amount = std::clamp(effect.amount, -1.0, 1.0);
            const double halfMinimumDimension = std::max(1.0, std::min(width, height) * 0.5);
            for (int y = 0; y < height; ++y) {
                auto *destination = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const double dx = x - centerX;
                    const double dy = y - centerY;
                    const double normalizedRadius = std::min(std::hypot(dx / radiusX, dy / radiusY), 1.0);
                    const double falloff = std::pow(1.0 - normalizedRadius * normalizedRadius, 2.0);
                    const double radialScale = 1.0 - (amount * 0.25 * 3.14159265358979323846) * falloff;
                    const int sx = std::clamp(qRound(centerX + (dx / halfMinimumDimension) * radialScale * halfMinimumDimension), 0, width - 1);
                    const int sy = std::clamp(qRound(centerY + (dy / halfMinimumDimension) * radialScale * halfMinimumDimension), 0, height - 1);
                    destination[x] = reinterpret_cast<const QRgb *>(copy.constScanLine(sy))[sx];
                }
            }
        } else if (effect.type == QStringLiteral("Threshold")) {
            const double threshold = std::clamp(effect.amount, 0.0, 1.0) * 255.0;
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb pixel = line[x];
                    const int r = qRed(pixel) >= threshold ? qRed(pixel) : 0;
                    const int g = qGreen(pixel) >= threshold ? qGreen(pixel) : 0;
                    const int b = qBlue(pixel) >= threshold ? qBlue(pixel) : 0;
                    line[x] = qRgba(r, g, b, qAlpha(pixel));
                }
            }
        } else if (effect.type == QStringLiteral("Gradient Map")) {
            std::vector<GradientStop> stops = effect.gradient;
            if (stops.empty()) stops = {{0.0, QColor(0, 0, 0, 0)}, {1.0, QColor(0, 0, 0, 0)}};
            std::stable_sort(stops.begin(), stops.end(), [](const GradientStop &a, const GradientStop &b) { return a.position < b.position; });
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb original = line[x];
                    const double value = (0.2126 * qRed(original) + 0.7152 * qGreen(original) + 0.0722 * qBlue(original)) / 255.0;
                    auto upper = std::lower_bound(stops.begin(), stops.end(), value,
                        [](const GradientStop &stop, double position) { return stop.position < position; });
                    QColor mapped;
                    if (upper == stops.begin()) mapped = upper->color;
                    else if (upper == stops.end()) mapped = stops.back().color;
                    else {
                        const GradientStop &b = *upper;
                        const GradientStop &a = *(upper - 1);
                        const double range = std::max(1e-9, b.position - a.position);
                        const double t = std::clamp((value - a.position) / range, 0.0, 1.0);
                        mapped.setRgbF(a.color.redF() * (1 - t) + b.color.redF() * t,
                            a.color.greenF() * (1 - t) + b.color.greenF() * t,
                            a.color.blueF() * (1 - t) + b.color.blueF() * t,
                            a.color.alphaF() * (1 - t) + b.color.alphaF() * t);
                    }
                    const double opacity = mapped.alphaF();
                    line[x] = qRgba(qRound(qRed(original) * (1.0 - opacity) + mapped.red() * opacity),
                        qRound(qGreen(original) * (1.0 - opacity) + mapped.green() * opacity),
                        qRound(qBlue(original) * (1.0 - opacity) + mapped.blue() * opacity), qAlpha(original));
                }
            }
        } else if (effect.type == QStringLiteral("Dunaj Flip")) {
            Qt::Orientations orientation;
            if (effect.flipHorizontal) orientation |= Qt::Horizontal;
            if (effect.flipVertical) orientation |= Qt::Vertical;
            image = image.flipped(orientation);
        } else if (effect.type == QStringLiteral("Pan/Crop")) {
            QImage rotated(image.size(), QImage::Format_ARGB32);
            rotated.fill(Qt::black);
            {
                QPainter painter(&rotated);
                painter.setRenderHint(QPainter::SmoothPixmapTransform);
                painter.translate(width / 2.0, height / 2.0);
                painter.rotate(effect.panCropAngle);
                painter.drawImage(QPointF(-width / 2.0, -height / 2.0), image);
            }
            const int left = qRound(std::clamp(effect.cropLeft, 0.0, 0.45) * width);
            const int right = qRound(std::clamp(effect.cropRight, 0.0, 0.45) * width);
            const int top = qRound(std::clamp(effect.cropTop, 0.0, 0.45) * height);
            const int bottom = qRound(std::clamp(effect.cropBottom, 0.0, 0.45) * height);
            const QRect crop(left, top, std::max(1, width - left - right), std::max(1, height - top - bottom));
            image = rotated.copy(crop).scaled(width, height, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        } else if (effect.type == QStringLiteral("Tiles")) {
            const QImage copy = image.copy();
            const int tileWidth = std::max(1, width / std::clamp(effect.tilesX, 1, 10));
            const int tileHeight = std::max(1, height / std::clamp(effect.tilesY, 1, 10));
            for (int y = 0; y < height; ++y) {
                auto *dst = reinterpret_cast<QRgb *>(image.scanLine(y));
                const auto *src = reinterpret_cast<const QRgb *>(copy.constScanLine(y % tileHeight));
                for (int x = 0; x < width; ++x) dst[x] = src[x % tileWidth];
            }
        } else if (effect.type == QStringLiteral("Shake")) {
            const QImage copy = image.copy();
            const double offsetX = (std::sin(timeSeconds * 17.13) + 0.45 * std::sin(timeSeconds * 31.7)) * width * std::clamp(effect.shakeX, 0.0, 100.0) * 0.005;
            const double offsetY = (std::cos(timeSeconds * 13.37) + 0.4 * std::sin(timeSeconds * 27.1)) * height * std::clamp(effect.shakeY, 0.0, 100.0) * 0.005;
            const double angle = effect.shakeRotate ? 0.035 * std::sin(timeSeconds * 11.3) : 0.0;
            const double zoom = std::clamp(effect.shakeZoom, 1.0, 3.0);
            for (int y = 0; y < height; ++y) {
                auto *dst = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const double dx = (x - width * 0.5 - offsetX) / zoom;
                    const double dy = (y - height * 0.5 - offsetY) / zoom;
                    const int sx = std::clamp(qRound(width * 0.5 + dx * std::cos(angle) + dy * std::sin(angle)), 0, width - 1);
                    const int sy = std::clamp(qRound(height * 0.5 - dx * std::sin(angle) + dy * std::cos(angle)), 0, height - 1);
                    dst[x] = reinterpret_cast<const QRgb *>(copy.constScanLine(sy))[sx];
                }
            }
        } else if (effect.type == QStringLiteral("Scroll")) {
            const QImage copy = image.copy();
            const int offsetX = qRound((std::clamp(effect.scrollSpeedX, 0.0, 1.0) * timeSeconds + std::clamp(effect.scrollOffsetX, 0.0, 1.0)) * width);
            const int offsetY = qRound((std::clamp(effect.scrollSpeedY, 0.0, 1.0) * timeSeconds + std::clamp(effect.scrollOffsetY, 0.0, 1.0)) * height);
            for (int y = 0; y < height; ++y) {
                auto *dst = reinterpret_cast<QRgb *>(image.scanLine(y));
                const int sy = ((y + offsetY) % height + height) % height;
                const auto *src = reinterpret_cast<const QRgb *>(copy.constScanLine(sy));
                for (int x = 0; x < width; ++x) dst[x] = src[((x + offsetX) % width + width) % width];
            }
        } else if (effect.type == QStringLiteral("Channel Blend") || effect.type == QStringLiteral("Channel blend")) {
            for (int y = 0; y < height; ++y) {
                auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
                for (int x = 0; x < width; ++x) {
                    const QRgb p = line[x];
                    const double in[4] = {qRed(p) / 255.0, qGreen(p) / 255.0, qBlue(p) / 255.0, qAlpha(p) / 255.0};
                    int out[4] = {};
                    for (int row = 0; row < 4; ++row) {
                        const auto &weights = effect.channelRows[size_t(row)];
                        double sum = weights[0] + weights[1] + weights[2] + weights[3];
                        double value = 0.0;
                        for (int col = 0; col < 4; ++col) {
                            const double weight = effect.channelNormalize && std::abs(sum) > 1e-12 ? weights[size_t(col)] / sum : weights[size_t(col)];
                            value += in[col] * weight;
                        }
                        value += weights[4];
                        out[row] = qRound(std::clamp(value, 0.0, 1.0) * 255.0);
                    }
                    line[x] = qRgba(out[0], out[1], out[2], out[3]);
                }
            }
        }
    }
    return image;
}

AudioBuffer MediaEngine::applyAudioEffects(AudioBuffer source, const std::vector<AudioEffect> &effects)
{
    if (source.channels <= 0) return source;
    const qint64 frames = source.frameCount();
    for (const AudioEffect &effect : effects) {
        if (effect.type == QStringLiteral("Bitcrusher")) {
            const int bits = std::clamp(effect.bits, 1, 16);
            const int downsample = std::clamp(effect.downsample, 1, 64);
            const double levels = std::pow(2.0, bits - 1) - 1.0;
            std::vector<float> held(size_t(source.channels), 0.0f);
            for (qint64 frame = 0; frame < frames; ++frame) {
                if (frame % downsample == 0) {
                    for (int channel = 0; channel < source.channels; ++channel) {
                        const size_t index = size_t(frame) * source.channels + channel;
                        const double sample = std::clamp<double>(source.interleaved[index], -1.0, 1.0);
                        held[size_t(channel)] = float(std::round(sample * levels) / levels);
                    }
                }
                for (int channel = 0; channel < source.channels; ++channel)
                    source.interleaved[size_t(frame) * source.channels + channel] = held[size_t(channel)];
            }
        } else if (effect.type == QStringLiteral("Vibrato") && frames > 0) {
            const std::vector<float> original = source.interleaved;
            const auto &points = effect.vibratoPoints;
            const double gain = std::pow(10.0, std::clamp(effect.vibratoGainDb, -60.0, 24.0) / 20.0);
            const double semitones = std::clamp(effect.vibratoSemitones, 0.0, 24.0);
            const double frequency = std::clamp(effect.vibratoFrequency, 0.001, 1000.0);
            auto graphValue = [&points, &effect](double phase) {
                if (points.empty()) return 0.0;
                if (points.size() == 1) return points.front().y;
                phase -= std::floor(phase);
                size_t i = 0;
                while (i + 1 < points.size() && phase > points[i + 1].x) ++i;
                if (i + 1 >= points.size()) return points.back().y;
                const CurvePoint &a = points[i], &b = points[i + 1];
                double t = (phase - a.x) / std::max(1e-9, b.x - a.x);
                if (effect.vibratoBlend) t = t * t * (3.0 - 2.0 * t);
                return std::clamp(a.y + (b.y - a.y) * t, -1.0, 1.0);
            };
            double sourcePosition = 0.0;
            constexpr int halfTaps = 16;
            const double pi = 3.14159265358979323846;
            for (qint64 frame = 0; frame < frames; ++frame) {
                const double phase = double(frame) / source.sampleRate * frequency;
                const double depth = graphValue(phase);
                const double ratio = std::exp2(semitones * depth / 12.0);
                const double cutoff = ratio > 1.0 ? 1.0 / ratio : 1.0;
                const qint64 center = qint64(std::floor(sourcePosition));
                const double fraction = sourcePosition - std::floor(sourcePosition);
                for (int channel = 0; channel < source.channels; ++channel) {
                    double sum = 0.0, weightSum = 0.0;
                    for (int tap = -halfTaps + 1; tap <= halfTaps; ++tap) {
                        const double distance = tap - fraction;
                        const double window = 0.42 + 0.5 * std::cos(pi * distance / halfTaps) + 0.08 * std::cos(2.0 * pi * distance / halfTaps);
                        const double scaled = cutoff * distance;
                        const double sinc = std::abs(scaled) < 1e-12 ? 1.0 : std::sin(pi * scaled) / (pi * scaled);
                        const double weight = cutoff * sinc * window;
                        qint64 sampleFrame = (center + tap) % frames;
                        if (sampleFrame < 0) sampleFrame += frames;
                        sum += original[size_t(sampleFrame) * source.channels + channel] * weight;
                        weightSum += weight;
                    }
                    const double sample = weightSum != 0.0 ? sum / weightSum : original[size_t(center % frames) * source.channels + channel];
                    source.interleaved[size_t(frame) * source.channels + channel] = float(std::clamp(sample * gain, -1.0, 1.0));
                }
                sourcePosition = std::fmod(sourcePosition + ratio, double(frames));
            }
        }
    }
    return source;
}

bool MediaEngine::renderVideo(const QString &outputPath, std::vector<VideoSegment> segments,
    const std::vector<VideoEffect> &effects, const std::vector<double> &pitchSemitones, double speed,
    const std::vector<AudioEffect> &audioEffects, QString *error, std::function<void(int)> progress,
    double exactDurationSeconds)
{
    if (segments.empty()) {
        if (error) *error = QStringLiteral("Add media to the timeline before exporting.");
        return false;
    }
    std::stable_sort(segments.begin(), segments.end(), [](const VideoSegment &a, const VideoSegment &b) { return a.startSeconds < b.startSeconds; });
    double playbackRate = std::clamp(speed, 0.25, 4.0);
    for (const VideoEffect &effect : effects) if (effect.type == QStringLiteral("Slow Down")) playbackRate *= effect.amount;
    playbackRate = std::clamp(playbackRate, 0.25, 4.0);
    const double videoRate = playbackRate;
    int lastProgress = -1;
    auto reportProgress = [&](int value) {
        value = std::clamp(value, 0, 100);
        if (progress && value > lastProgress) {
            lastProgress = value;
            progress(value);
        }
    };
    reportProgress(0);

    const auto firstVideo = std::find_if(segments.cbegin(), segments.cend(), [](const VideoSegment &segment) { return inspect(segment.path).hasVideo; });
    if (firstVideo == segments.cend()) {
        if (error) *error = QStringLiteral("Add at least one video clip to the timeline before exporting.");
        return false;
    }
    AudioBuffer mixedAudio;
    mixedAudio.sampleRate = 48000;
    mixedAudio.channels = 2;
    qint64 audioEnd = 0;
    struct AudioPiece { AudioBuffer audio; qint64 start = 0; };
    std::vector<AudioPiece> audioPieces;
    int audioTaskCount = 0;
    const std::vector<double> shifts = pitchSemitones.empty() ? std::vector<double>{0.0} : pitchSemitones;
    for (const VideoSegment &segment : segments) if (inspect(segment.path).hasAudio) audioTaskCount += int(shifts.size());
    audioTaskCount = std::max(1, audioTaskCount);
    int audioTaskIndex = 0;
    for (const VideoSegment &segment : segments) {
        const MediaInfo info = inspect(segment.path);
        if (!info.hasAudio) continue;
        QString decodeError;
        AudioBuffer decoded;
        decoded.sampleRate = mixedAudio.sampleRate;
        decoded.channels = 2;
        for (double shift : shifts) {
            const int taskIndex = audioTaskIndex++;
            const auto audioProgress = [&, taskIndex](int value) {
                const int scaled = 1 + int((taskIndex * 14 + qBound(0, value, 100) * 14 / 100) / audioTaskCount);
                reportProgress(scaled);
            };
            AudioBuffer layer = decodeAudioAndStretch(segment.path, shift, playbackRate, &decodeError, audioProgress);
            if (!decodeError.isEmpty()) {
                if (error) *error = QStringLiteral("Audio in %1 could not be processed: %2").arg(QFileInfo(segment.path).fileName(), decodeError);
                return false;
            }
            decoded.startSample = layer.startSample;
            if (decoded.frameCount() < layer.frameCount()) decoded.interleaved.resize(size_t(layer.frameCount()) * 2, 0.0f);
            for (size_t i = 0; i < layer.interleaved.size(); ++i) decoded.interleaved[i] += layer.interleaved[i];
        }
        decoded = applyAudioEffects(std::move(decoded), audioEffects);
        const qint64 start = qRound64(segment.startSeconds * mixedAudio.sampleRate) + decoded.startSample;
        audioEnd = std::max(audioEnd, start + decoded.frameCount());
        audioPieces.push_back({std::move(decoded), start});
    }
    reportProgress(15);
    if (!audioPieces.empty()) {
        mixedAudio.interleaved.assign(static_cast<size_t>(audioEnd) * 2, 0.0f);
        for (const AudioPiece &piece : audioPieces) {
            for (qint64 i = 0; i < piece.audio.frameCount(); ++i) {
                const qint64 destinationFrame = piece.start + i;
                if (destinationFrame < 0) continue;
                const size_t destination = static_cast<size_t>(destinationFrame) * 2;
                const size_t source = static_cast<size_t>(i) * 2;
                mixedAudio.interleaved[destination] += piece.audio.interleaved[source];
                mixedAudio.interleaved[destination + 1] += piece.audio.interleaved[source + 1];
            }
        }
    }

    double timelineDurationSeconds = std::max(0.0, exactDurationSeconds);
    if (exactDurationSeconds <= 0.0) {
        for (const VideoSegment &segment : segments) {
            const MediaInfo info = inspect(segment.path);
            if (!info.hasVideo) continue;
            const qint64 sourceDurationUs = info.videoDurationUs > 0 ? info.videoDurationUs : info.durationUs;
            timelineDurationSeconds = std::max(timelineDurationSeconds,
                std::max(0.0, segment.startSeconds) + sourceDurationUs / double(AV_TIME_BASE) / videoRate);
        }
        timelineDurationSeconds = std::max(timelineDurationSeconds, audioEnd / double(mixedAudio.sampleRate));
    }
    const qint64 targetVideoFrames = std::max<qint64>(1, static_cast<qint64>(std::ceil(timelineDurationSeconds * 30.0)));
    const qint64 targetAudioSamples = std::max<qint64>(0, qRound64(timelineDurationSeconds * mixedAudio.sampleRate));
    const qint64 targetVideoTicks = qRound64(timelineDurationSeconds * 90000.0);
    if (!mixedAudio.interleaved.empty()) mixedAudio.interleaved.resize(static_cast<size_t>(targetAudioSamples) * 2, 0.0f);

    QByteArray nativeOutput = QFile::encodeName(outputPath);
    AVFormatContext *output = nullptr;
    int code = avformat_alloc_output_context2(&output, nullptr, nullptr, nativeOutput.constData());
    if (code < 0 || !output) {
        if (error) *error = QStringLiteral("FFmpeg could not identify the output format from the filename: %1").arg(ffmpegError(code));
        return false;
    }
    const AVCodecID requestedCodec = output->oformat->video_codec == AV_CODEC_ID_NONE ? AV_CODEC_ID_MPEG4 : output->oformat->video_codec;
    const AVCodec *codec = avcodec_find_encoder(requestedCodec);
    if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!codec) {
        if (error) *error = QStringLiteral("No compatible video encoder is available in this FFmpeg build.");
        avformat_free_context(output);
        return false;
    }

    InputFile firstInput;
    if (!openInput(firstVideo->path, firstInput, error)) { avformat_free_context(output); return false; }
    int firstVideoIndex = -1;
    Decoder firstDecoder;
    if (!openDecoder(firstInput.format, AVMEDIA_TYPE_VIDEO, firstVideoIndex, firstDecoder, error)) { avformat_free_context(output); return false; }
    AVCodecContext *encoder = avcodec_alloc_context3(codec);
    AVStream *videoStream = avformat_new_stream(output, nullptr);
    if (!encoder || !videoStream) {
        if (error) *error = QStringLiteral("Could not allocate the output video stream.");
        avcodec_free_context(&encoder);
        avformat_free_context(output);
        return false;
    }
    encoder->width = std::max(2, firstDecoder.context->width & ~1);
    encoder->height = std::max(2, firstDecoder.context->height & ~1);
    encoder->time_base = AVRational{1, 30};
    encoder->framerate = AVRational{30, 1};
    encoder->pix_fmt = AV_PIX_FMT_YUV420P;
    encoder->bit_rate = 6000000;
    encoder->gop_size = 60;
    encoder->max_b_frames = 0;
    if (output->oformat->flags & AVFMT_GLOBALHEADER) encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (codec->id == AV_CODEC_ID_H264 && encoder->priv_data) av_opt_set(encoder->priv_data, "preset", "medium", 0);
    code = avcodec_open2(encoder, codec, nullptr);
    if (code >= 0) code = avcodec_parameters_from_context(videoStream->codecpar, encoder);
    videoStream->time_base = encoder->time_base;
    AVCodecContext *audioEncoder = nullptr;
    AVStream *audioStream = nullptr;
    if (code >= 0 && !mixedAudio.interleaved.empty()) {
        AVCodecID audioCodecId = output->oformat->audio_codec == AV_CODEC_ID_NONE ? AV_CODEC_ID_AAC : output->oformat->audio_codec;
        const AVCodec *audioCodec = avcodec_find_encoder(audioCodecId);
        if (!audioCodec && audioCodecId != AV_CODEC_ID_AAC) audioCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!audioCodec) code = AVERROR_ENCODER_NOT_FOUND;
        else {
            audioEncoder = avcodec_alloc_context3(audioCodec);
            audioStream = avformat_new_stream(output, nullptr);
            if (!audioEncoder || !audioStream) code = AVERROR(ENOMEM);
            else {
                audioEncoder->sample_rate = mixedAudio.sampleRate;
                audioEncoder->sample_fmt = AV_SAMPLE_FMT_FLTP;
                audioEncoder->bit_rate = 192000;
                audioEncoder->time_base = AVRational{1, mixedAudio.sampleRate};
                av_channel_layout_default(&audioEncoder->ch_layout, mixedAudio.channels);
                if (output->oformat->flags & AVFMT_GLOBALHEADER) audioEncoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
                code = avcodec_open2(audioEncoder, audioCodec, nullptr);
                if (code >= 0) code = avcodec_parameters_from_context(audioStream->codecpar, audioEncoder);
                audioStream->time_base = audioEncoder->time_base;
                audioStream->duration = targetAudioSamples;
            }
        }
    }
    if (code >= 0 && !(output->oformat->flags & AVFMT_NOFILE)) code = avio_open(&output->pb, nativeOutput.constData(), AVIO_FLAG_WRITE);
    AVDictionary *muxerOptions = nullptr;
    if (output->oformat->name && (std::strstr(output->oformat->name, "mp4") || std::strstr(output->oformat->name, "mov")))
        av_dict_set(&muxerOptions, "video_track_timescale", "90000", 0);
    if (code >= 0) code = avformat_write_header(output, &muxerOptions);
    av_dict_free(&muxerOptions);
    if (code < 0) {
        if (error) *error = QStringLiteral("Could not start the export encoders: %1").arg(ffmpegError(code));
        avcodec_free_context(&encoder);
        avcodec_free_context(&audioEncoder);
        if (!(output->oformat->flags & AVFMT_NOFILE) && output->pb) avio_closep(&output->pb);
        avformat_free_context(output);
        return false;
    }
    const qint64 targetVideoEndPts = av_rescale_q(targetVideoTicks, kRenderTimeBase, videoStream->time_base);
    const qint64 targetAudioEndPts = audioStream
        ? av_rescale_q(targetAudioSamples, AVRational{1, mixedAudio.sampleRate}, audioStream->time_base) : 0;
    const qint64 defaultVideoPacketDuration = av_rescale_q(1, AVRational{1, 30}, videoStream->time_base);
    const qint64 defaultAudioPacketDuration = audioStream
        ? av_rescale_q(audioEncoder->frame_size > 0 ? audioEncoder->frame_size : 1024,
            audioEncoder->time_base, audioStream->time_base) : 0;
    videoStream->duration = targetVideoEndPts;
    if (audioStream) audioStream->duration = targetAudioEndPts;

    AVFrame *encodedFrame = av_frame_alloc();
    if (!encodedFrame) {
        if (error) *error = QStringLiteral("Could not allocate an output frame.");
        avcodec_free_context(&encoder);
        if (!(output->oformat->flags & AVFMT_NOFILE) && output->pb) avio_closep(&output->pb);
        avformat_free_context(output);
        return false;
    }
    encodedFrame->format = encoder->pix_fmt;
    encodedFrame->width = encoder->width;
    encodedFrame->height = encoder->height;
    code = av_frame_get_buffer(encodedFrame, 32);
    SwsContext *toYuv = nullptr;
    qint64 outputPts = 0;
    qint64 nextVideoPtsTicks = 0;
    bool ok = code >= 0;
    std::map<qint64, qint64> videoFrameDurations;
    auto writePackets = [&]() -> bool {
        Packet packet;
        if (!packet.value) return false;
        int result = 0;
        while ((result = avcodec_receive_packet(encoder, packet.value)) == 0) {
            av_packet_rescale_ts(packet.value, encoder->time_base, videoStream->time_base);
            packet.value->stream_index = videoStream->index;
            if (packet.value->pts != AV_NOPTS_VALUE) {
                const qint64 framePts = av_rescale_q(packet.value->pts, videoStream->time_base, encoder->time_base);
                const auto duration = videoFrameDurations.find(framePts);
                if (duration != videoFrameDurations.end()) {
                    packet.value->duration = av_rescale_q(duration->second, encoder->time_base, videoStream->time_base);
                    videoFrameDurations.erase(duration);
                }
            }
            if (packet.value->pts != AV_NOPTS_VALUE && packet.value->pts >= 0 && targetVideoEndPts > packet.value->pts)
                packet.value->duration = std::min<qint64>(packet.value->duration > 0 ? packet.value->duration : defaultVideoPacketDuration,
                    targetVideoEndPts - packet.value->pts);
            result = av_interleaved_write_frame(output, packet.value);
            av_packet_unref(packet.value);
            if (result < 0) { code = result; return false; }
        }
        return result == AVERROR(EAGAIN) || result == AVERROR_EOF;
    };
    QImage lastVideoFrame;
    // Effects run on the GPU when possible (see gpu_effects.h). Any failure drops back to the CPU path
    // for the rest of the export, so a driver problem can never break an export.
    std::unique_ptr<GpuEffectRenderer> gpu;
    if (GpuEffectRenderer::hasPixelEffects(effects) && GpuEffectRenderer::supports(effects)) {
        QString gpuError;
        gpu = GpuEffectRenderer::create(&gpuError);
        if (!gpu) qWarning().noquote() << "SimpliFX: GPU effects unavailable, using CPU:" << gpuError;
    }
    // encodedFrame still holds the previous converted frame. When the same source image is encoded again
    // (held frames, gaps, slow-down duplicates) the effects + colour conversion are skipped entirely.
    qint64 lastEncodedKey = 0;
    bool haveEncodedFrame = false;
    auto encodeImage = [&](const QImage &raw, qint64 requestedDurationTicks = 3000) -> bool {
        if (nextVideoPtsTicks >= targetVideoTicks) return true;
        code = av_frame_make_writable(encodedFrame);   // keeps the existing pixel data if it has to reallocate
        if (code < 0) return false;
        const bool animated = std::any_of(effects.begin(), effects.end(), [](const VideoEffect &effect) {
            return effect.type == QStringLiteral("Shake") || effect.type == QStringLiteral("Scroll");
        });
        const qint64 imageKey = raw.cacheKey() ^ (animated ? (nextVideoPtsTicks + 0x9e3779b9) : 0);
        if (!haveEncodedFrame || imageKey != lastEncodedKey) {
            QImage image;
            if (gpu) {
                image = gpu->render(raw, effects, QSize(encoder->width, encoder->height), nextVideoPtsTicks * av_q2d(kRenderTimeBase));
                if (image.isNull()) {
                    qWarning().noquote() << "SimpliFX: GPU render failed, using CPU:" << gpu->lastError();
                    gpu.reset();
                }
            }
            if (image.isNull()) {
                image = applyVideoEffects(raw, effects, nextVideoPtsTicks * av_q2d(kRenderTimeBase)).scaled(encoder->width, encoder->height, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                    .convertToFormat(QImage::Format_RGBA8888);
            }
            toYuv = sws_getCachedContext(toYuv, image.width(), image.height(), AV_PIX_FMT_RGBA,
                encoder->width, encoder->height, encoder->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr);
            if (!toYuv) { code = AVERROR(ENOMEM); return false; }
            const uint8_t *sourceData[4] = {image.constBits(), nullptr, nullptr, nullptr};
            const int sourceStride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
            sws_scale(toYuv, sourceData, sourceStride, 0, image.height(), encodedFrame->data, encodedFrame->linesize);
            lastEncodedKey = imageKey;
            haveEncodedFrame = true;
        }
        const qint64 renderDuration = std::min(requestedDurationTicks, targetVideoTicks - nextVideoPtsTicks);
        encodedFrame->pts = av_rescale_q(nextVideoPtsTicks, kRenderTimeBase, encoder->time_base);
        encodedFrame->duration = std::max<qint64>(1, av_rescale_q(renderDuration, kRenderTimeBase, encoder->time_base));
        videoFrameDurations[encodedFrame->pts] = encodedFrame->duration;
        lastVideoFrame = raw;
        ++outputPts;
        nextVideoPtsTicks += renderDuration;
        code = avcodec_send_frame(encoder, encodedFrame);
        reportProgress(15 + int(std::min<qint64>(70, nextVideoPtsTicks * 70 / std::max<qint64>(1, targetVideoTicks))));
        return code >= 0 && writePackets();
    };

    // encodeImage() is a no-op once the output has reached targetVideoTicks, so every loop that
    // waits for nextVideoPtsTicks to advance must also stop at that limit; otherwise it spins forever.
    const auto reachedVideoTarget = [&]() { return nextVideoPtsTicks >= targetVideoTicks; };

    for (size_t segmentIndex = 0; segmentIndex < segments.size(); ++segmentIndex) {
        const VideoSegment &segment = segments[segmentIndex];
        if (!ok) break;
        if (reachedVideoTarget()) break;
        if (!inspect(segment.path).hasVideo) continue;
        qint64 requestedStartTicks = qRound64(std::max(0.0, segment.startSeconds) * 90000.0);
        if (requestedStartTicks < nextVideoPtsTicks) requestedStartTicks = nextVideoPtsTicks;
        // Where the next clip begins, so this clip's held last frame never runs into it.
        qint64 nextSegmentStartTicks = -1;
        if (segmentIndex + 1 < segments.size())
            nextSegmentStartTicks = qRound64(std::max(0.0, segments[segmentIndex + 1].startSeconds) * 90000.0);
        QImage gapFrame(encoder->width, encoder->height, QImage::Format_RGBA8888);
        gapFrame.fill(Qt::black);
        while (ok && nextVideoPtsTicks < requestedStartTicks && !reachedVideoTarget())
            ok = encodeImage(gapFrame, std::min<qint64>(3000, requestedStartTicks - nextVideoPtsTicks));
        if (!ok) break;
        if (reachedVideoTarget()) break;
        InputFile input;
        if (!openInput(segment.path, input, error)) { ok = false; break; }
        int videoIndex = -1;
        Decoder decoder;
        if (!openDecoder(input.format, AVMEDIA_TYPE_VIDEO, videoIndex, decoder, error, true)) { ok = false; break; }
        Frame decoded;
        Packet packet;
        if (!decoded.value || !packet.value) { ok = false; code = AVERROR(ENOMEM); break; }
        SwsContext *toRgba = nullptr;
        qint64 sourceFrameIndex = 0;
        qint64 firstSourceTimestamp = AV_NOPTS_VALUE;
        qint64 lastTargetFrame = -1;
        const AVStream *videoInputStream = input.format->streams[videoIndex];
        const AVRational nominalFrameRate = videoInputStream->avg_frame_rate.num > 0
            ? videoInputStream->avg_frame_rate : videoInputStream->r_frame_rate;
        const double sourceFrameRate = nominalFrameRate.num > 0 && nominalFrameRate.den > 0
            ? av_q2d(nominalFrameRate) : 30.0;
        QImage previousImage;
        const qint64 segmentStartTicks = nextVideoPtsTicks;
        auto encodeAtPlaybackRate = [&](const QImage &image, qint64 timestamp) {
            if (reachedVideoTarget()) return ok;
            const qint64 frameIndex = sourceFrameIndex++;
            double sourceSeconds = frameIndex / sourceFrameRate;
            if (timestamp != AV_NOPTS_VALUE) {
                if (firstSourceTimestamp == AV_NOPTS_VALUE) firstSourceTimestamp = timestamp;
                sourceSeconds = (timestamp - firstSourceTimestamp) * av_q2d(videoInputStream->time_base);
            }
            const qint64 sourceProgressTicks = segmentStartTicks + qRound64(sourceSeconds * 90000.0 / videoRate);
            reportProgress(15 + int(std::clamp<qint64>(sourceProgressTicks * 70 / std::max<qint64>(1, targetVideoTicks), 0, 70)));
            const qint64 targetFrame = std::max<qint64>(0, static_cast<qint64>(std::floor(sourceSeconds * 30.0 / videoRate)));
            lastTargetFrame = std::max(lastTargetFrame, targetFrame);
            const qint64 targetTicks = segmentStartTicks + targetFrame * 3000;
            if (previousImage.isNull()) {
                while (ok && nextVideoPtsTicks < targetTicks && !reachedVideoTarget())
                    ok = encodeImage(gapFrame, std::min<qint64>(3000, targetTicks - nextVideoPtsTicks));
                if (ok) ok = encodeImage(image);
            } else {
                while (ok && nextVideoPtsTicks < targetTicks && !reachedVideoTarget())
                    ok = encodeImage(previousImage, std::min<qint64>(3000, targetTicks - nextVideoPtsTicks));
            }
            previousImage = image;
            return ok;
        };
        int readResult = 0;
        while (ok && !reachedVideoTarget() && (readResult = av_read_frame(input.format, packet.value)) >= 0) {
            if (packet.value->stream_index == videoIndex) {
                code = avcodec_send_packet(decoder.context, packet.value);
                av_packet_unref(packet.value);
                if (code < 0 && code != AVERROR(EAGAIN)) { ok = false; break; }
                while ((code = avcodec_receive_frame(decoder.context, decoded.value)) == 0) {
                    const qint64 timestamp = decoded.value->best_effort_timestamp;
                    QImage image(decoded.value->width, decoded.value->height, QImage::Format_RGBA8888);
                    toRgba = sws_getCachedContext(toRgba, decoded.value->width, decoded.value->height,
                        static_cast<AVPixelFormat>(decoded.value->format), image.width(), image.height(), AV_PIX_FMT_RGBA,
                        SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!toRgba) { code = AVERROR(ENOMEM); ok = false; break; }
                    uint8_t *destination[4] = {image.bits(), nullptr, nullptr, nullptr};
                    int destinationStride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
                    sws_scale(toRgba, decoded.value->data, decoded.value->linesize, 0, decoded.value->height, destination, destinationStride);
                    av_frame_unref(decoded.value);
                    if (!encodeAtPlaybackRate(image, timestamp)) { ok = false; break; }
                    if (reachedVideoTarget()) break;
                }
                if (reachedVideoTarget()) break;
                if (code != AVERROR(EAGAIN) && code != AVERROR_EOF && code < 0 && ok) ok = false;
            } else av_packet_unref(packet.value);
        }
        if (ok && !reachedVideoTarget()) {
            avcodec_send_packet(decoder.context, nullptr);
            while ((code = avcodec_receive_frame(decoder.context, decoded.value)) == 0) {
                const qint64 timestamp = decoded.value->best_effort_timestamp;
                QImage image(decoded.value->width, decoded.value->height, QImage::Format_RGBA8888);
                toRgba = sws_getCachedContext(toRgba, decoded.value->width, decoded.value->height,
                    static_cast<AVPixelFormat>(decoded.value->format), image.width(), image.height(), AV_PIX_FMT_RGBA,
                    SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (!toRgba) { code = AVERROR(ENOMEM); ok = false; break; }
                uint8_t *destination[4] = {image.bits(), nullptr, nullptr, nullptr};
                int destinationStride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
                sws_scale(toRgba, decoded.value->data, decoded.value->linesize, 0, decoded.value->height, destination, destinationStride);
                av_frame_unref(decoded.value);
                if (!encodeAtPlaybackRate(image, timestamp)) { ok = false; break; }
                if (reachedVideoTarget()) break;
            }
        }
        if (ok && !previousImage.isNull()) {
            const MediaInfo info = inspect(segment.path);
            const qint64 sourceDurationUs = info.videoDurationUs > 0 ? info.videoDurationUs : info.durationUs;
            const qint64 durationTicks = sourceDurationUs > 0
                ? qRound64(sourceDurationUs * 90000.0 / AV_TIME_BASE / videoRate)
                : (lastTargetFrame + 1) * 3000;
            qint64 segmentEndTicks = segmentStartTicks + std::max(durationTicks, (lastTargetFrame + 1) * 3000);
            // Rounding the last frame up to a full 1/30 s slot would push every following clip later
            // (e.g. 0.46 s IHTX exports drift by 600 ticks each); stop at the next clip's start instead.
            if (nextSegmentStartTicks > segmentStartTicks) segmentEndTicks = std::min(segmentEndTicks, nextSegmentStartTicks);
            while (ok && nextVideoPtsTicks < segmentEndTicks && !reachedVideoTarget())
                ok = encodeImage(previousImage, std::min<qint64>(3000, segmentEndTicks - nextVideoPtsTicks));
        }
        sws_freeContext(toRgba);
        if (!ok && error && error->isEmpty()) *error = QStringLiteral("Failed while decoding or encoding a video clip: %1").arg(ffmpegError(code));
    }
    if (ok) {
        reportProgress(85);
        QImage tailFrame = lastVideoFrame;
        if (tailFrame.isNull()) {
            tailFrame = QImage(encoder->width, encoder->height, QImage::Format_RGBA8888);
            tailFrame.fill(Qt::black);
        }
        while (ok && nextVideoPtsTicks < targetVideoTicks)
            ok = encodeImage(tailFrame, std::min<qint64>(3000, targetVideoTicks - nextVideoPtsTicks));
        if (ok && !mixedAudio.interleaved.empty() && audioEncoder && audioStream) {
            const int frameSamples = audioEncoder->frame_size > 0 ? audioEncoder->frame_size : 1024;
            qint64 cursor = 0;
            while (ok && cursor < mixedAudio.frameCount()) {
                AVFrame *audioFrame = av_frame_alloc();
                if (!audioFrame) { code = AVERROR(ENOMEM); ok = false; break; }
                audioFrame->format = audioEncoder->sample_fmt;
                audioFrame->sample_rate = audioEncoder->sample_rate;
                audioFrame->nb_samples = frameSamples;
                av_channel_layout_copy(&audioFrame->ch_layout, &audioEncoder->ch_layout);
                code = av_frame_get_buffer(audioFrame, 0);
                if (code >= 0) code = av_frame_make_writable(audioFrame);
                if (code >= 0) {
                    float *left = reinterpret_cast<float *>(audioFrame->extended_data[0]);
                    float *right = reinterpret_cast<float *>(audioFrame->extended_data[1]);
                    for (int i = 0; i < frameSamples; ++i) {
                        const qint64 index = cursor + i;
                        if (index < mixedAudio.frameCount()) {
                            left[i] = std::clamp(mixedAudio.interleaved[size_t(index) * 2], -1.0f, 1.0f);
                            right[i] = std::clamp(mixedAudio.interleaved[size_t(index) * 2 + 1], -1.0f, 1.0f);
                        } else left[i] = right[i] = 0.0f;
                    }
                    audioFrame->pts = cursor;
                    code = avcodec_send_frame(audioEncoder, audioFrame);
                }
                av_frame_free(&audioFrame);
                if (code < 0) { ok = false; break; }
                Packet packet;
                if (!packet.value) { code = AVERROR(ENOMEM); ok = false; break; }
                int result = 0;
                while ((result = avcodec_receive_packet(audioEncoder, packet.value)) == 0) {
                    av_packet_rescale_ts(packet.value, audioEncoder->time_base, audioStream->time_base);
                    packet.value->stream_index = audioStream->index;
                    if (packet.value->pts != AV_NOPTS_VALUE && packet.value->pts >= 0 && targetAudioEndPts > packet.value->pts)
                        packet.value->duration = std::min<qint64>(packet.value->duration > 0 ? packet.value->duration : defaultAudioPacketDuration,
                            targetAudioEndPts - packet.value->pts);
                    result = av_interleaved_write_frame(output, packet.value);
                    av_packet_unref(packet.value);
                    if (result < 0) { code = result; ok = false; break; }
                }
                if (result != AVERROR(EAGAIN) && result != AVERROR_EOF && result < 0) { code = result; ok = false; }
                cursor += frameSamples;
                if (mixedAudio.frameCount() > 0)
                    reportProgress(85 + int(std::min<qint64>(14, cursor * 14 / mixedAudio.frameCount())));
            }
            if (ok) {
                code = avcodec_send_frame(audioEncoder, nullptr);
                if (code >= 0) {
                    Packet packet;
                    int result = 0;
                    while (packet.value && (result = avcodec_receive_packet(audioEncoder, packet.value)) == 0) {
                        av_packet_rescale_ts(packet.value, audioEncoder->time_base, audioStream->time_base);
                        packet.value->stream_index = audioStream->index;
                        if (packet.value->pts != AV_NOPTS_VALUE && packet.value->pts >= 0 && targetAudioEndPts > packet.value->pts)
                            packet.value->duration = std::min<qint64>(packet.value->duration > 0 ? packet.value->duration : defaultAudioPacketDuration,
                                targetAudioEndPts - packet.value->pts);
                        result = av_interleaved_write_frame(output, packet.value);
                        av_packet_unref(packet.value);
                        if (result < 0) { code = result; ok = false; break; }
                    }
                } else ok = false;
            }
        }
    }
    if (ok) {
        code = avcodec_send_frame(encoder, nullptr);
        if (code >= 0) ok = writePackets();
        else ok = false;
    }
    if (ok) ok = av_write_trailer(output) >= 0;
    if (ok) reportProgress(100);
    if (!ok && error && error->isEmpty()) *error = QStringLiteral("FFmpeg could not finish the export: %1").arg(ffmpegError(code));
    sws_freeContext(toYuv);
    av_frame_free(&encodedFrame);
    avcodec_free_context(&encoder);
    avcodec_free_context(&audioEncoder);
    if (!(output->oformat->flags & AVFMT_NOFILE) && output->pb) avio_closep(&output->pb);
    avformat_free_context(output);
    return ok;
}

AudioBuffer MediaEngine::decodeAudioAndStretch(const QString &path, double pitchSemitones, double speed,
    QString *error, std::function<void(int)> progress)
{
    AudioBuffer result;
    InputFile input;
    if (!openInput(path, input, error)) return {};
    int audioIndex = -1;
    Decoder decoder;
    if (!openDecoder(input.format, AVMEDIA_TYPE_AUDIO, audioIndex, decoder, error)) return {};
    AVStream *audioStream = input.format->streams[audioIndex];
    const int videoIndex = av_find_best_stream(input.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const AVStream *videoStream = videoIndex >= 0 ? input.format->streams[videoIndex] : nullptr;
    const qint64 videoStartUs = videoStream && videoStream->start_time != AV_NOPTS_VALUE
        ? av_rescale_q(videoStream->start_time, videoStream->time_base, AV_TIME_BASE_Q)
        : (input.format->start_time != AV_NOPTS_VALUE ? input.format->start_time : 0);
    qint64 firstAudioTimestamp = AV_NOPTS_VALUE;

    constexpr int outputRate = 48000;
    constexpr int outputChannels = 2;
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, outputChannels);
    AVChannelLayout inputLayout{};
    if (decoder.context->ch_layout.nb_channels > 0) av_channel_layout_copy(&inputLayout, &decoder.context->ch_layout);
    else av_channel_layout_default(&inputLayout, 2);
    SwrContext *resampler = nullptr;
    int code = swr_alloc_set_opts2(&resampler, &outputLayout, AV_SAMPLE_FMT_FLTP, outputRate,
        &inputLayout, decoder.context->sample_fmt, decoder.context->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    if (code < 0 || !resampler || (code = swr_init(resampler)) < 0) {
        swr_free(&resampler);
        if (error) *error = QStringLiteral("Could not prepare audio conversion: %1").arg(ffmpegError(code));
        return {};
    }

    std::vector<float> left;
    std::vector<float> right;
    qint64 decodedAudioFrames = 0;
    if (progress) progress(0);
    Frame frame;
    Packet packet;
    if (!frame.value || !packet.value) {
        swr_free(&resampler);
        if (error) *error = QStringLiteral("Could not allocate FFmpeg audio buffers.");
        return {};
    }
    auto appendFrame = [&]() -> bool {
        const qint64 frameTimestamp = frame.value->best_effort_timestamp != AV_NOPTS_VALUE
            ? frame.value->best_effort_timestamp : frame.value->pts;
        if (firstAudioTimestamp == AV_NOPTS_VALUE) {
            firstAudioTimestamp = frameTimestamp;
        }
        const int capacity = static_cast<int>(av_rescale_rnd(swr_get_delay(resampler, decoder.context->sample_rate) + frame.value->nb_samples,
            outputRate, decoder.context->sample_rate, AV_ROUND_UP));
        uint8_t **converted = nullptr;
        int lineSize = 0;
        int allocation = av_samples_alloc_array_and_samples(&converted, &lineSize, outputChannels, capacity, AV_SAMPLE_FMT_FLTP, 0);
        if (allocation < 0) {
            if (error) *error = QStringLiteral("Could not allocate converted audio: %1").arg(ffmpegError(allocation));
            return false;
        }
        const int samples = swr_convert(resampler, converted, capacity,
            const_cast<const uint8_t **>(frame.value->extended_data), frame.value->nb_samples);
        if (samples < 0) {
            if (error) *error = QStringLiteral("Audio conversion failed: %1").arg(ffmpegError(samples));
            av_freep(&converted[0]);
            av_freep(&converted);
            return false;
        }
        auto *channel0 = reinterpret_cast<float *>(converted[0]);
        auto *channel1 = reinterpret_cast<float *>(converted[1]);
        left.insert(left.end(), channel0, channel0 + samples);
        right.insert(right.end(), channel1, channel1 + samples);
        decodedAudioFrames += samples;
        if (progress) {
            const qint64 durationUs = input.format->duration;
            if (frameTimestamp != AV_NOPTS_VALUE && durationUs > 0) {
                const qint64 timestampUs = av_rescale_q(frameTimestamp, audioStream->time_base, AV_TIME_BASE_Q);
                const qint64 startUs = input.format->start_time != AV_NOPTS_VALUE ? input.format->start_time : 0;
                progress(qBound(0, int((timestampUs - startUs) * 100 / durationUs), 95));
            } else if (durationUs > 0) {
                progress(qBound(0, int(decodedAudioFrames * AV_TIME_BASE / outputRate * 100 / durationUs), 95));
            } else if ((decodedAudioFrames / 1024) % 32 == 0) {
                progress(std::min(90, int(decodedAudioFrames / (outputRate * 10))));
            }
        }
        av_freep(&converted[0]);
        av_freep(&converted);
        return true;
    };
    auto flushResampler = [&]() -> bool {
        const int64_t delay = swr_get_delay(resampler, decoder.context->sample_rate);
        if (delay <= 0) return true;
        const int capacity = static_cast<int>(av_rescale_rnd(delay, outputRate, decoder.context->sample_rate, AV_ROUND_UP));
        if (capacity <= 0) return true;
        uint8_t **converted = nullptr;
        int lineSize = 0;
        const int allocation = av_samples_alloc_array_and_samples(&converted, &lineSize, outputChannels,
            capacity, AV_SAMPLE_FMT_FLTP, 0);
        if (allocation < 0) {
            if (error) *error = QStringLiteral("Could not allocate the audio resampler tail: %1").arg(ffmpegError(allocation));
            return false;
        }
        const int samples = swr_convert(resampler, converted, capacity, nullptr, 0);
        if (samples < 0) {
            if (error) *error = QStringLiteral("Could not flush audio conversion: %1").arg(ffmpegError(samples));
            av_freep(&converted[0]);
            av_freep(&converted);
            return false;
        }
        const auto *channel0 = reinterpret_cast<const float *>(converted[0]);
        const auto *channel1 = reinterpret_cast<const float *>(converted[1]);
        left.insert(left.end(), channel0, channel0 + samples);
        right.insert(right.end(), channel1, channel1 + samples);
        av_freep(&converted[0]);
        av_freep(&converted);
        return true;
    };

    bool decodeOk = true;
    while (av_read_frame(input.format, packet.value) >= 0) {
        if (packet.value->stream_index == audioIndex) {
            code = avcodec_send_packet(decoder.context, packet.value);
            av_packet_unref(packet.value);
            if (code < 0 && code != AVERROR(EAGAIN)) {
                if (error) *error = QStringLiteral("Audio decoding failed: %1").arg(ffmpegError(code));
                decodeOk = false;
                break;
            }
            while ((code = avcodec_receive_frame(decoder.context, frame.value)) == 0) {
                decodeOk = appendFrame();
                av_frame_unref(frame.value);
                if (!decodeOk) break;
            }
            if (!decodeOk) break;
        } else {
            av_packet_unref(packet.value);
        }
    }
    if (decodeOk) {
        avcodec_send_packet(decoder.context, nullptr);
        while (avcodec_receive_frame(decoder.context, frame.value) == 0) {
            decodeOk = appendFrame();
            av_frame_unref(frame.value);
            if (!decodeOk) break;
        }
    }
    if (decodeOk) decodeOk = flushResampler();
    swr_free(&resampler);
    if (!decodeOk) {
        if (error && error->isEmpty()) *error = QStringLiteral("Could not decode the audio stream.");
        return {};
    }
    if (left.empty()) {
        if (error) *error = QStringLiteral("The audio stream is empty.");
        return {};
    }
    speed = std::clamp(speed, 0.25, 4.0);
    const qint64 audioStartUs = firstAudioTimestamp != AV_NOPTS_VALUE
        ? av_rescale_q(firstAudioTimestamp, audioStream->time_base, AV_TIME_BASE_Q)
        : (audioStream->start_time != AV_NOPTS_VALUE
            ? av_rescale_q(audioStream->start_time, audioStream->time_base, AV_TIME_BASE_Q)
            : videoStartUs);
    result.startSample = qRound64((audioStartUs - videoStartUs) * double(outputRate) / AV_TIME_BASE / speed);
    const int inputFrames = static_cast<int>(left.size());
    const int outputFrames = std::max(1, static_cast<int>(std::llround(inputFrames / speed)));
    std::vector<float> stretchedLeft;
    std::vector<float> stretchedRight;
    const bool identity = std::abs(speed - 1.0) < 1e-6 && std::abs(pitchSemitones) < 1e-6;
    if (identity) {
        // No speed or pitch change: skip the phase vocoder entirely. It would only add latency and artifacts.
        stretchedLeft = left;
        stretchedRight = right;
        stretchedLeft.resize(static_cast<size_t>(outputFrames), 0.0f);
        stretchedRight.resize(static_cast<size_t>(outputFrames), 0.0f);
    } else {
        signalsmith::stretch::SignalsmithStretch<float> stretch;
        stretch.presetDefault(outputChannels, outputRate);
        stretch.setTransposeSemitones(static_cast<float>(pitchSemitones));
        // A plain process() call leaves the output delayed by the stretcher's latency (~tens of ms), and
        // the tail is cut off. That delay stacked up on every IHTX pass. exact() pre-rolls the start and
        // flushes the tail so the output lines up with the input. It needs at least outputSeekLength(rate)
        // input frames (this grows with speed), so very short clips are zero-padded and trimmed back afterwards.
        const int paddedInput = std::max(inputFrames, stretch.outputSeekLength(static_cast<float>(speed)) + 1);
        const int paddedOutput = std::max(outputFrames, static_cast<int>(std::llround(paddedInput / speed)));
        left.resize(static_cast<size_t>(paddedInput), 0.0f);
        right.resize(static_cast<size_t>(paddedInput), 0.0f);
        stretchedLeft.assign(static_cast<size_t>(paddedOutput), 0.0f);
        stretchedRight.assign(static_cast<size_t>(paddedOutput), 0.0f);
        float *inputChannels[outputChannels] = {left.data(), right.data()};
        float *outputChannelsData[outputChannels] = {stretchedLeft.data(), stretchedRight.data()};
        if (!stretch.exact(inputChannels, paddedInput, outputChannelsData, paddedOutput)) {
            stretch.reset();
            stretch.process(inputChannels, paddedInput, outputChannelsData, paddedOutput);
        }
        stretchedLeft.resize(static_cast<size_t>(outputFrames));
        stretchedRight.resize(static_cast<size_t>(outputFrames));
    }

    result.sampleRate = outputRate;
    result.channels = outputChannels;
    result.interleaved.resize(static_cast<size_t>(outputFrames) * outputChannels);
    for (int i = 0; i < outputFrames; ++i) {
        result.interleaved[size_t(i) * 2] = stretchedLeft[size_t(i)];
        result.interleaved[size_t(i) * 2 + 1] = stretchedRight[size_t(i)];
    }
    if (progress) progress(100);
    return result;
}

} // namespace simpli
