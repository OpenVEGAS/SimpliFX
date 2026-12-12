#include <QApplication>
#include <QAudioFormat>
#include <QAudioSink>
#include <QCryptographicHash>
#include <QBuffer>
#include <QColor>
#include <QCheckBox>
#include <QColorDialog>
#include <QCloseEvent>
#include <QComboBox>
#include <QDataStream>
#include <QAction>
#include <QDir>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDesktopServices>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QFileInfo>
#include <QFrame>
#include <QFutureWatcher>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMouseEvent>
#include <QMediaDevices>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QPushButton>
#include <QPixmap>
#include <QProgressBar>
#include <QGroupBox>
#include <QScreen>
#include <QScroller>
#include <QScrollArea>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QSettings>
#include <QSlider>
#include <QStatusBar>
#include <QStandardPaths>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>
#include <QTemporaryDir>
#include <QTableWidget>
#include <QUrl>
#include <QUndoCommand>
#include <QUndoStack>
#include <QVBoxLayout>
#include <QWidget>

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

#include "media_engine.h"
#include "gpu_effects.h"

namespace {

using simpli::AudioBuffer;
using simpli::CurvePoint;
using simpli::GradientStop;
using simpli::MediaEngine;
using simpli::MediaInfo;
using simpli::VideoEffect;
using simpli::VideoSegment;

struct ImportedClip {
    QString path;
    MediaInfo info;
    double start = -1.0;
};

struct AudioPreparationResult {
    QByteArray payload;
    QString error;
    int bytesPerFrame = 0;
    int sampleRate = 0;
};

struct VideoFilter {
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
    int tilesX = 3;
    int tilesY = 3;
    double shakeX = 10.0;
    double shakeY = 10.0;
    bool shakeRotate = false;
    double shakeZoom = 1.0;
    double scrollSpeedX = 0.1;
    double scrollSpeedY = 0.1;
    double scrollOffsetX = 0.0;
    double scrollOffsetY = 0.0;
    bool channelNormalize = false;
    std::array<std::array<double, 5>, 4> channelRows = {{{{1,0,0,0,0}},{{0,1,0,0,0}},{{0,0,1,0,0}},{{0,0,0,1,0}}}};
    double labLightness = 1.0;
    double labA = 0.0;
    double labB = 0.0;
    bool invertLuminance = false;
    double labDesaturate = 0.0;
    std::array<std::vector<CurvePoint>, 4> curves = [] {
        std::array<std::vector<CurvePoint>, 4> result;
        for (auto &curve : result) curve = {{0.0, 0.0}, {1.0, 1.0}};
        return result;
    }();
    bool smoothCurves = true;
};

struct AudioFilter {
    QString type;
    std::vector<double> pitches{0.0};
    int bits = 8;
    int downsample = 1;
    double vibratoGainDb = 0.0;
    double vibratoSemitones = 12.0;
    double vibratoFrequency = 1.0;
    bool vibratoBlend = false;
    std::vector<CurvePoint> vibratoPoints = {{0.0, -1.0}, {0.5, 1.0}, {1.0, -1.0}};
};

struct ExportResult {
    QString path;
    QString error;
    bool success = false;
};

bool skipDuplicatedSchema10CropFields(QDataStream &stream, const VideoFilter &filter)
{
    if (!stream.device() || stream.device()->isSequential()) return false;
    const qint64 position = stream.device()->pos();
    double angle = 0.0, left = 0.0, right = 0.0, top = 0.0, bottom = 0.0;
    bool flipHorizontal = false, flipVertical = false;
    stream >> angle >> left >> right >> top >> bottom >> flipHorizontal >> flipVertical;
    const bool duplicate = stream.status() == QDataStream::Ok
        && angle == filter.panCropAngle && left == filter.cropLeft && right == filter.cropRight
        && top == filter.cropTop && bottom == filter.cropBottom
        && flipHorizontal == filter.flipHorizontal && flipVertical == filter.flipVertical;
    if (!duplicate) {
        stream.resetStatus();
        stream.device()->seek(position);
    }
    return duplicate;
}

struct CompilationRenderStep {
    std::vector<VideoEffect> videoEffects;
    std::vector<double> pitches;
    std::vector<simpli::AudioEffect> audioEffects;
    double speed = 1.0;
};

struct Theme {
    QString name;
    QString accent;
    QString accentHover;
    QString accentSoft;
};

class SliderCommand final : public QUndoCommand {
public:
    SliderCommand(QString label, const void *key, double value,
        std::function<void(double)> apply, double previous)
        : QUndoCommand(std::move(label)), m_key(key), m_value(value), m_apply(std::move(apply)), m_previous(previous) {}
    void undo() override { m_apply(m_previous); }
    void redo() override { m_apply(m_value); }
    int id() const override { return 1; }
    bool mergeWith(const QUndoCommand *other) override
    {
        const auto *command = dynamic_cast<const SliderCommand *>(other);
        if (!command || command->m_key != m_key) return false;
        m_value = command->m_value;
        return true;
    }
private:
    const void *m_key;
    double m_value;
    std::function<void(double)> m_apply;
    double m_previous;
};

const QList<Theme> themes = {
    {QStringLiteral("Open Source Green"), QStringLiteral("#36c98f"), QStringLiteral("#54dba5"), QStringLiteral("#173b30")},
    {QStringLiteral("Ocean Blue"), QStringLiteral("#55a8ff"), QStringLiteral("#72b7ff"), QStringLiteral("#1b3450")},
    {QStringLiteral("Violet"), QStringLiteral("#a887ff"), QStringLiteral("#b99eff"), QStringLiteral("#302647")},
    {QStringLiteral("Warm Amber"), QStringLiteral("#f1b65b"), QStringLiteral("#f5c675"), QStringLiteral("#403321")},
};

QString buttonStyle(const Theme &theme)
{
    return QStringLiteral(
        "QPushButton{background:%1;color:#101613;border:0;border-radius:8px;padding:10px 15px;font-weight:700;}"
        "QPushButton:hover{background:%2;} QPushButton:disabled{background:#303a35;color:#718078;}"
    ).arg(theme.accent, theme.accentHover);
}

QString appStyle(const Theme &theme)
{
    return QStringLiteral(
        "QWidget{background:#111714;color:#e8f0eb;font-family:'Inter','SF Pro Display','Segoe UI',sans-serif;font-size:13px;}"
        "QMainWindow{background:#111714;} QLabel#muted{color:#8b9991;} QLabel#eyebrow{color:%1;font-size:11px;font-weight:800;letter-spacing:1px;}"
        "QFrame#panel{background:#19211d;border:1px solid #2a3530;border-radius:12px;}"
        "QFrame#softPanel{background:#151c18;border:1px solid #27312c;border-radius:10px;}"
        "QPushButton{background:#202923;color:#dce7e0;border:1px solid #303c35;border-radius:7px;padding:8px 12px;}"
        "QPushButton:hover{background:#29352e;border-color:#47584e;} QPushButton:pressed{background:%2;}"
        "QPushButton#primary{background:%1;color:#101613;border:0;font-weight:700;} QPushButton#primary:hover{background:%3;}"
        "QPushButton#quiet{background:transparent;border-color:transparent;color:#a7b4ac;} QPushButton#quiet:hover{background:#202923;color:#fff;}"
        "QLineEdit,QSpinBox,QDoubleSpinBox,QComboBox{background:#111714;border:1px solid #344139;border-radius:6px;padding:7px;color:#e8f0eb;}"
        "QComboBox::drop-down{border:0;width:24px;} QComboBox QAbstractItemView{background:#1b241f;color:#e8f0eb;selection-background-color:%2;}"
        "QSlider::groove:horizontal{height:4px;background:#354139;border-radius:2px;} QSlider::sub-page:horizontal{background:%1;border-radius:2px;}"
        "QSlider::handle:horizontal{background:#e5f1e9;border:2px solid %1;width:12px;height:12px;margin:-6px 0;border-radius:7px;}"
        "QCheckBox{spacing:8px;} QCheckBox::indicator{width:15px;height:15px;border:1px solid #58665e;border-radius:4px;background:#111714;} QCheckBox::indicator:checked{background:%1;border-color:%1;}"
        "QTableWidget{background:#151c18;alternate-background-color:#19211d;border:1px solid #2a3530;border-radius:8px;gridline-color:#27312c;}"
        "QHeaderView::section{background:#202923;color:#9eada4;padding:8px;border:0;border-bottom:1px solid #303c35;}"
        "QMenuBar{background:#111714;color:#cbd7cf;} QMenuBar::item:selected,QMenu::item:selected{background:#26342c;} QMenu{background:#19211d;border:1px solid #344139;}"
        "QScrollBar:vertical{background:#151c18;width:9px;margin:0;} QScrollBar::handle:vertical{background:#435149;border-radius:4px;min-height:25px;}"
    ).arg(theme.accent, theme.accentSoft, theme.accentHover);
}

QLabel *label(const QString &text, const QString &objectName = {})
{
    auto *result = new QLabel(text);
    if (!objectName.isEmpty()) result->setObjectName(objectName);
    return result;
}

QFrame *panel(const QString &objectName = QStringLiteral("panel"))
{
    auto *frame = new QFrame;
    frame->setObjectName(objectName);
    return frame;
}

QPushButton *makeButton(const QString &text, bool primary = false)
{
    auto *button = new QPushButton(text);
    if (primary) button->setObjectName(QStringLiteral("primary"));
    return button;
}

bool isPhoneBuild()
{
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    return true;
#else
    return false;
#endif
}

QFileDialog::Options fileDialogOptions()
{
    return isPhoneBuild() ? QFileDialog::Options{} : QFileDialog::Options(QFileDialog::DontUseNativeDialog);
}

QString prepareMediaPath(const QString &selectedPath, QString *error)
{
    if (!isPhoneBuild()) return selectedPath;

    const QUrl selectedUrl(selectedPath);
    const QString readableSource = selectedUrl.isLocalFile() ? selectedUrl.toLocalFile() : selectedPath;
    const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const QString mediaDirectory = QDir(appData).filePath(QStringLiteral("ImportedMedia"));
    if (appData.isEmpty() || !QDir().mkpath(mediaDirectory)) {
        if (error) *error = QStringLiteral("Could not create SimpliFX's media storage folder.");
        return {};
    }

    const QString absoluteSource = QFileInfo(readableSource).absoluteFilePath();
    const QString absoluteMediaDirectory = QDir(mediaDirectory).absolutePath() + QDir::separator();
    if (absoluteSource.startsWith(absoluteMediaDirectory)) return absoluteSource;

    QString displayName = selectedUrl.scheme() == QStringLiteral("content")
        ? selectedUrl.fileName(QUrl::FullyDecoded) : QFileInfo(readableSource).fileName();
    displayName = QFileInfo(displayName).fileName();
    if (displayName.isEmpty()) displayName = QStringLiteral("Imported media");
    const QByteArray sourceHash = QCryptographicHash::hash(selectedPath.toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    const QString stagedPath = QDir(mediaDirectory).filePath(QString::fromLatin1(sourceHash) + QLatin1Char('_') + displayName);
    if (QFileInfo::exists(stagedPath)) return stagedPath;

    QFile input(readableSource);
    if (!input.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Could not read the selected media: %1").arg(input.errorString());
        return {};
    }
    QSaveFile output(stagedPath);
    if (!output.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Could not create an app-owned media copy: %1").arg(output.errorString());
        return {};
    }
    while (!input.atEnd()) {
        const QByteArray block = input.read(1024 * 1024);
        if (block.isEmpty()) {
            if (input.error() != QFileDevice::NoError) {
                if (error) *error = QStringLiteral("Could not read the selected media: %1").arg(input.errorString());
                output.cancelWriting();
                return {};
            }
            break;
        }
        if (output.write(block) != block.size()) {
            if (error) *error = QStringLiteral("Could not copy the selected media: %1").arg(output.errorString());
            output.cancelWriting();
            return {};
        }
    }
    if (!output.commit()) {
        if (error) *error = QStringLiteral("Could not finish copying the selected media: %1").arg(output.errorString());
        return {};
    }
    return stagedPath;
}

void resizeDialogForPhone(QDialog &dialog, const QSize &desktopSize)
{
    if (!isPhoneBuild()) {
        dialog.resize(desktopSize);
        return;
    }
    const QRect available = QApplication::primaryScreen()
        ? QApplication::primaryScreen()->availableGeometry() : QRect(0, 0, 400, 760);
    dialog.setMinimumSize(0, 0);
    dialog.resize(available.size());
}

void addPhoneDialogHeader(QDialog &dialog, QVBoxLayout *layout, const QString &title)
{
    if (!isPhoneBuild()) return;
    auto *header = new QHBoxLayout;
    auto *heading = new QLabel(title, &dialog);
    heading->setStyleSheet(QStringLiteral("font-size:18px;font-weight:700;"));
    header->addWidget(heading);
    header->addStretch();
    auto *close = new QPushButton(QStringLiteral("×"), &dialog);
    close->setAccessibleName(QStringLiteral("Close"));
    close->setMinimumSize(44, 44);
    close->setStyleSheet(QStringLiteral("font-size:24px;"));
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::reject);
    header->addWidget(close);
    layout->addLayout(header);
}

class TimelineWidget final : public QWidget {
public:
    explicit TimelineWidget(const Theme &theme, QWidget *parent = nullptr)
        : QWidget(parent), accent(theme.accent), accentSoft(theme.accentSoft)
    {
        setMinimumHeight(174);
        setMinimumWidth(820);
        setMouseTracking(true);
    }

    double addClip(const ImportedClip &clip)
    {
        for (const auto &existing : clips) if (existing.path == clip.path) return existing.start;
        double end = 0.0;
        for (const auto &existing : clips) end = std::max(end, existing.start + std::max(existing.duration, 0.65) + 0.15);
        const double start = clip.start >= 0 ? clip.start : end;
        clips.push_back({clip.path, QFileInfo(clip.path).fileName(), clip.info, start, durationFor(clip.info)});
        updateWidth();
        update();
        return start;
    }

    void setSelectedPath(const QString &path)
    {
        selectedPath = path;
        update();
    }

    std::function<void(const QString &, qint64)> clipActivated;
    std::function<void(const QString &, double)> clipMoved;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.fillRect(rect(), QColor(QStringLiteral("#151c18")));
        const int labelWidth = 88;
        const int rulerHeight = 27;
        const int rowHeight = 44;
        const int scale = 80;
        const int timelineWidth = width() - labelWidth;

        painter.fillRect(0, 0, width(), rulerHeight, QColor(QStringLiteral("#202923")));
        painter.setPen(QColor(QStringLiteral("#9eada4")));
        painter.drawText(QRect(12, 0, labelWidth - 16, rulerHeight), Qt::AlignVCenter, QStringLiteral("TIME"));
        const int seconds = std::max(1, (timelineWidth / scale) + 1);
        for (int second = 0; second <= seconds; ++second) {
            const int x = labelWidth + second * scale;
            painter.setPen(QColor(QStringLiteral("#344139")));
            painter.drawLine(x, rulerHeight, x, height());
            painter.setPen(QColor(QStringLiteral("#9eada4")));
            painter.drawText(x + 5, 18, QStringLiteral("%1s").arg(second));
        }

        const QString trackNames[] = {QStringLiteral("Video"), QStringLiteral("Audio"), QStringLiteral("Effects")};
        for (int row = 0; row < 3; ++row) {
            const int y = rulerHeight + row * rowHeight;
            painter.fillRect(0, y, width(), rowHeight, row % 2 ? QColor(QStringLiteral("#171f1a")) : QColor(QStringLiteral("#19211d")));
            painter.setPen(QColor(QStringLiteral("#8b9991")));
            painter.drawText(QRect(12, y, labelWidth - 18, rowHeight), Qt::AlignVCenter, trackNames[row]);
            painter.setPen(QColor(QStringLiteral("#2a3530")));
            painter.drawLine(0, y + rowHeight - 1, width(), y + rowHeight - 1);
        }

        for (const Clip &clip : clips) {
            if (clip.info.hasVideo) drawClip(painter, clip, 0, labelWidth, rulerHeight, rowHeight, scale);
            if (clip.info.hasAudio) drawClip(painter, clip, 1, labelWidth, rulerHeight, rowHeight, scale);
        }
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) return;
        const QPoint point = event->position().toPoint();
        const int row = (point.y() - 27) / 44;
        if (row < 0 || row > 1) return;
        const int labelWidth = 88;
        const int scale = 80;
        for (int i = static_cast<int>(clips.size()) - 1; i >= 0; --i) {
            Clip &clip = clips[size_t(i)];
            if ((row == 0 && !clip.info.hasVideo) || (row == 1 && !clip.info.hasAudio)) continue;
            const int x = labelWidth + static_cast<int>(clip.start * scale);
            const int y = 27 + row * 44 + 5;
            const int w = std::max(44, static_cast<int>(clip.duration * scale) - 4);
            const QRect clipRect(x, y, w, 34);
            if (!clipRect.contains(point)) continue;
            selectedPath = clip.path;
            dragPath = clip.path;
            dragOffset = point.x() - x;
            dragging = true;
            const double localSeconds = std::clamp((point.x() - x) / double(scale), 0.0, clip.duration);
            if (clipActivated) clipActivated(clip.path, qRound64(localSeconds * 1000000.0));
            update();
            return;
        }
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (!dragging || dragPath.isEmpty() || !(event->buttons() & Qt::LeftButton)) return;
        auto it = std::find_if(clips.begin(), clips.end(), [this](const Clip &clip) { return clip.path == dragPath; });
        if (it == clips.end()) return;
        it->start = std::max(0.0, (event->position().x() - dragOffset - 88) / 80.0);
        if (clipMoved) clipMoved(it->path, it->start);
        updateWidth();
        update();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            dragging = false;
            dragPath.clear();
        }
    }

private:
    struct Clip {
        QString path;
        QString name;
        MediaInfo info;
        double start = 0.0;
        double duration = 1.0;
    };

    static double durationFor(const MediaInfo &info)
    {
        return info.durationUs > 0 ? std::max(0.1, info.durationUs / 1000000.0) : 1.0;
    }

    void drawClip(QPainter &painter, const Clip &clip, int row, int labelWidth, int rulerHeight, int rowHeight, int scale)
    {
        const int x = labelWidth + static_cast<int>(clip.start * scale);
        const int y = rulerHeight + row * rowHeight + 5;
        const int w = std::max(44, static_cast<int>(clip.duration * scale) - 4);
        const QRect clipRect(x, y, w, 34);
        const bool selected = clip.path == selectedPath;
        painter.setPen(selected ? QColor(accent) : QColor(QStringLiteral("#42564a")));
        painter.setBrush(selected ? QColor(accentSoft) : QColor(QStringLiteral("#26372d")));
        painter.drawRoundedRect(clipRect, 5, 5);
        painter.setPen(QColor(QStringLiteral("#e2ece5")));
        const QString durationText = QStringLiteral("%1s").arg(clip.duration, 0, 'f', 1);
        const QString content = QFontMetrics(painter.font()).elidedText(clip.name + QStringLiteral("  ·  ") + durationText,
            Qt::ElideRight, std::max(20, w - 14));
        painter.drawText(clipRect.adjusted(7, 0, -5, 0), Qt::AlignVCenter, content);
    }

    void updateWidth()
    {
        double end = 0.0;
        for (const Clip &clip : clips) end = std::max(end, clip.start + std::max(clip.duration, 0.65));
        setMinimumWidth(std::max(820, 110 + static_cast<int>(end * 80)));
        updateGeometry();
    }

    QString accent;
    QString accentSoft;
    QString selectedPath;
    QString dragPath;
    int dragOffset = 0;
    bool dragging = false;
    std::vector<Clip> clips;
};

class ColorCurveWidget final : public QWidget {
public:
    explicit ColorCurveWidget(std::array<std::vector<CurvePoint>, 4> *curves, QWidget *parent = nullptr)
        : QWidget(parent), curves(curves)
    {
        setMinimumSize(isPhoneBuild() ? QSize(280, 230) : QSize(500, 380));
        setMouseTracking(true);
    }

    void setChannel(int value) { channel = qBound(0, value, 3); update(); }
    void setShowAll(bool value) { showAll = value; update(); }
    void setSmooth(bool value) { smooth = value; update(); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.fillRect(rect(), QColor(QStringLiteral("#ecebed")));
        const QRectF graph = graphRect();
        painter.fillRect(graph, Qt::white);
        painter.setPen(QColor(QStringLiteral("#d1d0d2")));
        for (int i = 0; i <= 4; ++i) {
            const qreal t = i / 4.0;
            painter.drawLine(QPointF(graph.left() + graph.width() * t, graph.top()), QPointF(graph.left() + graph.width() * t, graph.bottom()));
            painter.drawLine(QPointF(graph.left(), graph.bottom() - graph.height() * t), QPointF(graph.right(), graph.bottom() - graph.height() * t));
        }
        painter.setPen(QColor(QStringLiteral("#8a898b")));
        painter.drawRect(graph);
        const std::array<QColor, 4> colors = {QColor(95, 95, 95), QColor(197, 69, 65), QColor(34, 115, 80), QColor(55, 102, 190)};
        for (int index = 0; index < 4; ++index) {
            if (!showAll && index != channel) continue;
            const auto &points = (*curves)[size_t(index)];
            if (points.size() < 2) continue;
            QPainterPath path;
            path.moveTo(toWidget(points.front(), graph));
            for (size_t i = 0; i + 1 < points.size(); ++i) {
                const CurvePoint &before = points[i == 0 ? i : i - 1];
                const CurvePoint &a = points[i];
                const CurvePoint &b = points[i + 1];
                const CurvePoint &after = points[std::min(i + 2, points.size() - 1)];
                if (smooth) {
                    CurvePoint c1{a.x + (b.x - a.x) / 3.0, a.y + (b.y - before.y) / 6.0};
                    CurvePoint c2{a.x + 2.0 * (b.x - a.x) / 3.0, b.y - (after.y - a.y) / 6.0};
                    c1.y = std::clamp(c1.y, 0.0, 1.0);
                    c2.y = std::clamp(c2.y, 0.0, 1.0);
                    path.cubicTo(toWidget(c1, graph), toWidget(c2, graph), toWidget(b, graph));
                } else path.lineTo(toWidget(b, graph));
            }
            QPen pen(colors[size_t(index)]);
            pen.setWidth(index == channel ? 3 : 1);
            painter.setPen(pen);
            painter.drawPath(path);
            if (index == channel) {
                painter.setPen(QPen(colors[size_t(index)], 1));
                painter.setBrush(Qt::white);
                for (const CurvePoint &point : points) painter.drawEllipse(toWidget(point, graph), 4.5, 4.5);
            }
        }
        QLinearGradient gradient(graph.left(), graph.bottom() + 10, graph.right(), graph.bottom() + 10);
        gradient.setColorAt(0, Qt::black);
        gradient.setColorAt(1, Qt::white);
        painter.fillRect(QRectF(graph.left(), graph.bottom() + 10, graph.width(), 17), gradient);
        painter.setPen(QColor(QStringLiteral("#777579")));
        painter.drawRect(QRectF(graph.left(), graph.bottom() + 10, graph.width(), 17));
        painter.drawText(QRectF(graph.left(), graph.bottom() + 30, graph.width(), 18), Qt::AlignCenter,
            QStringLiteral("Double-click to add or remove a point · Drag points to shape the curve"));
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) return;
        const QRectF graph = graphRect();
        const auto &points = (*curves)[size_t(channel)];
        selectedPoint = -1;
        for (size_t i = 0; i < points.size(); ++i) {
            if (QLineF(event->position(), toWidget(points[i], graph)).length() < 12.0) { selectedPoint = int(i); break; }
        }
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (selectedPoint < 0 || !(event->buttons() & Qt::LeftButton)) return;
        auto &points = (*curves)[size_t(channel)];
        const QRectF graph = graphRect();
        if (selectedPoint >= int(points.size())) return;
        CurvePoint &point = points[size_t(selectedPoint)];
        double x = std::clamp((event->position().x() - graph.left()) / graph.width(), 0.0, 1.0);
        const double y = std::clamp(1.0 - (event->position().y() - graph.top()) / graph.height(), 0.0, 1.0);
        if (selectedPoint == 0) x = 0.0;
        else if (selectedPoint == int(points.size()) - 1) x = 1.0;
        else x = std::clamp(x, points[size_t(selectedPoint - 1)].x + 0.005, points[size_t(selectedPoint + 1)].x - 0.005);
        point.x = x;
        point.y = y;
        update();
    }

    void mouseReleaseEvent(QMouseEvent *) override { selectedPoint = -1; }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton || !graphRect().contains(event->position())) return;
        auto &points = (*curves)[size_t(channel)];
        const QRectF graph = graphRect();
        int nearest = -1;
        for (size_t i = 1; i + 1 < points.size(); ++i) {
            if (QLineF(event->position(), toWidget(points[i], graph)).length() < 13.0) { nearest = int(i); break; }
        }
        if (nearest >= 0) points.erase(points.begin() + nearest);
        else {
            CurvePoint point{std::clamp((event->position().x() - graph.left()) / graph.width(), 0.0, 1.0),
                std::clamp(1.0 - (event->position().y() - graph.top()) / graph.height(), 0.0, 1.0)};
            const auto at = std::lower_bound(points.begin(), points.end(), point.x,
                [](const CurvePoint &existing, double x) { return existing.x < x; });
            points.insert(at, point);
        }
        update();
    }

private:
    QRectF graphRect() const { return QRectF(42, 12, width() - 58, height() - 82); }
    static QPointF toWidget(const CurvePoint &point, const QRectF &graph)
    { return QPointF(graph.left() + point.x * graph.width(), graph.bottom() - point.y * graph.height()); }

    std::array<std::vector<CurvePoint>, 4> *curves = nullptr;
    int channel = 0;
    int selectedPoint = -1;
    bool showAll = true;
    bool smooth = true;
};

class VibratoGraphWidget final : public QWidget {
public:
    explicit VibratoGraphWidget(std::vector<CurvePoint> *points, QWidget *parent = nullptr)
        : QWidget(parent), points(points)
    {
        setMinimumSize(isPhoneBuild() ? QSize(260, 210) : QSize(430, 260));
        setMouseTracking(true);
    }
    void setBlend(bool value) { blend = value; update(); }
    std::function<void()> changed;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.fillRect(rect(), QColor(QStringLiteral("#ecebed")));
        const QRectF plot = plotRect();
        painter.fillRect(plot, Qt::white);
        painter.setPen(QColor(QStringLiteral("#d8d8d8")));
        for (int i = 0; i <= 4; ++i) {
            const double x = plot.left() + plot.width() * i / 4.0;
            painter.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        }
        painter.setPen(QPen(QColor(QStringLiteral("#777777")), 1.4));
        const double zeroY = plot.top() + plot.height() * 0.5;
        painter.drawLine(QPointF(plot.left(), zeroY), QPointF(plot.right(), zeroY));
        painter.drawLine(QPointF(plot.left(), plot.top()), QPointF(plot.left(), plot.bottom()));
        painter.drawLine(QPointF(plot.right(), plot.top()), QPointF(plot.right(), plot.bottom()));
        painter.setPen(QColor(QStringLiteral("#205d47")));
        painter.setBrush(Qt::NoBrush);
        QPainterPath path;
        if (!points->empty()) {
            path.moveTo(toWidget(points->front(), plot));
            for (size_t i = 0; i + 1 < points->size(); ++i) {
                const QPointF a = toWidget((*points)[i], plot);
                const QPointF b = toWidget((*points)[i + 1], plot);
                for (int step = 1; step <= 20; ++step) {
                    double t = step / 20.0;
                    if (blend) t = t * t * (3.0 - 2.0 * t);
                    path.lineTo(a.x() + (b.x() - a.x()) * t, a.y() + (b.y() - a.y()) * t);
                }
            }
        }
        painter.drawPath(path);
        painter.setBrush(Qt::white);
        painter.setPen(QPen(QColor(QStringLiteral("#244f73")), 2));
        for (const CurvePoint &point : *points) painter.drawRect(QRectF(toWidget(point, plot) - QPointF(4, 4), QSizeF(8, 8)));
        painter.setPen(QColor(QStringLiteral("#333333")));
        painter.drawText(QRectF(plot.left() - 42, plot.top() - 5, 36, 18), Qt::AlignRight, QStringLiteral("+1.0"));
        painter.drawText(QRectF(plot.left() - 42, zeroY - 9, 36, 18), Qt::AlignRight, QStringLiteral("0"));
        painter.drawText(QRectF(plot.left() - 42, plot.bottom() - 12, 36, 18), Qt::AlignRight, QStringLiteral("-1.0"));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 4, plot.width(), 22), Qt::AlignCenter, QStringLiteral("Modulation phase"));
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) return;
        selectedPoint = -1;
        const QRectF plot = plotRect();
        for (size_t i = 0; i < points->size(); ++i) {
            if (QLineF(event->position(), toWidget((*points)[i], plot)).length() < 12.0) { selectedPoint = int(i); break; }
        }
        moved = false;
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (selectedPoint < 0 || !(event->buttons() & Qt::LeftButton) || selectedPoint >= int(points->size())) return;
        auto &point = (*points)[size_t(selectedPoint)];
        const QRectF plot = plotRect();
        double x = std::clamp((event->position().x() - plot.left()) / plot.width(), 0.0, 1.0);
        const double y = std::clamp(1.0 - 2.0 * (event->position().y() - plot.top()) / plot.height(), -1.0, 1.0);
        if (selectedPoint == 0) x = 0.0;
        else if (selectedPoint == int(points->size()) - 1) x = 1.0;
        else x = std::clamp(x, (*points)[size_t(selectedPoint - 1)].x + 0.005, (*points)[size_t(selectedPoint + 1)].x - 0.005);
        point.x = x;
        point.y = y;
        if (selectedPoint == 0) points->back().y = y;
        if (selectedPoint == int(points->size()) - 1) points->front().y = y;
        moved = true;
        update();
        if (changed) changed();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) return;
        if (suppressRelease) { suppressRelease = false; selectedPoint = -1; return; }
        if (selectedPoint < 0 && !moved && plotRect().contains(event->position())) {
            const QRectF plot = plotRect();
            CurvePoint point{std::clamp((event->position().x() - plot.left()) / plot.width(), 0.0, 1.0),
                std::clamp(1.0 - 2.0 * (event->position().y() - plot.top()) / plot.height(), -1.0, 1.0)};
            const auto at = std::lower_bound(points->begin(), points->end(), point.x,
                [](const CurvePoint &existing, double x) { return existing.x < x; });
            const bool spacedLeft = at == points->begin() || point.x - (at - 1)->x >= 0.005;
            const bool spacedRight = at == points->end() || at->x - point.x >= 0.005;
            if (spacedLeft && spacedRight) {
                points->insert(at, point);
                update();
                if (changed) changed();
            }
        }
        selectedPoint = -1;
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) return;
        suppressRelease = true;
        const QRectF plot = plotRect();
        for (size_t i = 1; i + 1 < points->size(); ++i) {
            if (QLineF(event->position(), toWidget((*points)[i], plot)).length() < 14.0) {
                points->erase(points->begin() + std::ptrdiff_t(i));
                selectedPoint = -1;
                update();
                if (changed) changed();
                return;
            }
        }
    }

private:
    QRectF plotRect() const { return QRectF(50, 12, width() - 65, height() - 54); }
    static QPointF toWidget(const CurvePoint &point, const QRectF &plot)
    { return QPointF(plot.left() + point.x * plot.width(), plot.top() + (1.0 - point.y) * 0.5 * plot.height()); }

    std::vector<CurvePoint> *points = nullptr;
    int selectedPoint = -1;
    bool moved = false;
    bool blend = false;
    bool suppressRelease = false;
};

class MainWindow final : public QMainWindow {
public:
    MainWindow()
    {
        settings = new QSettings(QStringLiteral("SimpliFX"), QStringLiteral("SimpliFX"));
        theme = themeFromName(settings->value(QStringLiteral("appearance/theme"), themes.first().name).toString());
        setWindowTitle(QStringLiteral("SimpliFX"));
        setWindowIcon(QIcon(QStringLiteral(":/icons/icon.png")));
        if (isPhoneBuild()) {
            resize(420, 820);
            setMinimumSize(320, 480);
            menuBar()->hide();
        } else {
            resize(1320, 820);
            setMinimumSize(980, 660);
        }
        setStyleSheet(appStyle(theme));
        undoStack = new QUndoStack(this);
        makeMenus();
        stack = new QStackedWidget;
        setCentralWidget(stack);
        stack->addWidget(makeHome());
        statusBar()->setStyleSheet(QStringLiteral("QStatusBar{color:#91a097;background:#111714;border-top:1px solid #26312b;padding:4px 8px;}"));
        statusBar()->showMessage(QStringLiteral("Ready · SimpliFX is open source"));
        playbackTimer = new QTimer(this);
        playbackTimer->setInterval(33);
        connect(playbackTimer, &QTimer::timeout, this, [this] { advanceVideoPlayback(); });
        videoFrameWatcher = new QFutureWatcher<QImage>(this);
        connect(videoFrameWatcher, &QFutureWatcher<QImage>::finished, this, [this] {
            if (decodedVideoPath == activeMediaPath && decodedVideoPath == requestedVideoPath
                && decodedVideoTimestampUs == requestedVideoTimestampUs) {
                sourceFrame = videoFrameWatcher->result();
                if (!sourceFrame.isNull()) refreshVideoFrame();
            }
            if (decodedVideoPath != requestedVideoPath || decodedVideoTimestampUs != requestedVideoTimestampUs)
                startVideoFrameDecode();
        });
    }

protected:
    void closeEvent(QCloseEvent *event) override
    {
        if (exporting) {
            QMessageBox::information(this, QStringLiteral("Export in progress"), QStringLiteral("Wait for the video export to finish before closing SimpliFX."));
            event->ignore();
            return;
        }
        if (maybeSave()) {
            settings->setValue(QStringLiteral("layout/docks"), saveState(2));
            event->accept();
        }
        else event->ignore();
    }

private:
    QSettings *settings = nullptr;
    Theme theme;
    QStackedWidget *stack = nullptr;
    QWidget *home = nullptr;
    QWidget *editor = nullptr;
    QString projectName;
    QString projectType;
    QString projectFilePath;
    QStringList compilationEffectPaths;
    bool dirty = false;
    bool exporting = false;
    QLabel *projectTitle = nullptr;
    QUndoStack *undoStack = nullptr;
    QMenu *windowMenu = nullptr;
    QList<QDockWidget *> editorDocks;
    QDockWidget *mediaDock = nullptr;
    QDockWidget *effectsDock = nullptr;
    QDockWidget *timelineDock = nullptr;
    QDockWidget *audioDock = nullptr;

    Theme themeFromName(const QString &name) const
    {
        for (const auto &candidate : themes) if (candidate.name == name) return candidate;
        return themes.first();
    }

    void makeMenus()
    {
        auto *file = menuBar()->addMenu(QStringLiteral("File"));
        file->addAction(QStringLiteral("New effect"), this, [this] { startProject(QStringLiteral("Effect")); });
        file->addAction(QStringLiteral("New effect compilation"), this, [this] { startProject(QStringLiteral("Effect compilation")); });
        file->addAction(QStringLiteral("New IHTX"), this, [this] { startProject(QStringLiteral("IHTX")); });
        file->addSeparator();
        file->addAction(QStringLiteral("Import media…"), this, [this] { importMedia(); });
        file->addAction(QStringLiteral("Open project…"), this, [this] { openProject(); });
        file->addAction(QStringLiteral("Save project"), this, [this] { saveProject(); });
        file->addAction(QStringLiteral("Save project as…"), this, [this] { saveProjectAs(); });
        file->addSeparator();
        file->addAction(QStringLiteral("Settings…"), this, [this] { showSettings(); });
        file->addAction(QStringLiteral("Quit"), this, [this] { close(); });
        auto *edit = menuBar()->addMenu(QStringLiteral("Edit"));
        edit->addAction(undoStack->createUndoAction(this, QStringLiteral("Undo")));
        edit->addAction(undoStack->createRedoAction(this, QStringLiteral("Redo")));
        edit->addSeparator();
        edit->addAction(QStringLiteral("Reset dock layout to factory defaults"), this, [this] { resetDockLayout(); });
        windowMenu = menuBar()->addMenu(QStringLiteral("Window"));
        auto *help = menuBar()->addMenu(QStringLiteral("Help"));
        help->addAction(QStringLiteral("Credits"), this, [this] { showCredits(); });
    }

    QWidget *makeHome()
    {
        home = new QWidget;
        auto *outer = new QVBoxLayout(home);
        outer->setContentsMargins(isPhoneBuild() ? 18 : 64, isPhoneBuild() ? 18 : 28,
            isPhoneBuild() ? 18 : 64, isPhoneBuild() ? 18 : 32);
        outer->setSpacing(0);

        auto *top = new QHBoxLayout;
        auto *brand = label(QStringLiteral("◈  SimpliFX"));
        brand->setStyleSheet(QStringLiteral("font-size:21px;font-weight:800;letter-spacing:-.5px;"));
        auto *open = makeButton(QStringLiteral("Import media  ↗"));
        connect(open, &QPushButton::clicked, this, [this] { importMedia(); });
        top->addWidget(brand);
        top->addStretch();
        auto *settingsButton = makeButton(QStringLiteral("⚙  Settings"));
        connect(settingsButton, &QPushButton::clicked, this, [this] { showSettings(); });
        top->addWidget(settingsButton);
        top->addSpacing(10);
        top->addWidget(open);
        outer->addLayout(top);

        auto *intro = new QVBoxLayout;
        intro->setSpacing(8);
        intro->addSpacing(isPhoneBuild() ? 24 : 56);
        intro->addWidget(label(QStringLiteral("A little more creative freedom"), QStringLiteral("eyebrow")));
        auto *heading = label(QStringLiteral("Make something\nwith a little FX."));
        heading->setStyleSheet(isPhoneBuild()
            ? QStringLiteral("font-size:32px;font-weight:800;line-height:1.1;letter-spacing:-1px;")
            : QStringLiteral("font-size:42px;font-weight:800;line-height:1.1;letter-spacing:-1.4px;"));
        intro->addWidget(heading);
        intro->addWidget(label(QStringLiteral("A simple home for effects, effect compilations, and IHTX projects."), QStringLiteral("muted")));
        outer->addLayout(intro);
        outer->addSpacing(isPhoneBuild() ? 18 : 34);

        QBoxLayout *cards = isPhoneBuild() ? static_cast<QBoxLayout *>(new QVBoxLayout) : static_cast<QBoxLayout *>(new QHBoxLayout);
        cards->setSpacing(14);
        addHomeCard(cards, QStringLiteral("◉"), QStringLiteral("NEW EFFECT"), QStringLiteral("Build a look with video and audio filters."), QStringLiteral("Start editing  →"), [this] { startProject(QStringLiteral("Effect")); }, true);
        addHomeCard(cards, QStringLiteral("▤"), QStringLiteral("EFFECT COMPILATION"), QStringLiteral("Arrange multiple effects into one sequence."), QStringLiteral("Create compilation  →"), [this] { startProject(QStringLiteral("Effect compilation")); });
        addHomeCard(cards, QStringLiteral("▧"), QStringLiteral("IHTX"), QStringLiteral("Repeat an effect across a fixed number of exports."), QStringLiteral("Create IHTX  →"), [this] { startProject(QStringLiteral("IHTX")); });
        outer->addLayout(cards);
        outer->addStretch();

        auto *bottom = new QHBoxLayout;
        bottom->addWidget(label(QStringLiteral("OPEN SOURCE VIDEO TOOLS"), QStringLiteral("eyebrow")));
        bottom->addStretch();
        auto *credits = makeButton(QStringLiteral("Credits"));
        connect(credits, &QPushButton::clicked, this, [this] { showCredits(); });
        bottom->addWidget(credits);
        outer->addLayout(bottom);
        return home;
    }

    void addHomeCard(QBoxLayout *cards, const QString &icon, const QString &eyebrow, const QString &description, const QString &actionText, std::function<void()> action, bool prominent = false)
    {
        auto *card = panel();
        auto *layout = new QVBoxLayout(card);
        layout->setContentsMargins(20, 20, 20, 18);
        layout->setSpacing(12);
        auto *symbol = label(icon);
        symbol->setStyleSheet(QStringLiteral("font-size:24px;color:%1;background:%2;border-radius:10px;padding:10px;max-width:28px;").arg(theme.accent, theme.accentSoft));
        layout->addWidget(symbol, 0, Qt::AlignLeft);
        layout->addSpacing(4);
        layout->addWidget(label(eyebrow, QStringLiteral("eyebrow")));
        auto *desc = label(description, QStringLiteral("muted"));
        desc->setWordWrap(true);
        desc->setMinimumHeight(42);
        layout->addWidget(desc);
        layout->addStretch();
        auto *actionButton = makeButton(actionText, prominent);
        actionButton->setCursor(Qt::PointingHandCursor);
        connect(actionButton, &QPushButton::clicked, this, [action] { action(); });
        layout->addWidget(actionButton);
        cards->addWidget(card, 1);
    }

    void startProject(const QString &type)
    {
        if (editor && dirty && !maybeSave()) return;
        if (type == QStringLiteral("Effect compilation")) {
            configureCompilation();
            return;
        }
        if (type == QStringLiteral("IHTX")) {
            configureIhtx();
            return;
        }
        projectType = type;
        projectName = QStringLiteral("Untitled Effect");
        projectFilePath.clear();
        dirty = true;
        activeMediaPath.clear();
        importedClips.clear();
        filters.clear();
        audioFilters.clear();
        compilationEffectPaths.clear();
        undoStack->clear();
        buildEditor();
        stack->setCurrentWidget(editor);
        statusBar()->showMessage(QStringLiteral("Editing · %1").arg(type));
    }

    bool readEffectFile(const QString &path, std::vector<std::shared_ptr<VideoFilter>> *video,
        std::vector<std::shared_ptr<AudioFilter>> *audio, int *speed = nullptr)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return false;
        QDataStream stream(&file);
        stream.setVersion(QDataStream::Qt_6_0);
        quint32 magic = 0, clipCount = 0;
        quint16 schema = 0;
        QString type, name;
        stream >> magic >> schema >> type >> name;
        if (stream.status() != QDataStream::Ok || magic != 0x53465850 || schema < 1 || schema > 14) return false;
        if (schema >= 2) stream >> clipCount;
        if (clipCount > 10000) return false;
        for (quint32 i = 0; i < clipCount && stream.status() == QDataStream::Ok; ++i) {
            QString source;
            double start = 0.0;
            stream >> source >> start;
        }
        if (schema >= 8 && stream.status() == QDataStream::Ok) {
            quint32 pathCount = 0;
            stream >> pathCount;
            if (pathCount > 1000) return false;
            for (quint32 i = 0; i < pathCount; ++i) { QString effectPath; stream >> effectPath; }
        }
        if (schema >= 3 && stream.status() == QDataStream::Ok) {
            quint32 count = 0;
            stream >> count;
            if (count > 1000) return false;
            for (quint32 i = 0; i < count && stream.status() == QDataStream::Ok; ++i) {
                auto filter = std::make_shared<VideoFilter>();
                stream >> filter->type >> filter->hue >> filter->saturation >> filter->luminance
                    >> filter->blend >> filter->amount >> filter->scaleX >> filter->scaleY >> filter->proportional;
                if (filter->type == QStringLiteral("Channel blend")) filter->type = QStringLiteral("Channel Blend");
                if (schema >= 5) stream >> filter->centerX >> filter->centerY;
                if (schema >= 6) stream >> filter->verticalWaves >> filter->horizontalWaves
                    >> filter->verticalAmplitude >> filter->horizontalAmplitude >> filter->verticalPhase
                    >> filter->horizontalPhase >> filter->angle >> filter->background;
                if (schema >= 7) {
                    quint32 stopCount = 0;
                    stream >> stopCount;
                    if (stopCount < 2 || stopCount > 256) return false;
                    filter->gradient.resize(stopCount);
                    for (GradientStop &stop : filter->gradient) stream >> stop.position >> stop.color;
                }
                if (schema >= 10) stream >> filter->panCropAngle >> filter->cropLeft >> filter->cropRight
                    >> filter->cropTop >> filter->cropBottom >> filter->flipHorizontal >> filter->flipVertical;
                if (schema == 10) skipDuplicatedSchema10CropFields(stream, *filter);
                if (schema >= 12) {
                    stream >> filter->tilesX >> filter->tilesY >> filter->shakeX >> filter->shakeY >> filter->shakeRotate >> filter->shakeZoom
                        >> filter->scrollSpeedX >> filter->scrollSpeedY >> filter->scrollOffsetX >> filter->scrollOffsetY >> filter->channelNormalize;
                    for (auto &row : filter->channelRows) for (double &value : row) stream >> value;
                }
                if (schema >= 13) {
                    stream >> filter->labLightness >> filter->labA >> filter->labB >> filter->invertLuminance >> filter->labDesaturate >> filter->smoothCurves;
                    for (auto &curve : filter->curves) {
                        quint32 pointCount = 0;
                        stream >> pointCount;
                        if (pointCount < 2 || pointCount > 4096) return false;
                        curve.resize(pointCount);
                        for (CurvePoint &point : curve) stream >> point.x >> point.y;
                    }
                }
                video->push_back(filter);
            }
        }
        int legacyPitch = 0;
        if (schema >= 3 && stream.status() == QDataStream::Ok) {
            qint32 storedSpeed = 100;
            stream >> storedSpeed;
            if (speed) *speed = storedSpeed;
            if (schema == 3) stream >> legacyPitch;
        }
        if (schema >= 4 && stream.status() == QDataStream::Ok) {
            quint32 count = 0;
            stream >> count;
            if (count > 1000) return false;
            for (quint32 i = 0; i < count && stream.status() == QDataStream::Ok; ++i) {
                auto filter = std::make_shared<AudioFilter>();
                quint32 pitchCount = 0;
                stream >> filter->type >> pitchCount;
                if (pitchCount == 0 || pitchCount > 128) return false;
                filter->pitches.resize(pitchCount);
                for (double &pitch : filter->pitches) stream >> pitch;
                if (schema >= 6) {
                    qint32 bits = 8, downsample = 1;
                    stream >> bits >> downsample;
                    filter->bits = qBound(1, int(bits), 16);
                    filter->downsample = qBound(1, int(downsample), 64);
                }
                if (schema >= 14) {
                    stream >> filter->vibratoGainDb >> filter->vibratoSemitones >> filter->vibratoFrequency >> filter->vibratoBlend;
                    quint32 pointCount = 0;
                    stream >> pointCount;
                    if (pointCount == 0 || pointCount > 4096) return false;
                    filter->vibratoPoints.resize(pointCount);
                    double lastX = -1.0;
                    for (CurvePoint &point : filter->vibratoPoints) {
                        stream >> point.x >> point.y;
                        if (point.x < 0.0 || point.x > 1.0 || point.y < -1.0 || point.y > 1.0 || point.x <= lastX) return false;
                        lastX = point.x;
                    }
                }
                audio->push_back(filter);
            }
        } else if (legacyPitch != 0) {
            auto filter = std::make_shared<AudioFilter>();
            filter->type = QStringLiteral("Multi Pitch");
            filter->pitches = {legacyPitch / 100.0};
            audio->push_back(filter);
        }
        return stream.status() == QDataStream::Ok;
    }

    void configureIhtx()
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("New IHTX"));
        resizeDialogForPhone(dialog, QSize(520, 310));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("New IHTX"));
        layout->addWidget(label(QStringLiteral("Set up your IHTX export")));
        layout->addWidget(label(QStringLiteral("Choose the source clip, effect and export sequence."), QStringLiteral("muted")));
        QString sourcePath, effectPath;
        auto *form = new QFormLayout;
        auto *length = new QDoubleSpinBox;
        length->setRange(0.01, 3600.0);
        length->setDecimals(6);
        length->setValue(settings->value(QStringLiteral("ihtx/exportLength"), 0.46).toDouble());
        length->setSuffix(QStringLiteral(" sec"));
        auto *count = new QSpinBox;
        count->setRange(1, 10000);
        count->setValue(settings->value(QStringLiteral("ihtx/exportCount"), 10).toInt());
        auto *lengthRow = new QWidget(&dialog);
        auto *lengthLayout = new QHBoxLayout(lengthRow);
        lengthLayout->setContentsMargins(0, 0, 0, 0);
        lengthLayout->addWidget(length, 1);
        auto *useVideoLength = makeButton(QStringLiteral("Use video length"));
        useVideoLength->setMaximumWidth(140);
        lengthLayout->addWidget(useVideoLength);
        form->addRow(QStringLiteral("Export length"), lengthRow);
        form->addRow(QStringLiteral("Export count"), count);
        layout->addLayout(form);
        auto *sourceLabel = label(QStringLiteral("No source selected"), QStringLiteral("muted"));
        auto *effectLabel = label(QStringLiteral("No effect selected"), QStringLiteral("muted"));
        auto *sourceButton = makeButton(QStringLiteral("Upload source…"));
        auto *effectButton = makeButton(QStringLiteral("Upload effect file…"));
        layout->addWidget(sourceButton);
        layout->addWidget(sourceLabel);
        layout->addWidget(effectButton);
        layout->addWidget(effectLabel);
        connect(useVideoLength, &QPushButton::clicked, &dialog, [&] {
            if (sourcePath.isEmpty()) {
                const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose video source"), QString(),
                    QStringLiteral("Video files (*);;All files (*)"), nullptr, fileDialogOptions());
                if (path.isEmpty()) return;
                QString stageError;
                sourcePath = prepareMediaPath(path, &stageError);
                if (sourcePath.isEmpty()) {
                    QMessageBox::warning(&dialog, QStringLiteral("Could not read source"), stageError);
                    return;
                }
                sourceLabel->setText(QFileInfo(sourcePath).fileName());
            }
            QString stageError;
            sourcePath = prepareMediaPath(sourcePath, &stageError);
            if (sourcePath.isEmpty()) {
                QMessageBox::warning(&dialog, QStringLiteral("Could not read source"), stageError);
                return;
            }
            sourceLabel->setText(QFileInfo(sourcePath).fileName());
            const MediaInfo info = MediaEngine::inspect(sourcePath);
            const qint64 durationUs = info.videoDurationUs > 0 ? info.videoDurationUs : info.durationUs;
            if (durationUs <= 0) {
                QMessageBox::warning(&dialog, QStringLiteral("Video duration unavailable"),
                    QStringLiteral("Could not read a video duration from the selected source."));
                return;
            }
            length->setValue(durationUs / 1000000.0);
        });
        connect(sourceButton, &QPushButton::clicked, &dialog, [&] {
            const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose IHTX source"), QString(),
                QStringLiteral("Media files (*);;All files (*)"), nullptr, fileDialogOptions());
            if (path.isEmpty()) return;
            QString stageError;
            sourcePath = prepareMediaPath(path, &stageError);
            if (sourcePath.isEmpty()) QMessageBox::warning(&dialog, QStringLiteral("Could not read source"), stageError);
            else sourceLabel->setText(QFileInfo(sourcePath).fileName());
        });
        connect(effectButton, &QPushButton::clicked, &dialog, [&] {
            const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose effect file"), QString(),
                QStringLiteral("SimpliFX effects (*.ef);;All files (*)"), nullptr, fileDialogOptions());
            if (!path.isEmpty()) { effectPath = path; effectLabel->setText(path); }
        });
        auto *actions = new QHBoxLayout;
        auto *view = makeButton(QStringLiteral("View in editor"));
        auto *exportButton = makeButton(QStringLiteral("Export"), true);
        auto *cancel = makeButton(QStringLiteral("Cancel"));
        actions->addWidget(view);
        actions->addWidget(exportButton);
        actions->addStretch();
        actions->addWidget(cancel);
        layout->addLayout(actions);
        QString selectedAction;
        connect(view, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("view"); dialog.accept(); });
        connect(exportButton, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("export"); dialog.accept(); });
        connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted) return;
        settings->setValue(QStringLiteral("ihtx/exportLength"), length->value());
        settings->setValue(QStringLiteral("ihtx/exportCount"), count->value());
        if (sourcePath.isEmpty() || effectPath.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("IHTX needs files"), QStringLiteral("Choose both a source clip and an effect file."));
            return;
        }
        std::vector<std::shared_ptr<VideoFilter>> loadedVideo;
        std::vector<std::shared_ptr<AudioFilter>> loadedAudio;
        if (!readEffectFile(effectPath, &loadedVideo, &loadedAudio)) {
            QMessageBox::warning(this, QStringLiteral("Could not read effect"), QStringLiteral("The selected file is not a readable SimpliFX effect project."));
            return;
        }
        prepareEffectProject(QStringLiteral("IHTX"), sourcePath, {effectPath}, std::move(loadedVideo), std::move(loadedAudio), selectedAction == QStringLiteral("export"));
    }

    void configureExistingIhtx(const QString &initialSource, const std::vector<std::shared_ptr<VideoFilter>> &video,
        const std::vector<std::shared_ptr<AudioFilter>> &audio)
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Update IHTX source"));
        resizeDialogForPhone(dialog, QSize(480, 210));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("Update IHTX source"));
        layout->addWidget(label(QStringLiteral("Replace the source for this IHTX")));
        QString sourcePath = initialSource;
        auto *sourceLabel = label(sourcePath.isEmpty() ? QStringLiteral("No source selected") : sourcePath, QStringLiteral("muted"));
        auto *sourceButton = makeButton(QStringLiteral("Upload replacement source…"));
        layout->addWidget(sourceButton);
        layout->addWidget(sourceLabel);
        connect(sourceButton, &QPushButton::clicked, &dialog, [&] {
            const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose replacement source"), QString(),
                QStringLiteral("Media files (*);;All files (*)"), nullptr, fileDialogOptions());
            if (path.isEmpty()) return;
            QString stageError;
            sourcePath = prepareMediaPath(path, &stageError);
            if (sourcePath.isEmpty()) QMessageBox::warning(&dialog, QStringLiteral("Could not read source"), stageError);
            else sourceLabel->setText(QFileInfo(sourcePath).fileName());
        });
        auto *actions = new QHBoxLayout;
        auto *view = makeButton(QStringLiteral("View in editor"));
        auto *exportButton = makeButton(QStringLiteral("Export"), true);
        auto *cancel = makeButton(QStringLiteral("Cancel"));
        actions->addWidget(view); actions->addWidget(exportButton); actions->addStretch(); actions->addWidget(cancel);
        layout->addLayout(actions);
        QString selectedAction;
        connect(view, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("view"); dialog.accept(); });
        connect(exportButton, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("export"); dialog.accept(); });
        connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted || sourcePath.isEmpty()) return;
        prepareEffectProject(QStringLiteral("IHTX"), sourcePath, {}, video, audio, selectedAction == QStringLiteral("export"));
    }

    void configureCompilation(const QStringList &initialEffects = {}, const QString &initialSource = {},
        const std::vector<std::shared_ptr<VideoFilter>> &baseVideo = {}, const std::vector<std::shared_ptr<AudioFilter>> &baseAudio = {})
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Effect compilation"));
        resizeDialogForPhone(dialog, QSize(620, 440));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("Effect compilation"));
        layout->addWidget(label(QStringLiteral("Arrange effect projects in render order")));
        auto *list = new QListWidget(&dialog);
        QStringList paths = initialEffects;
        const bool hasInitialEffectList = !initialEffects.isEmpty();
        for (const QString &path : paths) list->addItem(path);
        layout->addWidget(list, 1);
        auto *controls = new QHBoxLayout;
        auto *add = makeButton(QStringLiteral("＋ Add effect files"));
        auto *remove = makeButton(QStringLiteral("Remove"));
        auto *up = makeButton(QStringLiteral("Move up"));
        auto *down = makeButton(QStringLiteral("Move down"));
        controls->addWidget(add); controls->addWidget(remove); controls->addWidget(up); controls->addWidget(down);
        layout->addLayout(controls);
        QString sourcePath = initialSource;
        auto *sourceLabel = label(sourcePath.isEmpty() ? QStringLiteral("No source selected") : sourcePath, QStringLiteral("muted"));
        auto *source = makeButton(QStringLiteral("Upload/replace source…"));
        layout->addWidget(source);
        layout->addWidget(sourceLabel);
        connect(add, &QPushButton::clicked, &dialog, [&] {
            const QStringList files = QFileDialog::getOpenFileNames(&dialog, QStringLiteral("Add effect projects"), QString(),
                QStringLiteral("SimpliFX effect projects (*.ef *.efcomp);;All files (*)"), nullptr, fileDialogOptions());
            for (const QString &path : files) { paths << path; list->addItem(path); }
        });
        connect(remove, &QPushButton::clicked, &dialog, [&] {
            const int row = list->currentRow();
            if (row < 0) return;
            delete list->takeItem(row);
            paths.removeAt(row);
        });
        auto moveSelected = [&](int delta) {
            const int row = list->currentRow(), target = row + delta;
            if (row < 0 || target < 0 || target >= list->count()) return;
            paths.swapItemsAt(row, target);
            QListWidgetItem *item = list->takeItem(row);
            list->insertItem(target, item);
            list->setCurrentRow(target);
        };
        connect(up, &QPushButton::clicked, &dialog, [&] { moveSelected(-1); });
        connect(down, &QPushButton::clicked, &dialog, [&] { moveSelected(1); });
        connect(source, &QPushButton::clicked, &dialog, [&] {
            const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose compilation source"), QString(),
                QStringLiteral("Media files (*);;All files (*)"), nullptr, fileDialogOptions());
            if (path.isEmpty()) return;
            QString stageError;
            sourcePath = prepareMediaPath(path, &stageError);
            if (sourcePath.isEmpty()) QMessageBox::warning(&dialog, QStringLiteral("Could not read source"), stageError);
            else sourceLabel->setText(QFileInfo(sourcePath).fileName());
        });
        auto *actions = new QHBoxLayout;
        auto *save = makeButton(QStringLiteral("Save compilation"));
        auto *view = makeButton(QStringLiteral("View in editor"));
        auto *exportButton = makeButton(QStringLiteral("Export"), true);
        auto *cancel = makeButton(QStringLiteral("Cancel"));
        actions->addWidget(save); actions->addWidget(view); actions->addWidget(exportButton); actions->addStretch(); actions->addWidget(cancel);
        layout->addLayout(actions);
        QString selectedAction;
        connect(save, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("save"); dialog.accept(); });
        connect(view, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("view"); dialog.accept(); });
        connect(exportButton, &QPushButton::clicked, &dialog, [&] { selectedAction = QStringLiteral("export"); dialog.accept(); });
        connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted) return;
        if (sourcePath.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("Source required"), QStringLiteral("Choose a source clip before saving, previewing, or exporting the compilation."));
            return;
        }
        std::vector<std::shared_ptr<VideoFilter>> loadedVideo = hasInitialEffectList ? std::vector<std::shared_ptr<VideoFilter>>{} : baseVideo;
        std::vector<std::shared_ptr<AudioFilter>> loadedAudio = hasInitialEffectList ? std::vector<std::shared_ptr<AudioFilter>>{} : baseAudio;
        for (const QString &path : paths) {
            std::vector<std::shared_ptr<VideoFilter>> effectVideo;
            std::vector<std::shared_ptr<AudioFilter>> effectAudio;
            if (!readEffectFile(path, &effectVideo, &effectAudio)) {
                QMessageBox::warning(this, QStringLiteral("Could not read effect"), QStringLiteral("Could not read %1 as a SimpliFX effect project.").arg(QFileInfo(path).fileName()));
                return;
            }
            loadedVideo.insert(loadedVideo.end(), effectVideo.begin(), effectVideo.end());
            loadedAudio.insert(loadedAudio.end(), effectAudio.begin(), effectAudio.end());
        }
        if (selectedAction == QStringLiteral("save")) {
            const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Save effect compilation"), QStringLiteral("Untitled Compilation.efcomp"),
                QStringLiteral("Effect compilations (*.efcomp);;All files (*)"), nullptr, fileDialogOptions());
            if (path.isEmpty()) return;
            prepareEffectProject(QStringLiteral("Effect compilation"), sourcePath, paths, std::move(loadedVideo), std::move(loadedAudio), false);
            projectFilePath = path;
            if (!QFileInfo(path).suffix().isEmpty()) projectName = QFileInfo(path).completeBaseName();
            if (projectTitle) projectTitle->setText(projectName);
            saveProject();
        } else {
            prepareEffectProject(QStringLiteral("Effect compilation"), sourcePath, paths, std::move(loadedVideo), std::move(loadedAudio), selectedAction == QStringLiteral("export"));
        }
    }

    void prepareEffectProject(const QString &type, const QString &sourcePath, const QStringList &effectPaths,
        std::vector<std::shared_ptr<VideoFilter>> video, std::vector<std::shared_ptr<AudioFilter>> audio, bool doExport)
    {
        QString stageError;
        const QString usableSourcePath = prepareMediaPath(sourcePath, &stageError);
        if (usableSourcePath.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("Could not read source"), stageError.isEmpty()
                ? QStringLiteral("Could not open the selected source media.") : stageError);
            return;
        }
        const MediaInfo info = MediaEngine::inspect(usableSourcePath);
        if (!info.hasVideo && !info.hasAudio) {
            QMessageBox::warning(this, QStringLiteral("Invalid source"),
                QStringLiteral("FFmpeg could not find an audio or video stream in the copied source:\n%1\n\nTry importing the file through the Media bin first.")
                    .arg(QFileInfo(usableSourcePath).fileName()));
            return;
        }
        if (type == QStringLiteral("Effect compilation") && !effectPaths.isEmpty()) {
            std::vector<std::shared_ptr<VideoFilter>> firstVideo;
            std::vector<std::shared_ptr<AudioFilter>> firstAudio;
            if (readEffectFile(effectPaths.front(), &firstVideo, &firstAudio)) {
                video = std::move(firstVideo);
                audio = std::move(firstAudio);
            }
        }
        projectType = type;
        projectName = type == QStringLiteral("IHTX") ? QStringLiteral("Untitled IHTX") : QStringLiteral("Untitled Compilation");
        projectFilePath.clear();
        compilationEffectPaths = type == QStringLiteral("Effect compilation") ? effectPaths : QStringList{};
        importedClips = {{usableSourcePath, info, 0.0}};
        filters = std::move(video);
        audioFilters = std::move(audio);
        dirty = true;
        undoStack->clear();
        buildEditor();
        stack->setCurrentWidget(editor);
        selectMedia(usableSourcePath);
        if (doExport) exportVideo();
    }

    void buildEditor()
    {
        undoStack->clear();
        destroyEditorDocks();
        if (editor) {
            stack->removeWidget(editor);
            delete editor;
        }
        editor = new QWidget;
        if (isPhoneBuild()) {
            editor->setStyleSheet(QStringLiteral("QPushButton{min-height:40px;padding:6px 10px;} QComboBox,QSpinBox,QDoubleSpinBox{min-height:36px;} QCheckBox{min-height:36px;}"));
        }
        auto *root = new QVBoxLayout(editor);
        root->setContentsMargins(isPhoneBuild() ? 6 : 14, isPhoneBuild() ? 6 : 12,
            isPhoneBuild() ? 6 : 14, isPhoneBuild() ? 6 : 12);
        root->setSpacing(isPhoneBuild() ? 6 : 10);

        auto *toolbar = new QHBoxLayout;
        auto *back = makeButton(QStringLiteral("←  Home"));
        back->setObjectName(QStringLiteral("quiet"));
        connect(back, &QPushButton::clicked, this, [this] {
            if (exporting) {
                QMessageBox::information(this, QStringLiteral("Export in progress"), QStringLiteral("Wait for the video export to finish before leaving the editor."));
                return;
            }
            if (maybeSave()) {
                hideEditorDocks();
                stack->setCurrentWidget(home);
            }
        });
        toolbar->addWidget(back);
        projectTitle = label(projectName);
        projectTitle->setStyleSheet(QStringLiteral("font-weight:700;"));
        projectTitle->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(projectTitle, &QWidget::customContextMenuRequested, this, [this](const QPoint &point) {
            QMenu menu(projectTitle);
            QAction *rename = menu.addAction(QStringLiteral("Rename project…"));
            if (menu.exec(projectTitle->mapToGlobal(point)) != rename) return;
            bool accepted = false;
            const QString name = QInputDialog::getText(this, QStringLiteral("Rename project"), QStringLiteral("Project name"),
                QLineEdit::Normal, projectName, &accepted).trimmed();
            if (accepted && !name.isEmpty() && name != projectName) {
                projectName = name;
                projectTitle->setText(projectName);
                dirty = true;
            }
        });
        toolbar->addWidget(projectTitle);
        if (!isPhoneBuild()) {
            toolbar->addWidget(label(QStringLiteral("·  %1").arg(projectType), QStringLiteral("muted")));
        }
        toolbar->addStretch();
        if (isPhoneBuild()) {
            auto *menuButton = makeButton(QStringLiteral("⋯"));
            menuButton->setMinimumSize(48, 44);
            connect(menuButton, &QPushButton::clicked, this, [this, menuButton] {
                QMenu menu(menuButton);
                menu.addAction(QStringLiteral("Import media"), this, [this] { importMedia(); });
                menu.addAction(QStringLiteral("Save project"), this, [this] { saveProject(); });
                menu.addAction(QStringLiteral("Export video"), this, [this] { exportVideo(); });
                menu.addSeparator();
                menu.addAction(QStringLiteral("Settings"), this, [this] { showSettings(); });
                menu.addAction(QStringLiteral("Home"), this, [this] {
                    if (!exporting && maybeSave()) stack->setCurrentWidget(home);
                });
                menu.exec(menuButton->mapToGlobal(QPoint(0, menuButton->height())));
            });
            toolbar->addWidget(menuButton);
        }
        auto *save = makeButton(QStringLiteral("Save project"));
        connect(save, &QPushButton::clicked, this, [this] { saveProject(); });
        if (!isPhoneBuild()) toolbar->addWidget(save);
        exportButton = makeButton(QStringLiteral("Export video"), true);
        connect(exportButton, &QPushButton::clicked, this, [this] { exportVideo(); });
        if (!isPhoneBuild()) toolbar->addWidget(exportButton);
        if (isPhoneBuild()) {
            for (QPushButton *button : {back, save, exportButton}) button->setMinimumHeight(44);
        }
        root->addLayout(toolbar);
        if (isPhoneBuild()) {
            auto *quickActions = new QHBoxLayout;
            save->setText(QStringLiteral("Save effect"));
            save->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            exportButton->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
            quickActions->addWidget(save, 1);
            quickActions->addWidget(exportButton, 1);
            root->addLayout(quickActions);
        }

        auto *bin = panel();
        if (!isPhoneBuild()) bin->setMinimumWidth(190);
        auto *binLayout = new QVBoxLayout(bin);
        binLayout->setContentsMargins(13, 13, 13, 13);
        binLayout->addWidget(label(QStringLiteral("MEDIA"), QStringLiteral("eyebrow")));
        binLayout->addWidget(label(QStringLiteral("Your files")));
        mediaList = new QVBoxLayout;
        mediaList->setSpacing(7);
        mediaEmptyHint = nullptr;
        if (importedClips.empty()) {
            mediaEmptyHint = label(QStringLiteral("Import a video or audio file to get started."), QStringLiteral("muted"));
            mediaEmptyHint->setWordWrap(true);
            mediaList->addWidget(mediaEmptyHint);
        } else {
            for (const ImportedClip &clip : importedClips) {
                auto *item = new QPushButton(QStringLiteral("▸  %1  ·  %2").arg(QFileInfo(clip.path).fileName(), formatMediaInfo(clip.info)));
                item->setToolTip(clip.path);
                item->setStyleSheet(QStringLiteral("text-align:left;background:#202923;border:1px solid #303c35;padding:9px;border-radius:6px;"));
                connect(item, &QPushButton::clicked, this, [this, path = clip.path] { selectMedia(path); });
                mediaList->addWidget(item);
            }
        }
        binLayout->addLayout(mediaList);
        binLayout->addStretch();
        auto *addMedia = makeButton(QStringLiteral("＋  Add media"));
        connect(addMedia, &QPushButton::clicked, this, [this] { importMedia(); });
        binLayout->addWidget(addMedia);
        if (!isPhoneBuild()) mediaDock = createDock(QStringLiteral("Media bin"), QStringLiteral("mediaDock"), bin, Qt::LeftDockWidgetArea);

        auto *canvas = panel(QStringLiteral("softPanel"));
        canvas->setMinimumHeight(isPhoneBuild() ? 190 : 285);
        auto *canvasLayout = new QVBoxLayout(canvas);
        canvasLayout->setContentsMargins(18, 16, 18, 16);
        auto *canvasHeader = new QHBoxLayout;
        canvasHeader->addWidget(label(QStringLiteral("WORKSPACE"), QStringLiteral("eyebrow")));
        canvasHeader->addStretch();
        playVideoButton = makeButton(QStringLiteral("▶"));
        playVideoButton->setMaximumWidth(48);
        connect(playVideoButton, &QPushButton::clicked, this, [this] { toggleVideoPlayback(); });
        canvasHeader->addWidget(playVideoButton);
        scrubber = new QSlider(Qt::Horizontal);
        scrubber->setRange(0, 10000);
        if (!isPhoneBuild()) scrubber->setMinimumWidth(110);
        connect(scrubber, &QSlider::valueChanged, this, [this](int value) {
            if (activeMediaPath.isEmpty()) return;
            const MediaInfo info = MediaEngine::inspect(activeMediaPath);
            const qint64 timelineDuration = qRound64(info.durationUs / videoPlaybackRate());
            selectMediaAt(activeMediaPath, qRound64(timelineDuration * value / 10000.0));
        });
        canvasHeader->addWidget(scrubber, 1);
        timeLabel = label(QStringLiteral("00:00.0"), QStringLiteral("muted"));
        canvasHeader->addWidget(timeLabel);
        auto *resolution = new QComboBox;
        resolution->addItems({QStringLiteral("Fit"), QStringLiteral("50%"), QStringLiteral("100%")});
        resolution->setMaximumWidth(95);
        canvasHeader->addWidget(resolution);
        canvasLayout->addLayout(canvasHeader);
        canvasLayout->addStretch();
        videoCanvas = label(QStringLiteral("◈\n\nImport a video to decode its first frame"), QStringLiteral("muted"));
        videoCanvas->setAlignment(Qt::AlignCenter);
        videoCanvas->setMinimumSize(isPhoneBuild() ? QSize(280, 150) : QSize(360, 210));
        videoCanvas->setStyleSheet(QStringLiteral("font-size:15px;background:#0d120f;border:1px solid #27312c;border-radius:8px;color:#87968d;"));
        canvasLayout->addWidget(videoCanvas, 1);
        canvasLayout->addStretch();

        auto *inspector = panel();
        if (!isPhoneBuild()) inspector->setMinimumWidth(220);
        inspector->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
        auto *inspectorLayout = new QVBoxLayout(inspector);
        inspectorLayout->setContentsMargins(13, 13, 13, 13);
        inspectorLayout->addWidget(label(QStringLiteral("EFFECTS"), QStringLiteral("eyebrow")));
        inspectorLayout->addWidget(label(QStringLiteral("Filter stack")));
        auto *addEffect = makeButton(QStringLiteral("＋  Add filter"), true);
        connect(addEffect, &QPushButton::clicked, this, [this] { addFilter(); });
        inspectorLayout->addWidget(addEffect);
        auto *filterScroll = new QScrollArea;
        filterScroll->setWidgetResizable(true);
        filterScroll->setFrameShape(QFrame::NoFrame);
        filterScroll->setMinimumHeight(0);
        filterScroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        if (isPhoneBuild()) QScroller::grabGesture(filterScroll->viewport(), QScroller::TouchGesture);
        auto *filterContainer = new QWidget;
        effectList = new QVBoxLayout(filterContainer);
        effectList->setContentsMargins(0, 4, 2, 4);
        effectList->setSpacing(8);
        for (const auto &filter : filters) addFilterPanel(filter);
        filterScroll->setWidget(filterContainer);
        inspectorLayout->addWidget(filterScroll, 1);
        auto *note = label(QStringLiteral("Filters are applied in order. Drag to rearrange."), QStringLiteral("muted"));
        note->setWordWrap(true);
        inspectorLayout->addWidget(note);
        if (!isPhoneBuild()) effectsDock = createDock(QStringLiteral("Video effects"), QStringLiteral("effectsDock"), inspector, Qt::RightDockWidgetArea);

        auto *lower = panel();
        auto *lowerLayout = new QVBoxLayout(lower);
        lowerLayout->setContentsMargins(13, 10, 13, 12);
        lowerLayout->setSpacing(9);
        auto *timelineHeading = new QHBoxLayout;
        timelineHeading->addWidget(label(QStringLiteral("TIMELINE"), QStringLiteral("eyebrow")));
        timelineHeading->addStretch();
        timelineHeading->addWidget(makeButton(QStringLiteral("−")));
        timelineHeading->addWidget(makeButton(QStringLiteral("＋")));
        lowerLayout->addLayout(timelineHeading);
        timeline = new TimelineWidget(theme);
        timeline->setMinimumHeight(160);
        timeline->clipActivated = [this](const QString &path, qint64 timeUs) { selectMediaAt(path, timeUs); };
        timeline->clipMoved = [this](const QString &path, double start) {
            auto it = std::find_if(importedClips.begin(), importedClips.end(), [&path](const ImportedClip &clip) { return clip.path == path; });
            if (it != importedClips.end()) it->start = start;
            dirty = true;
        };
        for (ImportedClip &clip : importedClips) clip.start = timeline->addClip(clip);
        timeline->setSelectedPath(activeMediaPath);
        auto *timelineScroll = new QScrollArea;
        timelineScroll->setWidgetResizable(false);
        timelineScroll->setFrameShape(QFrame::NoFrame);
        timelineScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        timelineScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        if (isPhoneBuild()) QScroller::grabGesture(timelineScroll->viewport(), QScroller::TouchGesture);
        timelineScroll->setWidget(timeline);
        lowerLayout->addWidget(timelineScroll);

        auto *audioPanel = panel();
        auto *audioLayout = new QVBoxLayout(audioPanel);
        audioLayout->setContentsMargins(13, 9, 13, 10);
        auto *audioHeader = new QHBoxLayout;
        audioHeader->addWidget(label(QStringLiteral("AUDIO EFFECTS"), QStringLiteral("eyebrow")));
        audioHeader->addStretch();
        auto *addAudioEffect = makeButton(QStringLiteral("＋  Add audio effect"), true);
        connect(addAudioEffect, &QPushButton::clicked, this, [this] { addAudioFilter(); });
        audioHeader->addWidget(addAudioEffect);
        audioLayout->addLayout(audioHeader);
        auto *audioControls = new QHBoxLayout;
        audioControls->addWidget(label(QStringLiteral("Speed"), QStringLiteral("muted")));
        speedControl = new QSlider(Qt::Horizontal);
        speedControl->setRange(25, 400);
        speedControl->setValue(100);
        auto *speedValue = new QDoubleSpinBox;
        speedValue->setRange(0.25, 4.0);
        speedValue->setDecimals(2);
        speedValue->setSingleStep(0.01);
        speedValue->setValue(1.0);
        speedValue->setSuffix(QStringLiteral("×"));
        speedValue->setMaximumWidth(92);
        audioControls->addWidget(speedControl, 1);
        audioControls->addWidget(speedValue);
        connect(speedControl, &QSlider::valueChanged, this, [this, speedValue](int value) {
            const QSignalBlocker blocker(speedValue);
            speedValue->setValue(value / 100.0);
            dirty = true;
        });
        connect(speedValue, &QDoubleSpinBox::valueChanged, this, [this](double value) { speedControl->setValue(qRound(value * 100)); });
        audioLayout->addLayout(audioControls);
        auto *audioScroll = new QScrollArea;
        audioScroll->setWidgetResizable(true);
        audioScroll->setFrameShape(QFrame::NoFrame);
        audioScroll->setMinimumHeight(0);
        if (isPhoneBuild()) QScroller::grabGesture(audioScroll->viewport(), QScroller::TouchGesture);
        auto *audioContainer = new QWidget;
        audioEffectList = new QVBoxLayout(audioContainer);
        audioEffectList->setContentsMargins(0, 2, 2, 2);
        audioEffectList->setSpacing(6);
        for (const auto &filter : audioFilters) addAudioFilterPanel(filter);
        audioScroll->setWidget(audioContainer);
        audioLayout->addWidget(audioScroll, 1);
        audioPlayButton = makeButton(QStringLiteral("▶  Play processed audio"));
        connect(audioPlayButton, &QPushButton::clicked, this, [this] { playProcessedAudio(); });
        audioLayout->addWidget(audioPlayButton);
        if (!isPhoneBuild()) audioDock = createDock(QStringLiteral("Audio effects"), QStringLiteral("audioDock"), audioPanel, Qt::RightDockWidgetArea);
        stack->addWidget(editor);
        stack->setCurrentWidget(editor);
        if (isPhoneBuild()) {
            auto *tabs = new QTabWidget;
            tabs->setDocumentMode(true);
            tabs->setMovable(false);
            tabs->addTab(canvas, QStringLiteral("Preview"));
            tabs->addTab(bin, QStringLiteral("Media"));
            tabs->addTab(inspector, QStringLiteral("Video FX"));
            tabs->addTab(lower, QStringLiteral("Timeline"));
            tabs->addTab(audioPanel, QStringLiteral("Audio"));
            tabs->setStyleSheet(QStringLiteral("QTabBar::tab{min-height:38px;padding:5px 8px;} QSlider::groove:horizontal{min-height:7px;} QSlider::handle:horizontal{width:22px;height:22px;margin:-8px 0;}"));
            root->addWidget(tabs, 1);
        } else {
            root->addWidget(canvas, 1);
            timelineDock = createDock(QStringLiteral("Timeline"), QStringLiteral("timelineDock"), lower, Qt::BottomDockWidgetArea);
            splitDockWidget(effectsDock, audioDock, Qt::Vertical);
            resizeDocks({mediaDock, effectsDock}, {230, 330}, Qt::Horizontal);
            resizeDocks({effectsDock, audioDock}, {430, 240}, Qt::Vertical);
            resizeDocks({timelineDock}, {210}, Qt::Vertical);
            const QByteArray savedLayout = settings->value(QStringLiteral("layout/docks")).toByteArray();
            if (!savedLayout.isEmpty()) restoreState(savedLayout, 2);
            showEditorDocks();
        }
    }

    QDockWidget *createDock(const QString &title, const QString &objectName, QWidget *content, Qt::DockWidgetArea area)
    {
        auto *dock = new QDockWidget(title, this);
        dock->setObjectName(objectName);
        dock->setAllowedAreas(Qt::AllDockWidgetAreas);
        dock->setFeatures(QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetFloatable);
        dock->setWidget(content);
        addDockWidget(area, dock);
        editorDocks.push_back(dock);
        if (windowMenu) windowMenu->addAction(dock->toggleViewAction());
        return dock;
    }

    void destroyEditorDocks()
    {
        if (windowMenu) windowMenu->clear();
        for (QDockWidget *dock : editorDocks) {
            removeDockWidget(dock);
            delete dock;
        }
        editorDocks.clear();
        mediaDock = effectsDock = timelineDock = audioDock = nullptr;
    }

    void showEditorDocks()
    {
        for (QDockWidget *dock : editorDocks) dock->show();
    }

    void hideEditorDocks()
    {
        for (QDockWidget *dock : editorDocks) dock->hide();
    }

    void resetDockLayout()
    {
        if (!mediaDock || !effectsDock || !timelineDock || !audioDock) {
            QMessageBox::information(this, QStringLiteral("Dock layout"), QStringLiteral("Open an editor project first to reset its dock layout."));
            return;
        }
        settings->remove(QStringLiteral("layout/docks"));
        addDockWidget(Qt::LeftDockWidgetArea, mediaDock);
        addDockWidget(Qt::RightDockWidgetArea, effectsDock);
        addDockWidget(Qt::BottomDockWidgetArea, timelineDock);
        addDockWidget(Qt::RightDockWidgetArea, audioDock);
        splitDockWidget(effectsDock, audioDock, Qt::Vertical);
        resizeDocks({mediaDock, effectsDock}, {230, 330}, Qt::Horizontal);
        resizeDocks({effectsDock, audioDock}, {430, 240}, Qt::Vertical);
        resizeDocks({timelineDock}, {210}, Qt::Vertical);
        if (stack->currentWidget() == editor) showEditorDocks();
    }

    void importMedia()
    {
        QStringList files;
        if (isPhoneBuild()) {
            const QList<QUrl> urls = QFileDialog::getOpenFileUrls(this, QStringLiteral("Import media"), QUrl(),
                QStringLiteral("Media files (*);;All files (*)"), nullptr, fileDialogOptions());
            for (const QUrl &url : urls)
                files << (url.isLocalFile() ? url.toLocalFile() : url.toString(QUrl::FullyEncoded));
        } else {
            files = QFileDialog::getOpenFileNames(this, QStringLiteral("Import media"), QString(),
                QStringLiteral("Media files (*);;All files (*)"), nullptr, fileDialogOptions());
        }
        if (files.isEmpty()) return;
        importMediaFiles(files);
    }

    void importMediaFiles(const QStringList &files)
    {
        if (files.isEmpty()) return;
        if (!editor) {
            projectType = QStringLiteral("Effect");
            projectName = QStringLiteral("Untitled Effect");
            buildEditor();
        }
        int importedCount = 0;
        QStringList rejected;
        for (const QString &selectedPath : files) {
            QString copyError;
            const QString path = prepareMediaPath(selectedPath, &copyError);
            if (path.isEmpty()) {
                rejected << QStringLiteral("%1: %2").arg(QFileInfo(selectedPath).fileName(), copyError);
                continue;
            }
            const auto duplicate = std::find_if(importedClips.cbegin(), importedClips.cend(), [&path](const ImportedClip &clip) { return clip.path == path; });
            if (duplicate != importedClips.cend()) continue;
            const MediaInfo info = MediaEngine::inspect(path);
            if (!info.hasVideo && !info.hasAudio) {
                rejected << QStringLiteral("%1: FFmpeg found no audio or video stream").arg(QFileInfo(path).fileName());
                continue;
            }
            ImportedClip clip{path, info};
            clip.start = timeline->addClip(clip);
            importedClips.push_back(clip);
            if (mediaEmptyHint) {
                mediaEmptyHint->deleteLater();
                mediaEmptyHint = nullptr;
            }
            auto *item = new QPushButton(QStringLiteral("▸  %1").arg(QFileInfo(path).fileName()));
            item->setToolTip(path);
            item->setStyleSheet(QStringLiteral("text-align:left;background:#202923;border:1px solid #303c35;padding:9px;border-radius:6px;"));
            connect(item, &QPushButton::clicked, this, [this, path] { selectMedia(path); });
            mediaList->addWidget(item);
            item->setText(QStringLiteral("▸  %1  ·  %2").arg(QFileInfo(path).fileName(), formatMediaInfo(info)));
            ++importedCount;
            if (activeMediaPath.isEmpty()) selectMedia(path);
        }
        stack->setCurrentWidget(editor);
        if (!rejected.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("Some files could not be imported"),
                rejected.join(QStringLiteral("\n")));
        }
        statusBar()->showMessage(importedCount > 0
            ? QStringLiteral("Imported %1 file(s) to the timeline").arg(importedCount)
            : QStringLiteral("No new media was added"));
        if (importedCount > 0) dirty = true;
    }

    QString formatMediaInfo(const MediaInfo &info) const
    {
        QStringList parts;
        if (info.hasVideo) parts << QStringLiteral("%1×%2").arg(info.width).arg(info.height);
        if (info.hasAudio) parts << QStringLiteral("%1 kHz audio").arg(info.audioSampleRate / 1000.0, 0, 'f', 1);
        if (info.durationUs > 0) {
            const qint64 seconds = info.durationUs / 1000000;
            parts << QStringLiteral("%1:%2").arg(seconds / 60, 2, 10, QLatin1Char('0')).arg(seconds % 60, 2, 10, QLatin1Char('0'));
        }
        if (parts.isEmpty()) return QStringLiteral("Unreadable media");
        return parts.join(QStringLiteral(" · "));
    }

    void selectMedia(const QString &path)
    {
        selectMediaAt(path, 0);
    }

    void selectMediaAt(const QString &path, qint64 timestampUs)
    {
        if ((!playbackTimer || !playbackTimer->isActive()) && audioSink && audioSink->state() == QAudio::ActiveState) audioSink->stop();
        if (audioPlayButton && (!playbackTimer || !playbackTimer->isActive())) audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
        const bool mediaChanged = activeMediaPath != path;
        if (mediaChanged) {
            activeMediaInfo = MediaEngine::inspect(path);
            if (audioPreparing) { ++audioPreparationRequestId; audioPreparing = false; }
        }
        activeMediaPath = path;
        currentTimeUs = std::max<qint64>(0, timestampUs);
        if (timeline) timeline->setSelectedPath(path);
        const MediaInfo &info = activeMediaInfo;
        if (info.hasVideo) {
            requestVideoFrame(path, qRound64(currentTimeUs * videoPlaybackRate()));
        } else {
            sourceFrame = {};
            videoCanvas->setPixmap(QPixmap());
            videoCanvas->setText(info.hasAudio ? QStringLiteral("Audio source\n\n%1").arg(QFileInfo(path).fileName()) : QStringLiteral("No video or audio stream found"));
        }
        if (scrubber && info.durationUs > 0) {
            const qint64 timelineDuration = qRound64(info.durationUs / videoPlaybackRate());
            const QSignalBlocker blocker(scrubber);
            scrubber->setValue(timelineDuration > 0 ? qBound(0, qRound64(currentTimeUs * 10000.0 / timelineDuration), 10000) : 0);
        }
        if (timeLabel) timeLabel->setText(formatTime(currentTimeUs));
        if (mediaChanged) statusBar()->showMessage(QStringLiteral("Loaded source · %1 · %2").arg(QFileInfo(path).fileName(), formatMediaInfo(info)));
    }

    QString formatTime(qint64 timeUs) const
    {
        const qint64 tenths = std::max<qint64>(0, timeUs / 100000);
        return QStringLiteral("%1:%2.%3").arg(tenths / 600, 2, 10, QLatin1Char('0'))
            .arg((tenths / 10) % 60, 2, 10, QLatin1Char('0')).arg(tenths % 10);
    }

    void toggleVideoPlayback()
    {
        if (activeMediaPath.isEmpty()) return;
        if (playbackTimer->isActive()) {
            playbackTimer->stop();
            playVideoButton->setText(QStringLiteral("▶"));
            if (audioSink && audioSink->state() == QAudio::ActiveState) audioSink->stop();
            if (audioPreparing) { ++audioPreparationRequestId; audioPreparing = false; }
        } else {
            playbackTimer->start();
            playVideoButton->setText(QStringLiteral("❚❚"));
            if (MediaEngine::inspect(activeMediaPath).hasAudio && (!audioSink || audioSink->state() != QAudio::ActiveState)) playProcessedAudio();
        }
    }

    void advanceVideoPlayback()
    {
        if (activeMediaPath.isEmpty()) { playbackTimer->stop(); return; }
        currentTimeUs += 33333;
        if (activeMediaInfo.durationUs > 0 && currentTimeUs >= qRound64(activeMediaInfo.durationUs / videoPlaybackRate())) {
            currentTimeUs = qRound64(activeMediaInfo.durationUs / videoPlaybackRate());
            playbackTimer->stop();
            playVideoButton->setText(QStringLiteral("▶"));
        }
        selectMediaAt(activeMediaPath, currentTimeUs);
    }

    void requestVideoFrame(const QString &path, qint64 timestampUs)
    {
        requestedVideoPath = path;
        requestedVideoTimestampUs = timestampUs;
        if (!videoFrameWatcher->isRunning()) startVideoFrameDecode();
    }

    void startVideoFrameDecode()
    {
        if (requestedVideoPath.isEmpty() || videoFrameWatcher->isRunning()) return;
        decodedVideoPath = requestedVideoPath;
        decodedVideoTimestampUs = requestedVideoTimestampUs;
        const QString path = decodedVideoPath;
        const qint64 timestampUs = decodedVideoTimestampUs;
        videoFrameWatcher->setFuture(QtConcurrent::run([path, timestampUs] {
            return MediaEngine::decodeVideoFrame(path, timestampUs);
        }));
    }

    void playProcessedAudio()
    {
        if (activeMediaPath.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("No source selected"), QStringLiteral("Import and select a media file first."));
            return;
        }
        if (audioPreparing) {
            ++audioPreparationRequestId;
            audioPreparing = false;
            audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
            statusBar()->showMessage(QStringLiteral("Audio preparation cancelled"));
            return;
        }
        if (audioSink && audioSink->state() == QAudio::ActiveState) {
            audioSink->stop();
            audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
            statusBar()->showMessage(QStringLiteral("Audio stopped"));
            return;
        }
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
        if (device.isNull()) {
            QMessageBox::warning(this, QStringLiteral("No audio output"), QStringLiteral("Connect or enable an audio output device, then try again."));
            return;
        }
        const QAudioFormat format = device.preferredFormat();
        const int outputRate = format.sampleRate();
        const int outputChannels = format.channelCount();
        const int sampleBytes = format.bytesPerSample();
        if (outputRate <= 0 || outputChannels <= 0 || sampleBytes <= 0 || format.sampleFormat() == QAudioFormat::Unknown) {
            QMessageBox::warning(this, QStringLiteral("Unsupported audio output"), QStringLiteral("The selected output device has no usable PCM format."));
            return;
        }
        const QString path = activeMediaPath;
        const std::vector<double> shifts = audioPitchShifts();
        const std::vector<simpli::AudioEffect> effects = audioEffects();
        const double speed = speedControl->value() / 100.0;
        const quint64 requestId = ++audioPreparationRequestId;
        audioPreparing = true;
        audioPlayButton->setText(QStringLiteral("◌ Preparing audio…"));
        statusBar()->showMessage(QStringLiteral("Preparing processed audio in the background…"));
        auto *watcher = new QFutureWatcher<AudioPreparationResult>(this);
        connect(watcher, &QFutureWatcher<AudioPreparationResult>::finished, this, [this, watcher, requestId, device, format, shifts, speed] {
            const AudioPreparationResult prepared = watcher->result();
            watcher->deleteLater();
            if (requestId != audioPreparationRequestId) return;
            audioPreparing = false;
            if (!prepared.error.isEmpty() || prepared.payload.isEmpty()) {
                audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
                QMessageBox::warning(this, QStringLiteral("Audio processing failed"), prepared.error);
                statusBar()->showMessage(QStringLiteral("Audio processing failed"));
                return;
            }
            if (audioSink) { audioSink->stop(); delete audioSink; }
            if (audioBuffer) { audioBuffer->close(); delete audioBuffer; }
            audioBuffer = new QBuffer(this);
            audioBuffer->setData(prepared.payload);
            audioBuffer->open(QIODevice::ReadOnly);
            const qint64 frameCount = prepared.bytesPerFrame > 0 ? prepared.payload.size() / prepared.bytesPerFrame : 0;
            const double audioRate = videoPlaybackRate() / speed;
            const qint64 startFrame = std::clamp<qint64>(qRound64(currentTimeUs / 1000000.0 * audioRate * prepared.sampleRate), 0, frameCount);
            if (startFrame >= frameCount || !audioBuffer->seek(startFrame * prepared.bytesPerFrame)) {
                audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
                statusBar()->showMessage(QStringLiteral("Audio is already at the end of this source"));
                return;
            }
            audioSink = new QAudioSink(device, format, this);
            connect(audioSink, &QAudioSink::stateChanged, this, [this](QAudio::State state) {
                if (state == QAudio::IdleState || state == QAudio::StoppedState) audioPlayButton->setText(QStringLiteral("▶  Play processed audio"));
            });
            audioSink->start(audioBuffer);
            audioPlayButton->setText(QStringLiteral("■  Stop audio"));
            statusBar()->showMessage(QStringLiteral("Playing processed audio · %1× · %2 pitch layer(s)")
                .arg(speed, 0, 'f', 2).arg(shifts.size()));
        });
        watcher->setFuture(QtConcurrent::run([path, shifts, effects, speed, format, outputRate, outputChannels, sampleBytes] {
            AudioPreparationResult prepared;
            prepared.sampleRate = outputRate;
            prepared.bytesPerFrame = outputChannels * sampleBytes;
            if (shifts.empty()) { prepared.error = QStringLiteral("No pitch layers are available."); return prepared; }
            AudioBuffer mixed;
            mixed.sampleRate = 48000;
            mixed.channels = 2;
            for (double shift : shifts) {
                QString error;
                AudioBuffer layer = MediaEngine::decodeAudioAndStretch(path, shift, speed, &error);
                if (!error.isEmpty() || layer.frameCount() == 0) {
                    prepared.error = error.isEmpty() ? QStringLiteral("The audio stream is empty.") : error;
                    return prepared;
                }
                if (mixed.frameCount() < layer.frameCount()) mixed.interleaved.resize(size_t(layer.frameCount()) * 2, 0.0f);
                for (size_t i = 0; i < layer.interleaved.size(); ++i) mixed.interleaved[i] += layer.interleaved[i] / float(shifts.size());
            }
            mixed = MediaEngine::applyAudioEffects(std::move(mixed), effects);
            const qint64 outputFrames = std::max<qint64>(1, qRound64(mixed.frameCount() * double(outputRate) / mixed.sampleRate));
            prepared.payload.resize(static_cast<qsizetype>(outputFrames * prepared.bytesPerFrame));
            for (qint64 frame = 0; frame < outputFrames; ++frame) {
                const double position = frame * double(mixed.sampleRate) / outputRate;
                const qint64 first = std::min<qint64>(mixed.frameCount() - 1, static_cast<qint64>(position));
                const qint64 second = std::min<qint64>(mixed.frameCount() - 1, first + 1);
                const double fraction = position - first;
                const float left = float(mixed.interleaved[size_t(first) * 2] * (1 - fraction) + mixed.interleaved[size_t(second) * 2] * fraction);
                const float right = float(mixed.interleaved[size_t(first) * 2 + 1] * (1 - fraction) + mixed.interleaved[size_t(second) * 2 + 1] * fraction);
                for (int channel = 0; channel < outputChannels; ++channel) {
                    const float sample = channel == 0 ? left : (channel == 1 ? right : 0.0f);
                    const qsizetype offset = qsizetype((frame * outputChannels + channel) * sampleBytes);
                    switch (format.sampleFormat()) {
                    case QAudioFormat::UInt8: prepared.payload[offset] = char(qBound(0, qRound(sample * 127.0f + 128.0f), 255)); break;
                    case QAudioFormat::Int16: reinterpret_cast<qint16 *>(prepared.payload.data() + offset)[0] = qint16(qBound(-32768, qRound(sample * 32767.0f), 32767)); break;
                    case QAudioFormat::Int32: reinterpret_cast<qint32 *>(prepared.payload.data() + offset)[0] = qint32(std::clamp<double>(sample * 2147483647.0, -2147483648.0, 2147483647.0)); break;
                    case QAudioFormat::Float: reinterpret_cast<float *>(prepared.payload.data() + offset)[0] = sample; break;
                    case QAudioFormat::Unknown:
                    case QAudioFormat::NSampleFormats: break;
                    }
                }
            }
            return prepared;
        }));
    }

    std::vector<double> audioPitchShifts() const
    {
        std::vector<double> shifts;
        for (const auto &filter : audioFilters) {
            if (filter->type == QStringLiteral("Multi Pitch")) shifts.insert(shifts.end(), filter->pitches.begin(), filter->pitches.end());
        }
        return shifts.empty() ? std::vector<double>{0.0} : shifts;
    }

    std::vector<simpli::AudioEffect> audioEffects() const
    {
        std::vector<simpli::AudioEffect> result;
        for (const auto &filter : audioFilters) {
            if (filter->type == QStringLiteral("Bitcrusher")) result.push_back({filter->type, filter->bits, filter->downsample});
            else if (filter->type == QStringLiteral("Vibrato")) {
                simpli::AudioEffect effect;
                effect.type = filter->type;
                effect.vibratoGainDb = filter->vibratoGainDb;
                effect.vibratoSemitones = filter->vibratoSemitones;
                effect.vibratoFrequency = filter->vibratoFrequency;
                effect.vibratoBlend = filter->vibratoBlend;
                effect.vibratoPoints = filter->vibratoPoints;
                result.push_back(std::move(effect));
            }
        }
        return result;
    }

    void addAudioFilter()
    {
        bool accepted = false;
        const QString type = QInputDialog::getItem(this, QStringLiteral("Add audio effect"), QStringLiteral("Choose an effect"),
            {QStringLiteral("Multi Pitch"), QStringLiteral("Bitcrusher"), QStringLiteral("Vibrato")}, 0, false, &accepted);
        if (!accepted) return;
        if (type == QStringLiteral("Multi Pitch") && std::any_of(audioFilters.begin(), audioFilters.end(), [](const auto &filter) { return filter->type == QStringLiteral("Multi Pitch"); })) {
            statusBar()->showMessage(QStringLiteral("Multi Pitch is already in the audio effect stack"));
            return;
        }
        auto model = std::make_shared<AudioFilter>();
        model->type = type;
        undoStack->clear();
        audioFilters.push_back(model);
        addAudioFilterPanel(model);
        dirty = true;
    }

    void addAudioFilterPanel(const std::shared_ptr<AudioFilter> &model)
    {
        auto *card = panel(QStringLiteral("softPanel"));
        auto *layout = new QVBoxLayout(card);
        layout->setContentsMargins(9, 6, 9, 7);
        auto *header = new QHBoxLayout;
        header->addWidget(label(model->type));
        header->addStretch();
        QPushButton *plus = nullptr;
        if (model->type == QStringLiteral("Multi Pitch")) {
            plus = makeButton(QStringLiteral("＋ Pitch"));
            plus->setMaximumWidth(96);
            header->addWidget(plus);
        }
        auto *remove = new QPushButton(QStringLiteral("×"));
        remove->setObjectName(QStringLiteral("quiet"));
        header->addWidget(plus);
        header->addWidget(remove);
        layout->addLayout(header);
        if (model->type == QStringLiteral("Multi Pitch")) {
            auto *pitchRows = new QVBoxLayout;
            layout->addLayout(pitchRows);
            auto appendPitchRow = [this, model, pitchRows](size_t index) {
                if (index >= model->pitches.size()) return;
                addSlider(pitchRows, QStringLiteral("Pitch %1 (st)").arg(index + 1), -3600, 3600,
                    qRound(model->pitches[index] * 100), QStringLiteral("0.00"), [this, model, index](double value) {
                        if (index < model->pitches.size()) model->pitches[index] = value;
                        dirty = true;
                    });
            };
            for (size_t i = 0; i < model->pitches.size(); ++i) appendPitchRow(i);
            connect(plus, &QPushButton::clicked, this, [this, model, appendPitchRow] {
                undoStack->clear();
                model->pitches.push_back(0.0);
                appendPitchRow(model->pitches.size() - 1);
                dirty = true;
            });
        } else if (model->type == QStringLiteral("Bitcrusher")) {
            addScaledSlider(layout, QStringLiteral("Bit depth"), 1, 16, model->bits, 1, 0, QStringLiteral("8"), [this, model](double value) {
                model->bits = qBound(1, qRound(value), 16);
                dirty = true;
            });
            addScaledSlider(layout, QStringLiteral("Downsampling"), 1, 64, model->downsample, 1, 0, QStringLiteral("1"), [this, model](double value) {
                model->downsample = qBound(1, qRound(value), 64);
                dirty = true;
            });
        } else if (model->type == QStringLiteral("Vibrato")) {
            auto *open = makeButton(QStringLiteral("Open Graph"), true);
            connect(open, &QPushButton::clicked, this, [this, model] { showVibratoGraph(model); });
            layout->addWidget(open);
        }
        connect(remove, &QPushButton::clicked, this, [this, model, card] {
            undoStack->clear();
            audioFilters.erase(std::remove(audioFilters.begin(), audioFilters.end(), model), audioFilters.end());
            card->deleteLater();
            dirty = true;
        });
        audioEffectList->addWidget(card);
    }

    void showVibratoGraph(const std::shared_ptr<AudioFilter> &model)
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Vibrato"));
        resizeDialogForPhone(dialog, QSize(820, 500));
        auto *root = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, root, QStringLiteral("Vibrato"));
        auto *mainRow = new QHBoxLayout;
        auto *controlRow = new QHBoxLayout;
        auto addVerticalControl = [this, &controlRow](const QString &title, double minimum, double maximum, double initial,
            int units, int decimals, std::function<void(double)> apply) {
            auto *column = new QWidget;
            auto *columnLayout = new QVBoxLayout(column);
            columnLayout->setContentsMargins(2, 0, 2, 0);
            columnLayout->addWidget(label(title, QStringLiteral("muted")), 0, Qt::AlignHCenter);
            auto *slider = new QSlider(Qt::Vertical);
            slider->setRange(qRound(minimum * units), qRound(maximum * units));
            slider->setValue(qRound(initial * units));
            slider->setMinimumHeight(240);
            columnLayout->addWidget(slider, 1, Qt::AlignHCenter);
            auto *number = new QDoubleSpinBox;
            number->setRange(minimum, maximum);
            number->setDecimals(decimals);
            number->setSingleStep(1.0 / units);
            number->setValue(initial);
            number->setMaximumWidth(92);
            columnLayout->addWidget(number);
            connect(slider, &QSlider::valueChanged, this, [number, apply, units](int value) {
                const double amount = value / double(units);
                const QSignalBlocker blocker(number);
                number->setValue(amount);
                apply(amount);
            });
            connect(number, &QDoubleSpinBox::valueChanged, this, [slider, apply, units](double value) {
                const QSignalBlocker blocker(slider);
                slider->setValue(qRound(value * units));
                apply(value);
            });
            controlRow->addWidget(column);
            return number;
        };
        auto *gain = addVerticalControl(QStringLiteral("Output gain (dB)"), -60.0, 24.0, model->vibratoGainDb, 100, 2,
            [this, model](double value) { model->vibratoGainDb = value; dirty = true; });
        auto *semitones = addVerticalControl(QStringLiteral("Max semitones (±)"), 0.0, 24.0, model->vibratoSemitones, 100, 2,
            [this, model](double value) { model->vibratoSemitones = value; dirty = true; });
        mainRow->addLayout(controlRow);

        auto *graphColumn = new QVBoxLayout;
        graphColumn->addWidget(label(QStringLiteral("Graph"), QStringLiteral("eyebrow")));
        auto *graph = new VibratoGraphWidget(&model->vibratoPoints);
        graph->changed = [this] { dirty = true; };
        graphColumn->addWidget(graph, 1);
        auto *blend = new QCheckBox(QStringLiteral("Blend graph edges"));
        blend->setChecked(model->vibratoBlend);
        graph->setBlend(model->vibratoBlend);
        connect(blend, &QCheckBox::toggled, this, [this, model, graph](bool value) { model->vibratoBlend = value; graph->setBlend(value); dirty = true; });
        graphColumn->addWidget(blend);

        auto *frequencyRow = new QHBoxLayout;
        frequencyRow->addWidget(label(QStringLiteral("Modulation freq. (Hz)"), QStringLiteral("muted")));
        auto *frequency = new QDoubleSpinBox;
        frequency->setRange(0.001, 1000.0);
        frequency->setDecimals(3);
        frequency->setSingleStep(0.1);
        frequency->setValue(model->vibratoFrequency);
        frequency->setMaximumWidth(108);
        frequencyRow->addWidget(frequency);
        auto *frequencySlider = new QSlider(Qt::Horizontal);
        frequencySlider->setRange(0, 1000);
        const auto toSlider = [](double value) { return qRound(std::log(value / 0.001) / std::log(1000.0 / 0.001) * 1000.0); };
        const auto fromSlider = [](int value) { return 0.001 * std::pow(1000.0 / 0.001, value / 1000.0); };
        frequencySlider->setValue(toSlider(model->vibratoFrequency));
        frequencyRow->addWidget(frequencySlider, 1);
        graphColumn->addLayout(frequencyRow);
        connect(frequencySlider, &QSlider::valueChanged, this, [this, model, frequency, fromSlider](int value) {
            const double amount = fromSlider(value);
            const QSignalBlocker blocker(frequency);
            frequency->setValue(amount);
            model->vibratoFrequency = amount;
            dirty = true;
        });
        connect(frequency, &QDoubleSpinBox::valueChanged, this, [this, model, frequencySlider, toSlider](double value) {
            const QSignalBlocker blocker(frequencySlider);
            frequencySlider->setValue(toSlider(value));
            model->vibratoFrequency = value;
            dirty = true;
        });
        mainRow->addLayout(graphColumn, 1);
        root->addLayout(mainRow, 1);

        auto *bottom = new QHBoxLayout;
        auto *reset = makeButton(QStringLiteral("Reset"));
        bottom->addWidget(reset);
        bottom->addStretch();
        auto *close = makeButton(QStringLiteral("Close"), true);
        bottom->addWidget(close);
        root->addLayout(bottom);
        connect(reset, &QPushButton::clicked, &dialog, [this, model, graph, gain, semitones, frequency, blend] {
            model->vibratoPoints = {{0.0, -1.0}, {0.5, 1.0}, {1.0, -1.0}};
            model->vibratoGainDb = 0.0;
            model->vibratoSemitones = 12.0;
            model->vibratoFrequency = 1.0;
            model->vibratoBlend = false;
            gain->setValue(0.0);
            semitones->setValue(12.0);
            frequency->setValue(1.0);
            blend->setChecked(false);
            graph->update();
            dirty = true;
        });
        connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
        dialog.exec();
    }

    void exportVideo()
    {
        if (importedClips.empty()) {
            QMessageBox::information(this, QStringLiteral("Nothing to export"), QStringLiteral("Import video clips onto the timeline first."));
            return;
        }
        QString output = QFileDialog::getSaveFileName(this, QStringLiteral("Export timeline video"), projectName + QStringLiteral(".mp4"),
            QStringLiteral("MP4 video (*.mp4);;QuickTime video (*.mov);;Matroska video (*.mkv);;AVI video (*.avi);;WebM video (*.webm);;All files (*)"),
            nullptr, fileDialogOptions());
        if (output.isEmpty()) return;
        const QUrl outputUrl(output);
        const bool outputIsContentUri = outputUrl.scheme() == QStringLiteral("content");
        if (!outputIsContentUri && QFileInfo(output).suffix().isEmpty()) output += QStringLiteral(".mp4");
        QString renderOutput = output;
        if (isPhoneBuild() && outputIsContentUri) {
            const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
            const QString exportDirectory = QDir(appData).filePath(QStringLiteral("Exports"));
            if (appData.isEmpty() || !QDir().mkpath(exportDirectory)) {
                QMessageBox::warning(this, QStringLiteral("Could not export video"), QStringLiteral("Could not create the app's temporary export folder."));
                return;
            }
            QString fileName = outputUrl.fileName(QUrl::FullyDecoded);
            if (fileName.isEmpty() || fileName == QStringLiteral("document")) fileName = projectName + QStringLiteral(".mp4");
            if (QFileInfo(fileName).suffix().isEmpty()) fileName += QStringLiteral(".mp4");
            renderOutput = QDir(exportDirectory).filePath(fileName);
        }

        std::vector<VideoSegment> segments;
        segments.reserve(importedClips.size());
        for (const ImportedClip &clip : importedClips) segments.push_back({clip.path, clip.start});
        std::vector<VideoEffect> videoEffects;
        videoEffects.reserve(filters.size());
        for (const auto &filter : filters) {
            videoEffects.push_back({filter->type, filter->hue, filter->saturation, filter->luminance,
                filter->blend, filter->amount, filter->scaleX, filter->scaleY, filter->proportional,
                filter->centerX, filter->centerY, filter->verticalWaves, filter->horizontalWaves,
                filter->verticalAmplitude, filter->horizontalAmplitude, filter->verticalPhase,
                filter->horizontalPhase, filter->angle, filter->background, filter->gradient,
                filter->panCropAngle, filter->cropLeft, filter->cropRight, filter->cropTop, filter->cropBottom,
                filter->flipHorizontal, filter->flipVertical, filter->tilesX, filter->tilesY, filter->shakeX, filter->shakeY,
                filter->shakeRotate, filter->shakeZoom, filter->scrollSpeedX, filter->scrollSpeedY, filter->scrollOffsetX,
                filter->scrollOffsetY, filter->channelNormalize, filter->channelRows, filter->labLightness, filter->labA,
                filter->labB, filter->invertLuminance, filter->labDesaturate, filter->curves, filter->smoothCurves});
        }
        const std::vector<double> pitches = audioPitchShifts();
        const std::vector<simpli::AudioEffect> audioFx = audioEffects();
        const double speed = speedControl->value() / 100.0;
        const QString renderType = projectType;
        const QString sourcePath = importedClips.front().path;
        const double ihtxExportLength = qBound(0.01, settings->value(QStringLiteral("ihtx/exportLength"), 0.46).toDouble(), 3600.0);
        int ihtxPassCount = 1;
        if (renderType == QStringLiteral("IHTX")) ihtxPassCount = qBound(1, settings->value(QStringLiteral("ihtx/exportCount"), 10).toInt(), 10000);
        std::vector<CompilationRenderStep> compilationSteps;
        if (renderType == QStringLiteral("Effect compilation")) {
            for (const QString &path : compilationEffectPaths) {
                std::vector<std::shared_ptr<VideoFilter>> stepVideo;
                std::vector<std::shared_ptr<AudioFilter>> stepAudio;
                int stepSpeed = 100;
                if (!readEffectFile(path, &stepVideo, &stepAudio, &stepSpeed)) {
                    QMessageBox::warning(this, QStringLiteral("Could not read effect"), QStringLiteral("Could not read %1 as a SimpliFX effect project.").arg(QFileInfo(path).fileName()));
                    return;
                }
                CompilationRenderStep step;
                for (const auto &filter : stepVideo) step.videoEffects.push_back({filter->type, filter->hue, filter->saturation,
                    filter->luminance, filter->blend, filter->amount, filter->scaleX, filter->scaleY, filter->proportional,
                    filter->centerX, filter->centerY, filter->verticalWaves, filter->horizontalWaves,
                    filter->verticalAmplitude, filter->horizontalAmplitude, filter->verticalPhase,
                    filter->horizontalPhase, filter->angle, filter->background, filter->gradient,
                    filter->panCropAngle, filter->cropLeft, filter->cropRight, filter->cropTop, filter->cropBottom,
                    filter->flipHorizontal, filter->flipVertical, filter->tilesX, filter->tilesY, filter->shakeX, filter->shakeY,
                    filter->shakeRotate, filter->shakeZoom, filter->scrollSpeedX, filter->scrollSpeedY, filter->scrollOffsetX,
                    filter->scrollOffsetY, filter->channelNormalize, filter->channelRows, filter->labLightness, filter->labA,
                    filter->labB, filter->invertLuminance, filter->labDesaturate, filter->curves, filter->smoothCurves});
                for (const auto &filter : stepAudio) {
                    if (filter->type == QStringLiteral("Multi Pitch")) step.pitches.insert(step.pitches.end(), filter->pitches.begin(), filter->pitches.end());
                    else if (filter->type == QStringLiteral("Bitcrusher")) step.audioEffects.push_back({filter->type, filter->bits, filter->downsample});
                    else if (filter->type == QStringLiteral("Vibrato")) {
                        simpli::AudioEffect effect;
                        effect.type = filter->type;
                        effect.vibratoGainDb = filter->vibratoGainDb;
                        effect.vibratoSemitones = filter->vibratoSemitones;
                        effect.vibratoFrequency = filter->vibratoFrequency;
                        effect.vibratoBlend = filter->vibratoBlend;
                        effect.vibratoPoints = filter->vibratoPoints;
                        step.audioEffects.push_back(std::move(effect));
                    }
                }
                if (step.pitches.empty()) step.pitches.push_back(0.0);
                step.speed = stepSpeed / 100.0;
                compilationSteps.push_back(std::move(step));
            }
            if (compilationSteps.empty()) compilationSteps.push_back({videoEffects, pitches, audioFx, speed});
        }
        exporting = true;
        exportButton->setEnabled(false);
        auto *progressDialog = new QDialog(this);
        progressDialog->setWindowTitle(QStringLiteral("Exporting video"));
        progressDialog->setWindowModality(Qt::WindowModal);
        progressDialog->setWindowFlag(Qt::WindowCloseButtonHint, false);
        auto *progressLayout = new QVBoxLayout(progressDialog);
        auto *progressLabel = label(QStringLiteral("Preparing render…"));
        auto *progressBar = new QProgressBar;
        progressBar->setRange(0, 100);
        progressBar->setValue(0);
        progressLayout->addWidget(progressLabel);
        progressLayout->addWidget(progressBar);
        auto *actions = new QHBoxLayout;
        auto *openButton = makeButton(QStringLiteral("Open"));
        auto *folderButton = makeButton(QStringLiteral("Open Folder"));
        auto *closeButton = makeButton(QStringLiteral("Close"));
        openButton->setEnabled(false);
        folderButton->setEnabled(false);
        closeButton->setEnabled(false);
        actions->addWidget(openButton);
        actions->addWidget(folderButton);
        actions->addStretch();
        actions->addWidget(closeButton);
        progressLayout->addLayout(actions);
        resizeDialogForPhone(*progressDialog, QSize(430, 150));
        connect(openButton, &QPushButton::clicked, this, [output, outputIsContentUri] {
            QDesktopServices::openUrl(outputIsContentUri ? QUrl(output) : QUrl::fromLocalFile(output));
        });
        connect(folderButton, &QPushButton::clicked, this, [output] { QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(output).absolutePath())); });
        connect(closeButton, &QPushButton::clicked, progressDialog, &QDialog::accept);
        progressDialog->show();
        statusBar()->showMessage(QStringLiteral("Rendering timeline with FFmpeg…"));
        auto *watcher = new QFutureWatcher<ExportResult>(this);
        connect(watcher, &QFutureWatcher<ExportResult>::finished, this, [this, watcher, progressDialog, progressLabel, progressBar, openButton, folderButton, closeButton] {
            const ExportResult result = watcher->result();
            watcher->deleteLater();
            exporting = false;
            exportButton->setEnabled(true);
            if (!result.success) {
                progressLabel->setText(QStringLiteral("Render failed: %1").arg(result.error));
                progressBar->setFormat(QStringLiteral("Failed"));
                closeButton->setEnabled(true);
                QMessageBox::warning(this, QStringLiteral("Export failed"), result.error);
                statusBar()->showMessage(QStringLiteral("Video export failed"));
                return;
            }
            progressBar->setValue(100);
            progressLabel->setText(QStringLiteral("Export complete · %1").arg(QFileInfo(result.path).fileName()));
            openButton->setEnabled(true);
            folderButton->setEnabled(true);
            closeButton->setEnabled(true);
            statusBar()->showMessage(QStringLiteral("Export complete · %1").arg(QFileInfo(result.path).fileName()));
        });
        watcher->setFuture(QtConcurrent::run([output, renderOutput, outputIsContentUri, sourcePath, renderType, segments = std::move(segments),
            videoEffects = std::move(videoEffects), pitches, audioFx, speed, ihtxPassCount, ihtxExportLength,
            compilationSteps = std::move(compilationSteps), progressBar]() mutable {
            ExportResult result;
            result.path = output;
            const auto updateProgress = [progressBar](int value) {
                QMetaObject::invokeMethod(progressBar, [progressBar, value] { progressBar->setValue(qBound(0, value, 100)); }, Qt::QueuedConnection);
            };
            if (renderType == QStringLiteral("Effect compilation")) {
                QTemporaryDir temporary;
                if (!temporary.isValid()) { result.error = QStringLiteral("Could not create temporary files for the compilation render."); return result; }
                std::vector<VideoSegment> concatenated;
                qint64 sequenceStartUs = 0;
                for (size_t i = 0; i < compilationSteps.size(); ++i) {
                    const CompilationRenderStep &step = compilationSteps[i];
                    const QString intermediate = temporary.filePath(QStringLiteral("effect_%1.mp4").arg(i));
                    const auto stepProgress = [&, i](int value) {
                        const int base = int(i * 85 / compilationSteps.size());
                        const int span = std::max(1, int(85 / compilationSteps.size()));
                        updateProgress(base + value * span / 100);
                    };
                    if (!MediaEngine::renderVideo(intermediate, {{sourcePath, 0.0}}, step.videoEffects,
                        step.pitches, step.speed, step.audioEffects, &result.error, stepProgress)) return result;
                    const MediaInfo rendered = MediaEngine::inspect(intermediate);
                    concatenated.push_back({intermediate, sequenceStartUs / 1000000.0});
                    sequenceStartUs += std::max<qint64>(1, rendered.durationUs);
                }
                const auto concatProgress = [&updateProgress](int value) { updateProgress(85 + value * 15 / 100); };
                result.success = MediaEngine::renderVideo(renderOutput, std::move(concatenated), {}, {0.0}, 1.0, {},
                    &result.error, concatProgress, sequenceStartUs / 1000000.0);
            } else if (renderType == QStringLiteral("IHTX")) {
                QTemporaryDir temporary;
                if (!temporary.isValid()) { result.error = QStringLiteral("Could not create temporary files for the IHTX render."); return result; }
                QString currentSource = sourcePath;
                std::vector<VideoSegment> completedExports;
                qint64 sequenceStartUs = 0;
                for (int pass = 0; pass < ihtxPassCount; ++pass) {
                    const QString target = temporary.filePath(QStringLiteral("export_%1.mp4").arg(pass + 1));
                    const auto passProgress = [&, pass](int value) {
                        updateProgress(pass * 80 / ihtxPassCount + value * 80 / (100 * ihtxPassCount));
                    };
                    if (!MediaEngine::renderVideo(target, {{currentSource, 0.0}}, videoEffects,
                        pitches, speed, audioFx, &result.error, passProgress, ihtxExportLength)) return result;
                    completedExports.push_back({target, sequenceStartUs / 1000000.0});
                    sequenceStartUs += qRound64(ihtxExportLength * 1000000.0);
                    currentSource = target;
                }
                const auto concatProgress = [&updateProgress](int value) { updateProgress(80 + value * 20 / 100); };
                result.success = MediaEngine::renderVideo(renderOutput, std::move(completedExports), {}, {0.0}, 1.0, {},
                    &result.error, concatProgress, ihtxExportLength * ihtxPassCount);
            } else {
                result.success = MediaEngine::renderVideo(renderOutput, std::move(segments), videoEffects,
                    pitches, speed, audioFx, &result.error, updateProgress);
            }
            if (result.success && outputIsContentUri) {
                QFile rendered(renderOutput);
                QFile destination(output);
                if (!rendered.open(QIODevice::ReadOnly) || !destination.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    result.success = false;
                    result.error = QStringLiteral("The video rendered, but Android could not write it to the selected location: %1")
                        .arg(destination.errorString().isEmpty() ? rendered.errorString() : destination.errorString());
                    return result;
                }
                QByteArray block;
                while (!(block = rendered.read(1024 * 1024)).isEmpty()) {
                    if (destination.write(block) != block.size()) {
                        result.success = false;
                        result.error = QStringLiteral("The video rendered, but Android could not finish writing it: %1").arg(destination.errorString());
                        break;
                    }
                }
                if (rendered.error() != QFileDevice::NoError || !destination.flush()) {
                    result.success = false;
                    result.error = QStringLiteral("The video rendered, but Android could not finish writing it: %1")
                        .arg(destination.errorString().isEmpty() ? rendered.errorString() : destination.errorString());
                }
            }
            return result;
        }));
    }

    void addFilter()
    {
        const QStringList choices = {QStringLiteral("HSL Adjust"), QStringLiteral("Color Corrector (Secondary)"), QStringLiteral("Invert"), QStringLiteral("Swirl"),
            QStringLiteral("Wave"), QStringLiteral("Mirror"), QStringLiteral("Pinch/Punch"),
            QStringLiteral("Threshold"), QStringLiteral("Gradient Map"), QStringLiteral("Pan/Crop"),
            QStringLiteral("Dunaj Flip"), QStringLiteral("Slow Down"), QStringLiteral("Tiles"),
            QStringLiteral("Shake"), QStringLiteral("Scroll"), QStringLiteral("Channel Blend"), QStringLiteral("LAB Adjust"), QStringLiteral("Color Curves")};
        bool ok = false;
        const QString selected = QInputDialog::getItem(this, QStringLiteral("Add filter"), QStringLiteral("Choose a filter"), choices, 0, false, &ok);
        if (!ok) return;
        auto model = std::make_shared<VideoFilter>();
        model->type = selected;
        if (selected == QStringLiteral("Pinch/Punch")) model->proportional = true;
        if (selected == QStringLiteral("Threshold")) model->amount = 0.0;
        undoStack->clear();
        filters.push_back(model);
        addFilterPanel(model);
        refreshVideoFrame();
        dirty = true;
        statusBar()->showMessage(QStringLiteral("Added %1 filter").arg(selected));
    }

    void addFilterPanel(const std::shared_ptr<VideoFilter> &model)
    {
        const QString selected = model->type;
        auto *filter = panel(QStringLiteral("softPanel"));
        auto *layout = new QVBoxLayout(filter);
        layout->setContentsMargins(10, 8, 10, 9);
        auto *titleRow = new QHBoxLayout;
        titleRow->addWidget(label(selected));
        titleRow->addStretch();
        auto *remove = new QPushButton(QStringLiteral("×"));
        remove->setObjectName(QStringLiteral("quiet"));
        titleRow->addWidget(remove);
        layout->addLayout(titleRow);
        if (selected == QStringLiteral("HSL Adjust")) {
            addSlider(layout, QStringLiteral("Hue shift"), 0, 100, qRound(model->hue * 100), QStringLiteral("0.00"), [this, model](double v) { model->hue = v; refreshVideoFrame(); dirty = true; });
            addSlider(layout, QStringLiteral("Saturation"), 0, 200, qRound(model->saturation * 100), QStringLiteral("1.00"), [this, model](double v) { model->saturation = v; refreshVideoFrame(); dirty = true; });
            addSlider(layout, QStringLiteral("Luminance"), 0, 200, qRound(model->luminance * 100), QStringLiteral("1.00"), [this, model](double v) { model->luminance = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Color Corrector (Secondary)")) {
            addScaledSlider(layout, QStringLiteral("Hue"), 0, 360000, qRound(model->hue * 1000), 1000, 3,
                QStringLiteral("0.000"), [this, model](double v) { model->hue = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Invert")) {
            addSlider(layout, QStringLiteral("Blend amount"), 0, 100, qRound(model->blend * 100), QStringLiteral("1.00"), [this, model](double v) { model->blend = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Swirl")) {
            addSlider(layout, QStringLiteral("Amount"), -100, 100, qRound(model->amount * 100), QStringLiteral("1.00"), [this, model](double v) { model->amount = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Horizontal stretch"), 50, 1000, qRound(model->scaleX * 1000), 1000, 3, QStringLiteral("1.000"), [this, model](double v) { model->scaleX = v; refreshVideoFrame(); dirty = true; });
            auto *vertical = addScaledSlider(layout, QStringLiteral("Vertical stretch"), 50, 1000, qRound(model->scaleY * 1000), 1000, 3, QStringLiteral("1.000"), [this, model](double v) { model->scaleY = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("X position"), 0, 1000, qRound(model->centerX * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Y position"), 0, 1000, qRound(model->centerY * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerY = v; refreshVideoFrame(); dirty = true; });
            auto *proportional = new QCheckBox(QStringLiteral("Proportional scaling"));
            proportional->setChecked(model->proportional);
            layout->addWidget(proportional);
            vertical->setEnabled(!model->proportional);
            connect(proportional, &QCheckBox::toggled, this, [this, model, vertical](bool checked) {
                model->proportional = checked;
                vertical->setEnabled(!checked);
                refreshVideoFrame();
                dirty = true;
            });
        } else if (selected == QStringLiteral("Wave")) {
            addScaledSlider(layout, QStringLiteral("Vertical waves"), 0, 32000, qRound(model->verticalWaves * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->verticalWaves = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Horizontal waves"), 0, 32000, qRound(model->horizontalWaves * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->horizontalWaves = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Vertical amplitude"), 0, 500, qRound(model->verticalAmplitude * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->verticalAmplitude = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Horizontal amplitude"), 0, 500, qRound(model->horizontalAmplitude * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->horizontalAmplitude = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Vertical phase (rad)"), 0, 6283, qRound(model->verticalPhase * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->verticalPhase = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Horizontal phase (rad)"), 0, 6283, qRound(model->horizontalPhase * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->horizontalPhase = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Mirror")) {
            addScaledSlider(layout, QStringLiteral("Angle"), -180000, 180000, qRound(model->angle * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->angle = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Center X"), 0, 1000, qRound(model->centerX * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Center Y"), 0, 1000, qRound(model->centerY * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerY = v; refreshVideoFrame(); dirty = true; });
            auto *background = makeButton(QStringLiteral("Background · %1").arg(model->background.name(QColor::HexRgb)));
            background->setStyleSheet(QStringLiteral("text-align:left;background:%1;").arg(model->background.name(QColor::HexRgb)));
            connect(background, &QPushButton::clicked, this, [this, model, background] {
                const QColor color = QColorDialog::getColor(model->background, this, QStringLiteral("Mirror background"));
                if (!color.isValid()) return;
                model->background = color;
                background->setText(QStringLiteral("Background · %1").arg(color.name(QColor::HexRgb)));
                background->setStyleSheet(QStringLiteral("text-align:left;background:%1;").arg(color.name(QColor::HexRgb)));
                refreshVideoFrame();
                dirty = true;
            });
            layout->addWidget(background);
        } else if (selected == QStringLiteral("Pinch/Punch")) {
            addScaledSlider(layout, QStringLiteral("Amount"), -1000, 1000, qRound(model->amount * 1000), 1000, 3, QStringLiteral("1.000"), [this, model](double v) { model->amount = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Scaling horizontal"), 0, 1000, qRound(model->scaleX * 1000), 1000, 3, QStringLiteral("1.000"), [this, model](double v) { model->scaleX = v; refreshVideoFrame(); dirty = true; });
            auto *vertical = addScaledSlider(layout, QStringLiteral("Scaling vertical"), 0, 1000, qRound(model->scaleY * 1000), 1000, 3, QStringLiteral("1.000"), [this, model](double v) { model->scaleY = v; refreshVideoFrame(); dirty = true; });
            auto *proportional = new QCheckBox(QStringLiteral("Proportional"));
            proportional->setChecked(model->proportional);
            layout->addWidget(proportional);
            vertical->setEnabled(!model->proportional);
            connect(proportional, &QCheckBox::toggled, this, [this, model, vertical](bool checked) {
                model->proportional = checked;
                vertical->setEnabled(!checked);
                refreshVideoFrame();
                dirty = true;
            });
            addScaledSlider(layout, QStringLiteral("Center X"), 0, 1000, qRound(model->centerX * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Center Y"), 0, 1000, qRound(model->centerY * 1000), 1000, 3, QStringLiteral("0.500"), [this, model](double v) { model->centerY = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Threshold")) {
            addScaledSlider(layout, QStringLiteral("Threshold"), 0, 1000, qRound(model->amount * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->amount = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Gradient Map")) {
            auto *editGradient = makeButton(QStringLiteral("Edit gradient…"));
            connect(editGradient, &QPushButton::clicked, this, [this, model] { showGradientEditor(model); });
            layout->addWidget(editGradient);
        } else if (selected == QStringLiteral("Pan/Crop")) {
            auto *edit = makeButton(QStringLiteral("Open Editor"), true);
            connect(edit, &QPushButton::clicked, this, [this, model] { showPanCropEditor(model); });
            layout->addWidget(edit);
            auto *description = label(QStringLiteral("Crop and rotate the source frame."), QStringLiteral("muted"));
            description->setWordWrap(true);
            layout->addWidget(description);
        } else if (selected == QStringLiteral("Dunaj Flip")) {
            auto *horizontal = new QCheckBox(QStringLiteral("Flip horizontal"));
            horizontal->setChecked(model->flipHorizontal);
            auto *vertical = new QCheckBox(QStringLiteral("Flip vertical"));
            vertical->setChecked(model->flipVertical);
            layout->addWidget(horizontal);
            layout->addWidget(vertical);
            connect(horizontal, &QCheckBox::toggled, this, [this, model](bool checked) { model->flipHorizontal = checked; refreshVideoFrame(); dirty = true; });
            connect(vertical, &QCheckBox::toggled, this, [this, model](bool checked) { model->flipVertical = checked; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Slow Down")) {
            addSlider(layout, QStringLiteral("Playback speed"), 25, 400, qRound(model->amount * 100), QStringLiteral("1.00"), [this, model](double v) {
                model->amount = v;
                refreshCurrentVideoFrame();
                dirty = true;
            });
        } else if (selected == QStringLiteral("Tiles")) {
            addScaledSlider(layout, QStringLiteral("X tiles"), 1, 10, model->tilesX, 1, 0, QStringLiteral("3"), [this, model](double v) { model->tilesX = qBound(1, qRound(v), 10); refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Y tiles"), 1, 10, model->tilesY, 1, 0, QStringLiteral("3"), [this, model](double v) { model->tilesY = qBound(1, qRound(v), 10); refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Shake")) {
            addScaledSlider(layout, QStringLiteral("X"), 0, 10000, qRound(model->shakeX * 100), 100, 2, QStringLiteral("10.00"), [this, model](double v) { model->shakeX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Y"), 0, 10000, qRound(model->shakeY * 100), 100, 2, QStringLiteral("10.00"), [this, model](double v) { model->shakeY = v; refreshVideoFrame(); dirty = true; });
            auto *rotate = new QCheckBox(QStringLiteral("Rotate"));
            rotate->setChecked(model->shakeRotate);
            layout->addWidget(rotate);
            connect(rotate, &QCheckBox::toggled, this, [this, model](bool value) { model->shakeRotate = value; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Zooming"), 100, 300, qRound(model->shakeZoom * 100), 100, 2, QStringLiteral("1.00"), [this, model](double v) { model->shakeZoom = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Scroll")) {
            addScaledSlider(layout, QStringLiteral("X Speed"), 0, 1000, qRound(model->scrollSpeedX * 1000), 1000, 3, QStringLiteral("0.100"), [this, model](double v) { model->scrollSpeedX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Y Speed"), 0, 1000, qRound(model->scrollSpeedY * 1000), 1000, 3, QStringLiteral("0.100"), [this, model](double v) { model->scrollSpeedY = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("X Offset"), 0, 1000, qRound(model->scrollOffsetX * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->scrollOffsetX = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Y Offset"), 0, 1000, qRound(model->scrollOffsetY * 1000), 1000, 3, QStringLiteral("0.000"), [this, model](double v) { model->scrollOffsetY = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Channel Blend")) {
            auto *normalize = new QCheckBox(QStringLiteral("Normalize"));
            normalize->setChecked(model->channelNormalize);
            layout->addWidget(normalize);
            connect(normalize, &QCheckBox::toggled, this, [this, model](bool value) { model->channelNormalize = value; refreshVideoFrame(); dirty = true; });
            const QStringList rowNames = {QStringLiteral("Red Output"), QStringLiteral("Green Output"), QStringLiteral("Blue Output"), QStringLiteral("Alpha Output")};
            const QStringList argNames = {QStringLiteral("Red weighting"), QStringLiteral("Green weighting"), QStringLiteral("Blue weighting"), QStringLiteral("Alpha weighting"), QStringLiteral("Offset")};
            for (int row = 0; row < 4; ++row) {
                auto *group = new QGroupBox(rowNames[row]);
                auto *form = new QVBoxLayout(group);
                form->setContentsMargins(8, 6, 8, 7);
                for (int col = 0; col < 5; ++col) {
                    const int key = row * 5 + col;
                    addScaledSlider(form, argNames[col], -10000, 10000, qRound(model->channelRows[size_t(row)][size_t(col)] * 1000), 1000, 3,
                        QStringLiteral("0.000"), [this, model, row, col](double v) { model->channelRows[size_t(row)][size_t(col)] = v; refreshVideoFrame(); dirty = true; });
                }
                layout->addWidget(group);
            }
        } else if (selected == QStringLiteral("LAB Adjust")) {
            addScaledSlider(layout, QStringLiteral("Lightness"), 0, 200, qRound(model->labLightness * 100), 100, 2,
                QStringLiteral("1.00"), [this, model](double v) { model->labLightness = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Channel a"), -100, 100, qRound(model->labA * 100), 100, 2,
                QStringLiteral("0.00"), [this, model](double v) { model->labA = v; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Channel b"), -100, 100, qRound(model->labB * 100), 100, 2,
                QStringLiteral("0.00"), [this, model](double v) { model->labB = v; refreshVideoFrame(); dirty = true; });
            auto *invert = new QCheckBox(QStringLiteral("Invert luminance"));
            invert->setChecked(model->invertLuminance);
            layout->addWidget(invert);
            connect(invert, &QCheckBox::toggled, this, [this, model](bool value) { model->invertLuminance = value; refreshVideoFrame(); dirty = true; });
            addScaledSlider(layout, QStringLiteral("Desaturate"), 0, 100, qRound(model->labDesaturate * 100), 100, 2,
                QStringLiteral("0.00"), [this, model](double v) { model->labDesaturate = v; refreshVideoFrame(); dirty = true; });
        } else if (selected == QStringLiteral("Color Curves")) {
            auto *open = makeButton(QStringLiteral("Open Editor"), true);
            connect(open, &QPushButton::clicked, this, [this, model] { showColorCurvesEditor(model); });
            layout->addWidget(open);
        }
        effectList->addWidget(filter);
        connect(remove, &QPushButton::clicked, this, [this, filter, model] {
            undoStack->clear();
            filters.erase(std::remove(filters.begin(), filters.end(), model), filters.end());
            filter->deleteLater();
            refreshVideoFrame();
            dirty = true;
        });
    }

    void showColorCurvesEditor(const std::shared_ptr<VideoFilter> &model)
    {
        const auto original = model->curves;
        const bool originalSmooth = model->smoothCurves;
        auto working = original;
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Color Curves"));
        resizeDialogForPhone(dialog, QSize(820, 610));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("Color Curves"));
        auto *toolbar = new QHBoxLayout;
        toolbar->addWidget(label(QStringLiteral("Channel"), QStringLiteral("muted")));
        auto *channel = new QComboBox;
        channel->addItems({QStringLiteral("All"), QStringLiteral("Red"), QStringLiteral("Green"), QStringLiteral("Blue")});
        toolbar->addWidget(channel);
        auto *showAll = new QCheckBox(QStringLiteral("Show all channels"));
        showAll->setChecked(true);
        toolbar->addWidget(showAll);
        auto *smooth = new QCheckBox(QStringLiteral("Smooth Bezier curve"));
        smooth->setChecked(model->smoothCurves);
        toolbar->addWidget(smooth);
        toolbar->addStretch();
        layout->addLayout(toolbar);
        auto *graph = new ColorCurveWidget(&working);
        graph->setShowAll(true);
        graph->setSmooth(model->smoothCurves);
        layout->addWidget(graph, 1);
        auto *help = label(QStringLiteral("Choose a channel, then drag its points. Double-click the graph to add a point or double-click an existing point to remove it."), QStringLiteral("muted"));
        help->setWordWrap(true);
        layout->addWidget(help);
        connect(channel, &QComboBox::currentIndexChanged, graph, [graph](int value) { graph->setChannel(value); });
        connect(showAll, &QCheckBox::toggled, graph, [graph](bool value) { graph->setShowAll(value); });
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
        layout->addWidget(buttons);
        connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, &QDialog::accept);
        connect(buttons->button(QDialogButtonBox::Cancel), &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() == QDialog::Accepted) {
            model->curves = std::move(working);
            model->smoothCurves = smooth->isChecked();
            refreshVideoFrame();
            dirty = true;
        } else {
            model->curves = original;
            model->smoothCurves = originalSmooth;
            refreshVideoFrame();
        }
    }

    void showPanCropEditor(const std::shared_ptr<VideoFilter> &model)
    {
        if (sourceFrame.isNull()) {
            QMessageBox::information(this, QStringLiteral("No video frame"), QStringLiteral("Import and select a video before opening Pan/Crop."));
            return;
        }
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Pan/Crop editor"));
        resizeDialogForPhone(dialog, QSize(800, 590));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("Pan/Crop editor"));
        auto *preview = label(QString(), QStringLiteral("muted"));
        preview->setAlignment(Qt::AlignCenter);
        preview->setMinimumSize(isPhoneBuild() ? QSize(260, 180) : QSize(520, 310));
        preview->setStyleSheet(QStringLiteral("background:#0d120f;border:1px solid #27312c;border-radius:8px;"));
        layout->addWidget(preview, 1);
        auto *controls = new QGridLayout;
        layout->addLayout(controls);
        std::array<double, 5> values = {model->panCropAngle, model->cropLeft, model->cropRight, model->cropTop, model->cropBottom};
        const QString names[] = {QStringLiteral("Angle"), QStringLiteral("Crop left"), QStringLiteral("Crop right"), QStringLiteral("Crop top"), QStringLiteral("Crop bottom")};
        const double mins[] = {-180.0, 0.0, 0.0, 0.0, 0.0};
        const double maxs[] = {180.0, 0.45, 0.45, 0.45, 0.45};
        const int units[] = {1000, 1000, 1000, 1000, 1000};
        std::function<void()> updatePreview = [&] {
            VideoEffect effect;
            effect.type = QStringLiteral("Pan/Crop");
            effect.panCropAngle = values[0];
            effect.cropLeft = values[1]; effect.cropRight = values[2]; effect.cropTop = values[3]; effect.cropBottom = values[4];
            const QImage transformed = MediaEngine::applyVideoEffects(sourceFrame, {effect});
            preview->setPixmap(QPixmap::fromImage(transformed).scaled(preview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
        };
        for (int i = 0; i < 5; ++i) {
            controls->addWidget(label(names[i], QStringLiteral("muted")), i, 0);
            auto *slider = new QSlider(Qt::Horizontal);
            slider->setRange(qRound(mins[i] * units[i]), qRound(maxs[i] * units[i]));
            slider->setValue(qRound(values[size_t(i)] * units[i]));
            auto *number = new QDoubleSpinBox;
            number->setRange(mins[i], maxs[i]);
            number->setDecimals(3);
            number->setSingleStep(0.001);
            number->setKeyboardTracking(false);
            number->setValue(values[size_t(i)]);
            number->setMaximumWidth(100);
            connect(slider, &QSlider::valueChanged, &dialog, [&, i, slider, number](int value) {
                values[size_t(i)] = value / double(units[i]);
                const QSignalBlocker blocker(number);
                number->setValue(values[size_t(i)]);
                updatePreview();
            });
            connect(number, &QDoubleSpinBox::valueChanged, &dialog, [&, i, slider](double value) {
                values[size_t(i)] = value;
                const QSignalBlocker blocker(slider);
                slider->setValue(qRound(value * units[i]));
                updatePreview();
            });
            controls->addWidget(slider, i, 1);
            controls->addWidget(number, i, 2);
        }
        updatePreview();
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
        layout->addWidget(buttons);
        connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, &QDialog::accept);
        connect(buttons->button(QDialogButtonBox::Cancel), &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() == QDialog::Accepted) {
            model->panCropAngle = values[0];
            model->cropLeft = values[1]; model->cropRight = values[2]; model->cropTop = values[3]; model->cropBottom = values[4];
            refreshVideoFrame();
            dirty = true;
        }
    }

    void showGradientEditor(const std::shared_ptr<VideoFilter> &model)
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Gradient Map points"));
        resizeDialogForPhone(dialog, QSize(560, 390));
        auto *layout = new QVBoxLayout(&dialog);
        addPhoneDialogHeader(dialog, layout, QStringLiteral("Gradient Map"));
        layout->addWidget(label(QStringLiteral("Set each point's position and RGBA color. Colors interpolate between points."), QStringLiteral("muted")));
        auto *table = new QTableWidget(&dialog);
        table->setColumnCount(3);
        table->setHorizontalHeaderLabels({QStringLiteral("Position"), QStringLiteral("RGBA color"), QStringLiteral("Remove")});
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        table->verticalHeader()->hide();
        table->setMinimumHeight(isPhoneBuild() ? 120 : 180);
        layout->addWidget(table, 1);
        std::vector<GradientStop> working = model->gradient;
        if (working.size() < 2) working = {{0.0, QColor(0, 0, 0, 0)}, {0.5, QColor(0, 0, 0, 0)}, {1.0, QColor(0, 0, 0, 0)}};
        std::function<void()> rebuild;
        rebuild = [&] {
            table->setRowCount(0);
            table->setRowCount(int(working.size()));
            for (size_t i = 0; i < working.size(); ++i) {
                auto *position = new QDoubleSpinBox(table);
                position->setRange(0.0, 1.0);
                position->setDecimals(3);
                position->setSingleStep(0.001);
                position->setValue(working[i].position);
                table->setCellWidget(int(i), 0, position);
                connect(position, &QDoubleSpinBox::valueChanged, &dialog, [&, i](double value) { working[i].position = value; });
                auto *color = makeButton(working[i].color.name(QColor::HexArgb));
                color->setStyleSheet(QStringLiteral("text-align:left;background:%1;border:1px solid #53635a;").arg(working[i].color.name(QColor::HexArgb)));
                table->setCellWidget(int(i), 1, color);
                connect(color, &QPushButton::clicked, &dialog, [&, i, color] {
                    const QColor selected = QColorDialog::getColor(working[i].color, &dialog, QStringLiteral("Gradient point color"), QColorDialog::ShowAlphaChannel);
                    if (!selected.isValid()) return;
                    working[i].color = selected;
                    color->setText(selected.name(QColor::HexArgb));
                    color->setStyleSheet(QStringLiteral("text-align:left;background:%1;border:1px solid #53635a;").arg(selected.name(QColor::HexArgb)));
                });
                auto *remove = makeButton(QStringLiteral("×"));
                remove->setEnabled(working.size() > 2);
                table->setCellWidget(int(i), 2, remove);
                connect(remove, &QPushButton::clicked, &dialog, [&, i] {
                    if (working.size() <= 2) return;
                    working.erase(working.begin() + static_cast<std::ptrdiff_t>(i));
                    rebuild();
                });
                table->setRowHeight(int(i), 38);
            }
        };
        rebuild();
        auto *actions = new QHBoxLayout;
        auto *add = makeButton(QStringLiteral("＋ Add point"), true);
        actions->addWidget(add);
        actions->addStretch();
        layout->addLayout(actions);
        connect(add, &QPushButton::clicked, &dialog, [&] {
            const double position = working.empty() ? 0.5 : (working.back().position + 1.0) * 0.5;
            working.push_back({position, QColor(0, 0, 0, 0)});
            rebuild();
        });
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
        layout->addWidget(buttons);
        connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, &QDialog::accept);
        connect(buttons->button(QDialogButtonBox::Cancel), &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() == QDialog::Accepted) {
            std::stable_sort(working.begin(), working.end(), [](const GradientStop &a, const GradientStop &b) { return a.position < b.position; });
            model->gradient = std::move(working);
            refreshVideoFrame();
            dirty = true;
        }
    }

    QSlider *addSlider(QVBoxLayout *parent, const QString &name, int min, int max, int value, const QString &initial,
        std::function<void(double)> changed)
    {
        return addScaledSlider(parent, name, min, max, value, 100, 2, initial, std::move(changed));
    }

    QSlider *addScaledSlider(QVBoxLayout *parent, const QString &name, int min, int max, int value, int units,
        int decimals, const QString &initial, std::function<void(double)> changed)
    {
        auto *row = new QHBoxLayout;
        auto *title = label(name, QStringLiteral("muted"));
        row->addWidget(title);
        row->addStretch();
        auto *number = new QDoubleSpinBox;
        number->setRange(min / double(units), max / double(units));
        number->setDecimals(decimals);
        number->setSingleStep(1.0 / units);
        number->setKeyboardTracking(false);
        number->setValue(value / double(units));
        number->setMaximumWidth(92);
        row->addWidget(number);
        parent->addLayout(row);
        auto *slider = new QSlider(Qt::Horizontal);
        slider->setRange(min, max);
        slider->setValue(value);
        parent->addWidget(slider);
        auto previous = std::make_shared<double>(value / double(units));
        auto apply = [slider, number, changed, units, previous](double amount) {
            const QSignalBlocker sliderBlock(slider);
            slider->setValue(qRound(amount * units));
            const QSignalBlocker numberBlock(number);
            number->setValue(amount);
            *previous = amount;
            changed(amount);
        };
        connect(slider, &QSlider::valueChanged, this, [this, slider, number, name, units, apply, previous](int v) {
            const double amount = v / double(units);
            if (qFuzzyCompare(amount + 1.0, *previous + 1.0)) return;
            undoStack->push(new SliderCommand(QStringLiteral("Change %1").arg(name), slider, amount, apply, *previous));
            *previous = amount;
        });
        connect(number, &QDoubleSpinBox::valueChanged, slider, [slider, units](double amount) { slider->setValue(qRound(amount * units)); });
        Q_UNUSED(initial);
        return slider;
    }

    void refreshVideoFrame()
    {
        if (!videoCanvas || sourceFrame.isNull()) return;
        std::vector<VideoEffect> videoEffects;
        videoEffects.reserve(filters.size());
        for (const auto &filter : filters) videoEffects.push_back({filter->type, filter->hue, filter->saturation,
            filter->luminance, filter->blend, filter->amount, filter->scaleX, filter->scaleY, filter->proportional,
            filter->centerX, filter->centerY, filter->verticalWaves, filter->horizontalWaves,
            filter->verticalAmplitude, filter->horizontalAmplitude, filter->verticalPhase,
            filter->horizontalPhase, filter->angle, filter->background, filter->gradient,
            filter->panCropAngle, filter->cropLeft, filter->cropRight, filter->cropTop, filter->cropBottom,
            filter->flipHorizontal, filter->flipVertical, filter->tilesX, filter->tilesY, filter->shakeX, filter->shakeY,
            filter->shakeRotate, filter->shakeZoom, filter->scrollSpeedX, filter->scrollSpeedY, filter->scrollOffsetX,
            filter->scrollOffsetY, filter->channelNormalize, filter->channelRows, filter->labLightness, filter->labA,
            filter->labB, filter->invertLuminance, filter->labDesaturate, filter->curves, filter->smoothCurves});
        const QSize target = videoCanvas->size();
        const QSize renderSize = sourceFrame.size().scaled(target, Qt::KeepAspectRatio);
        const double timeSeconds = currentTimeUs / 1000000.0;
        if (simpli::GpuEffectRenderer::hasPixelEffects(videoEffects)) {
            if (!previewGpuAttempted) {
                previewGpuAttempted = true;
                previewGpu = simpli::GpuEffectRenderer::create();
            }
            if (previewGpu && simpli::GpuEffectRenderer::supports(videoEffects)) {
                const QImage rendered = previewGpu->render(sourceFrame, videoEffects, renderSize, timeSeconds);
                if (!rendered.isNull()) {
                    videoCanvas->setPixmap(QPixmap::fromImage(rendered));
                    videoCanvas->setText(QString());
                    return;
                }
                previewGpu.reset();
            }
            const quint64 requestId = ++previewRenderRequestId;
            const QImage frame = sourceFrame;
            auto *watcher = new QFutureWatcher<QImage>(this);
            connect(watcher, &QFutureWatcher<QImage>::finished, this, [this, watcher, requestId] {
                const QImage rendered = watcher->result();
                watcher->deleteLater();
                if (requestId != previewRenderRequestId || rendered.isNull()) return;
                videoCanvas->setPixmap(QPixmap::fromImage(rendered));
                videoCanvas->setText(QString());
            });
            watcher->setFuture(QtConcurrent::run([frame, videoEffects, renderSize, timeSeconds] {
                return MediaEngine::applyVideoEffects(frame, videoEffects, timeSeconds)
                    .scaled(renderSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            }));
            return;
        }
        videoCanvas->setPixmap(QPixmap::fromImage(sourceFrame).scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        videoCanvas->setText(QString());
    }

    double videoPlaybackRate() const
    {
        double rate = 1.0;
        for (const auto &filter : filters) if (filter->type == QStringLiteral("Slow Down")) rate *= filter->amount;
        return std::clamp(rate, 0.25, 4.0);
    }

    void refreshCurrentVideoFrame()
    {
        if (activeMediaPath.isEmpty()) return;
        if (!activeMediaInfo.hasVideo) return;
        requestVideoFrame(activeMediaPath, qRound64(currentTimeUs * videoPlaybackRate()));
    }

    bool maybeSave()
    {
        if (!dirty) return true;
        QMessageBox prompt(this);
        prompt.setIcon(QMessageBox::Warning);
        prompt.setWindowTitle(QStringLiteral("Unsaved project"));
        prompt.setText(QStringLiteral("Save changes to %1 before continuing?").arg(projectName));
        auto *save = prompt.addButton(QStringLiteral("Save"), QMessageBox::AcceptRole);
        auto *discard = prompt.addButton(QStringLiteral("Discard"), QMessageBox::DestructiveRole);
        prompt.addButton(QMessageBox::Cancel);
        prompt.setDefaultButton(qobject_cast<QPushButton *>(save));
        prompt.exec();
        if (prompt.clickedButton() == save) return saveProject();
        if (prompt.clickedButton() == discard) {
            dirty = false;
            return true;
        }
        return false;
    }

    bool saveProject()
    {
        const QString suffix = projectType == QStringLiteral("Effect compilation") ? QStringLiteral("efcomp")
            : (projectType == QStringLiteral("IHTX") ? QStringLiteral("ihtx") : QStringLiteral("ef"));
        QString path = projectFilePath;
        if (path.isEmpty()) {
            path = QFileDialog::getSaveFileName(this, QStringLiteral("Save project"), projectName + QStringLiteral(".") + suffix,
                QStringLiteral("SimpliFX project (*.%1);;All files (*)").arg(suffix), nullptr, fileDialogOptions());
        }
        if (path.isEmpty()) return false;
        if (QUrl(path).scheme() != QStringLiteral("content") && QFileInfo(path).suffix().isEmpty()) path += QStringLiteral(".") + suffix;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            QMessageBox::warning(this, QStringLiteral("Could not save project"), file.errorString());
            return false;
        }
        QDataStream stream(&file);
        stream.setVersion(QDataStream::Qt_6_0);
        stream << quint32(0x53465850) << quint16(14) << projectType << projectName;
        stream << quint32(importedClips.size());
        for (const ImportedClip &clip : importedClips) stream << clip.path << clip.start;
        stream << quint32(compilationEffectPaths.size());
        for (const QString &path : compilationEffectPaths) stream << path;
        stream << quint32(filters.size());
        for (const auto &filter : filters) {
            stream << filter->type << filter->hue << filter->saturation << filter->luminance
                << filter->blend << filter->amount << filter->scaleX << filter->scaleY << filter->proportional
                << filter->centerX << filter->centerY << filter->verticalWaves << filter->horizontalWaves
                << filter->verticalAmplitude << filter->horizontalAmplitude << filter->verticalPhase
                << filter->horizontalPhase << filter->angle << filter->background;
            stream << quint32(filter->gradient.size());
            for (const GradientStop &stop : filter->gradient) stream << stop.position << stop.color;
            stream << filter->panCropAngle << filter->cropLeft << filter->cropRight << filter->cropTop << filter->cropBottom
                << filter->flipHorizontal << filter->flipVertical;
            stream << filter->tilesX << filter->tilesY << filter->shakeX << filter->shakeY << filter->shakeRotate << filter->shakeZoom
                << filter->scrollSpeedX << filter->scrollSpeedY << filter->scrollOffsetX << filter->scrollOffsetY << filter->channelNormalize;
            for (const auto &row : filter->channelRows) for (double value : row) stream << value;
            stream << filter->labLightness << filter->labA << filter->labB << filter->invertLuminance << filter->labDesaturate << filter->smoothCurves;
            for (const auto &curve : filter->curves) {
                stream << quint32(curve.size());
                for (const CurvePoint &point : curve) stream << point.x << point.y;
            }
        }
        stream << (speedControl ? speedControl->value() : 100);
        stream << quint32(audioFilters.size());
        for (const auto &filter : audioFilters) {
            stream << filter->type << quint32(filter->pitches.size());
            for (double pitch : filter->pitches) stream << pitch;
            stream << qint32(filter->bits) << qint32(filter->downsample);
            stream << filter->vibratoGainDb << filter->vibratoSemitones << filter->vibratoFrequency << filter->vibratoBlend
                << quint32(filter->vibratoPoints.size());
            for (const CurvePoint &point : filter->vibratoPoints) stream << point.x << point.y;
        }
        file.flush();
        if (stream.status() != QDataStream::Ok || file.error() != QFileDevice::NoError) {
            QMessageBox::warning(this, QStringLiteral("Could not save project"), file.errorString().isEmpty()
                ? QStringLiteral("The project data could not be written.") : file.errorString());
            return false;
        }
        file.close();
        projectFilePath = path;
        projectName = QFileInfo(path).completeBaseName();
        if (projectTitle) projectTitle->setText(projectName);
        dirty = false;
        statusBar()->showMessage(QStringLiteral("Saved project · %1").arg(QFileInfo(path).fileName()));
        return true;
    }

    void saveProjectAs()
    {
        const QString previousPath = projectFilePath;
        projectFilePath.clear();
        if (!saveProject()) projectFilePath = previousPath;
    }

    void openProject()
    {
        if (dirty && !maybeSave()) return;
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Open SimpliFX project"), QString(),
            QStringLiteral("SimpliFX projects (*.ef *.efcomp *.ihtx);;All files (*)"), nullptr, fileDialogOptions());
        if (path.isEmpty()) return;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            QMessageBox::warning(this, QStringLiteral("Could not open project"), file.errorString());
            return;
        }
        QDataStream stream(&file);
        stream.setVersion(QDataStream::Qt_6_0);
        quint32 magic = 0, clipCount = 0;
        quint16 schema = 0;
        QString type, name;
        stream >> magic >> schema >> type >> name;
        if (stream.status() != QDataStream::Ok || magic != 0x53465850 || schema < 1 || schema > 14) {
            QMessageBox::warning(this, QStringLiteral("Unsupported project"), QStringLiteral("This is not a SimpliFX project format supported by this version."));
            return;
        }
        if (schema >= 2) stream >> clipCount;
        if (clipCount > 10000) stream.setStatus(QDataStream::ReadCorruptData);
        std::vector<ImportedClip> loadedClips;
        for (quint32 i = 0; i < clipCount && stream.status() == QDataStream::Ok; ++i) {
            QString sourcePath;
            double start = -1.0;
            stream >> sourcePath >> start;
            const MediaInfo info = MediaEngine::inspect(sourcePath);
            if (info.hasVideo || info.hasAudio) loadedClips.push_back({sourcePath, info, start});
        }
        QStringList loadedCompilationPaths;
        if (schema >= 8 && stream.status() == QDataStream::Ok) {
            quint32 pathCount = 0;
            stream >> pathCount;
            if (pathCount > 1000) stream.setStatus(QDataStream::ReadCorruptData);
            for (quint32 i = 0; i < pathCount && stream.status() == QDataStream::Ok; ++i) {
                QString effectPath;
                stream >> effectPath;
                loadedCompilationPaths << effectPath;
            }
        }
        std::vector<std::shared_ptr<VideoFilter>> loadedFilters;
        if (schema >= 3 && stream.status() == QDataStream::Ok) {
            quint32 filterCount = 0;
            stream >> filterCount;
            if (filterCount > 1000) stream.setStatus(QDataStream::ReadCorruptData);
            for (quint32 i = 0; i < filterCount && stream.status() == QDataStream::Ok; ++i) {
                auto filter = std::make_shared<VideoFilter>();
                stream >> filter->type >> filter->hue >> filter->saturation >> filter->luminance
                    >> filter->blend >> filter->amount >> filter->scaleX >> filter->scaleY >> filter->proportional;
                if (filter->type == QStringLiteral("Channel blend")) filter->type = QStringLiteral("Channel Blend");
                if (schema >= 5) stream >> filter->centerX >> filter->centerY;
                if (schema >= 6) stream >> filter->verticalWaves >> filter->horizontalWaves
                    >> filter->verticalAmplitude >> filter->horizontalAmplitude >> filter->verticalPhase
                    >> filter->horizontalPhase >> filter->angle >> filter->background;
                if (schema >= 7) {
                    quint32 stopCount = 0;
                    stream >> stopCount;
                    if (stopCount < 2 || stopCount > 256) { stream.setStatus(QDataStream::ReadCorruptData); break; }
                    filter->gradient.resize(stopCount);
                    for (GradientStop &stop : filter->gradient) stream >> stop.position >> stop.color;
                }
                if (schema >= 10) stream >> filter->panCropAngle >> filter->cropLeft >> filter->cropRight
                    >> filter->cropTop >> filter->cropBottom >> filter->flipHorizontal >> filter->flipVertical;
                if (schema == 10) skipDuplicatedSchema10CropFields(stream, *filter);
                if (schema >= 12) {
                    stream >> filter->tilesX >> filter->tilesY >> filter->shakeX >> filter->shakeY >> filter->shakeRotate >> filter->shakeZoom
                        >> filter->scrollSpeedX >> filter->scrollSpeedY >> filter->scrollOffsetX >> filter->scrollOffsetY >> filter->channelNormalize;
                    for (auto &row : filter->channelRows) for (double &value : row) stream >> value;
                }
                if (schema >= 13) {
                    stream >> filter->labLightness >> filter->labA >> filter->labB >> filter->invertLuminance >> filter->labDesaturate >> filter->smoothCurves;
                    for (auto &curve : filter->curves) {
                        quint32 pointCount = 0;
                        stream >> pointCount;
                        if (pointCount < 2 || pointCount > 4096) { stream.setStatus(QDataStream::ReadCorruptData); break; }
                        curve.resize(pointCount);
                        for (CurvePoint &point : curve) stream >> point.x >> point.y;
                    }
                }
                if (filter->type == QStringLiteral("HSL Adjust") || filter->type == QStringLiteral("Color Corrector (Secondary)")
                    || filter->type == QStringLiteral("Invert")
                    || filter->type == QStringLiteral("Swirl") || filter->type == QStringLiteral("Wave")
                    || filter->type == QStringLiteral("Mirror") || filter->type == QStringLiteral("Pinch/Punch")
                    || filter->type == QStringLiteral("Threshold") || filter->type == QStringLiteral("Gradient Map")
                    || filter->type == QStringLiteral("Pan/Crop") || filter->type == QStringLiteral("Dunaj Flip")
                    || filter->type == QStringLiteral("Slow Down") || filter->type == QStringLiteral("Tiles")
                    || filter->type == QStringLiteral("Shake") || filter->type == QStringLiteral("Scroll")
                    || filter->type == QStringLiteral("Channel Blend") || filter->type == QStringLiteral("LAB Adjust")
                    || filter->type == QStringLiteral("Color Curves")) loadedFilters.push_back(filter);
            }
        }
        int speed = 100, pitch = 0;
        if (schema >= 3 && stream.status() == QDataStream::Ok) {
            stream >> speed;
            if (schema == 3) stream >> pitch;
        }
        std::vector<std::shared_ptr<AudioFilter>> loadedAudioFilters;
        if (schema >= 4 && stream.status() == QDataStream::Ok) {
            quint32 audioFilterCount = 0;
            stream >> audioFilterCount;
            if (audioFilterCount > 1000) stream.setStatus(QDataStream::ReadCorruptData);
            for (quint32 i = 0; i < audioFilterCount && stream.status() == QDataStream::Ok; ++i) {
                auto filter = std::make_shared<AudioFilter>();
                quint32 pitchCount = 0;
                stream >> filter->type >> pitchCount;
                if (pitchCount == 0 || pitchCount > 128) { stream.setStatus(QDataStream::ReadCorruptData); break; }
                filter->pitches.resize(pitchCount);
                for (double &pitchValue : filter->pitches) stream >> pitchValue;
                if (schema >= 6) {
                    qint32 bits = 8, downsample = 1;
                    stream >> bits >> downsample;
                    filter->bits = qBound(1, int(bits), 16);
                    filter->downsample = qBound(1, int(downsample), 64);
                }
                if (schema >= 14) {
                    stream >> filter->vibratoGainDb >> filter->vibratoSemitones >> filter->vibratoFrequency >> filter->vibratoBlend;
                    quint32 pointCount = 0;
                    stream >> pointCount;
                    if (pointCount == 0 || pointCount > 4096) { stream.setStatus(QDataStream::ReadCorruptData); break; }
                    filter->vibratoPoints.resize(pointCount);
                    double lastX = -1.0;
                    for (CurvePoint &point : filter->vibratoPoints) {
                        stream >> point.x >> point.y;
                        if (point.x < 0.0 || point.x > 1.0 || point.y < -1.0 || point.y > 1.0 || point.x <= lastX) {
                            stream.setStatus(QDataStream::ReadCorruptData); break;
                        }
                        lastX = point.x;
                    }
                }
                if (filter->type == QStringLiteral("Multi Pitch") || filter->type == QStringLiteral("Bitcrusher")
                    || filter->type == QStringLiteral("Vibrato")) loadedAudioFilters.push_back(filter);
            }
        } else if (schema >= 3 && pitch != 0) {
            auto filter = std::make_shared<AudioFilter>();
            filter->type = QStringLiteral("Multi Pitch");
            filter->pitches = {pitch / 100.0};
            loadedAudioFilters.push_back(filter);
        }
        if (stream.status() != QDataStream::Ok) {
            QMessageBox::warning(this, QStringLiteral("Damaged project"), QStringLiteral("The project data could not be read."));
            return;
        }
        const QString savedSource = loadedClips.empty() ? QString() : loadedClips.front().path;
        if (type == QStringLiteral("IHTX")) {
            configureExistingIhtx(savedSource, loadedFilters, loadedAudioFilters);
            return;
        }
        if (type == QStringLiteral("Effect compilation")) {
            configureCompilation(loadedCompilationPaths, savedSource, loadedFilters, loadedAudioFilters);
            return;
        }
        projectType = type;
        projectName = name;
        projectFilePath = path;
        importedClips = std::move(loadedClips);
        filters = std::move(loadedFilters);
        audioFilters = std::move(loadedAudioFilters);
        compilationEffectPaths.clear();
        activeMediaPath.clear();
        dirty = false;
        buildEditor();
        if (speedControl) speedControl->setValue(speed);
        dirty = false;
        stack->setCurrentWidget(editor);
        if (!importedClips.empty()) selectMedia(importedClips.front().path);
        statusBar()->showMessage(QStringLiteral("Opened project · %1").arg(QFileInfo(path).fileName()));
    }

    void showSettings()
    {
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Settings"));
        dialog.setMinimumWidth(390);
        auto *layout = new QVBoxLayout(&dialog);
        layout->setContentsMargins(22, 20, 22, 18);
        layout->addWidget(label(QStringLiteral("Personalize SimpliFX")));
        layout->addWidget(label(QStringLiteral("Choose the accent color used across the workspace."), QStringLiteral("muted")));
        auto *form = new QFormLayout;
        auto *themeChoice = new QComboBox;
        for (const auto &option : themes) themeChoice->addItem(option.name);
        themeChoice->setCurrentText(theme.name);
        form->addRow(QStringLiteral("Color theme"), themeChoice);
        layout->addLayout(form);
        layout->addStretch();
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
        layout->addWidget(buttons);
        connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, &QDialog::accept);
        connect(buttons->button(QDialogButtonBox::Cancel), &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted) return;
        theme = themeFromName(themeChoice->currentText());
        settings->setValue(QStringLiteral("appearance/theme"), theme.name);
        setStyleSheet(appStyle(theme));
        if (editor) {
            const int index = stack->indexOf(editor);
            buildEditor();
            stack->setCurrentIndex(index);
        }
        statusBar()->showMessage(QStringLiteral("Theme updated · %1").arg(theme.name));
    }

    void showCredits()
    {
        QMessageBox::about(this, QStringLiteral("About SimpliFX"), QStringLiteral("<h2>SimpliFX</h2><p>A simple, open source video effects editor.</p><p>Built with C++, Qt 6, FFmpeg, and Signalsmith Stretch.</p><p>Video editor and app icon by AMTVE245.</p><p>Project inspiration and feature notes: README.md</p>"));
    }

    QVBoxLayout *mediaList = nullptr;
    QVBoxLayout *effectList = nullptr;
    QVBoxLayout *audioEffectList = nullptr;
    QLabel *videoCanvas = nullptr;
    QLabel *mediaEmptyHint = nullptr;
    QImage sourceFrame;
    std::unique_ptr<simpli::GpuEffectRenderer> previewGpu;
    bool previewGpuAttempted = false;
    quint64 previewRenderRequestId = 0;
    MediaInfo activeMediaInfo;
    QSlider *speedControl = nullptr;
    QPushButton *audioPlayButton = nullptr;
    QAudioSink *audioSink = nullptr;
    QBuffer *audioBuffer = nullptr;
    QPushButton *exportButton = nullptr;
    QString activeMediaPath;
    qint64 currentTimeUs = 0;
    QSlider *scrubber = nullptr;
    QLabel *timeLabel = nullptr;
    QPushButton *playVideoButton = nullptr;
    QTimer *playbackTimer = nullptr;
    QFutureWatcher<QImage> *videoFrameWatcher = nullptr;
    bool audioPreparing = false;
    quint64 audioPreparationRequestId = 0;
    QString requestedVideoPath;
    QString decodedVideoPath;
    qint64 requestedVideoTimestampUs = 0;
    qint64 decodedVideoTimestampUs = 0;
    TimelineWidget *timeline = nullptr;
    std::vector<ImportedClip> importedClips;
    std::vector<std::shared_ptr<VideoFilter>> filters;
    std::vector<std::shared_ptr<AudioFilter>> audioFilters;
};

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("SimpliFX"));
    QApplication::setOrganizationName(QStringLiteral("SimpliFX"));
    QApplication::setApplicationDisplayName(QStringLiteral("SimpliFX"));
    MainWindow window;
    window.show();
    return app.exec();
}
