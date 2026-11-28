#pragma once

#include <QImage>
#include <QColor>
#include <QString>
#include <functional>

#include <vector>

namespace simpli {

struct MediaInfo {
    QString path;
    QString format;
    qint64 durationUs = 0;
    qint64 videoDurationUs = 0;
    int width = 0;
    int height = 0;
    int audioChannels = 0;
    int audioSampleRate = 0;
    bool hasVideo = false;
    bool hasAudio = false;
};

struct AudioBuffer {
    int sampleRate = 48000;
    int channels = 2;
    qint64 startSample = 0;
    std::vector<float> interleaved;

    qint64 frameCount() const { return channels > 0 ? qint64(interleaved.size() / size_t(channels)) : 0; }
};

struct GradientStop {
    double position = 0.0;
    QColor color = QColor(0, 0, 0, 0);
};

struct VideoEffect {
    QString type;
    double hue = 0.0;
    double saturation = 1.0;
    double luminance = 1.0;
    double blend = 1.0;
    double amount = 1.0;
    double scaleX = 1.0;
    double scaleY = 1.0;
    bool proportional = false;
    double centerX = 0.5;
    double centerY = 0.5;
    double verticalWaves = 0.0;
    double horizontalWaves = 0.0;
    double verticalAmplitude = 0.0;
    double horizontalAmplitude = 0.0;
    double verticalPhase = 0.0;
    double horizontalPhase = 0.0;
    double angle = 0.0;
    QColor background = Qt::black;
    std::vector<GradientStop> gradient = {{0.0, QColor(0, 0, 0, 0)}, {0.5, QColor(0, 0, 0, 0)}, {1.0, QColor(0, 0, 0, 0)}};
    double panCropAngle = 0.0;
    double cropLeft = 0.0;
    double cropRight = 0.0;
    double cropTop = 0.0;
    double cropBottom = 0.0;
    bool flipHorizontal = true;
    bool flipVertical = false;
};

struct AudioEffect {
    QString type;
    int bits = 8;
    int downsample = 1;
};

struct VideoSegment {
    QString path;
    double startSeconds = 0.0;
};

class MediaEngine final {
public:
    static MediaInfo inspect(const QString &path);
    static QImage decodeFirstVideoFrame(const QString &path);
    static QImage decodeVideoFrame(const QString &path, qint64 timestampUs);
    static AudioBuffer decodeAudioAndStretch(const QString &path, double pitchSemitones, double speed,
        QString *error = nullptr, std::function<void(int)> progress = {});
    static QImage applyVideoEffects(const QImage &source, const std::vector<VideoEffect> &effects);
    static AudioBuffer applyAudioEffects(AudioBuffer source, const std::vector<AudioEffect> &effects);
    static bool renderVideo(const QString &outputPath, std::vector<VideoSegment> segments,
        const std::vector<VideoEffect> &effects, const std::vector<double> &pitchSemitones, double speed,
        const std::vector<AudioEffect> &audioEffects, QString *error = nullptr, std::function<void(int)> progress = {},
        double exactDurationSeconds = -1.0);
};

} // namespace simpli
