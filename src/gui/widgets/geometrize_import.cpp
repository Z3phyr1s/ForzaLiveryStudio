#include "geometrize_import.h"

#include "gui_constants.h"
#include "image_io.h"
#include "matrix_math.h"
#include "multishape_geometrize.h"
#include "shape_geometry_store.h"
#include "shape_registry.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QSpinBox>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <mutex>
#include <utility>

namespace gui {

struct PreviewSyncState {
    double relZoom = 1.0; // 1.0 = fit to pane
    QPointF centerNorm{0.5, 0.5};
};

class ZoomablePreviewView final : public QWidget {
public:
    ZoomablePreviewView(std::shared_ptr<PreviewSyncState> sync,
                        std::function<void()> onSyncChanged,
                        QWidget *parent = nullptr)
        : QWidget(parent),
          sync_(std::move(sync)),
          onSyncChanged_(std::move(onSyncChanged)) {
        setMinimumSize(340, 260);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setFocusPolicy(Qt::ClickFocus);
        setCursor(Qt::OpenHandCursor);
    }

    void setImage(const QImage &image) {
        image_ = image;
        placeholder_.clear();
        update();
    }

    void setPlaceholder(const QString &text) {
        image_ = {};
        placeholder_ = text;
        update();
    }

    void refreshSync() {
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(31, 31, 31));

        if (image_.isNull()) {
            painter.setPen(QColor(176, 176, 176));
            painter.drawText(rect().adjusted(12, 12, -12, -12),
                             Qt::AlignCenter | Qt::TextWordWrap,
                             placeholder_.isEmpty() ? QStringLiteral("No image") : placeholder_);
            painter.setPen(QColor(68, 68, 68));
            painter.drawRect(rect().adjusted(0, 0, -1, -1));
            return;
        }

        const QRectF drawRect = computeDrawRect();
        painter.setClipRect(rect().adjusted(1, 1, -1, -1));

        // Subtle dark checkerboard behind image bounds to expose transparency cleanly.
        constexpr int kTile = 10;
        const QRectF clipped = drawRect.intersected(QRectF(rect()));
        if (!clipped.isEmpty()) {
            painter.fillRect(clipped, QColor(32, 32, 32));
            const int tx0 = static_cast<int>(std::floor(clipped.left() / kTile));
            const int tx1 = static_cast<int>(std::ceil(clipped.right() / kTile));
            const int ty0 = static_cast<int>(std::floor(clipped.top() / kTile));
            const int ty1 = static_cast<int>(std::ceil(clipped.bottom() / kTile));
            const QColor alt(44, 44, 44);
            for (int ty = ty0; ty < ty1; ++ty) {
                for (int tx = tx0; tx < tx1; ++tx) {
                    if (((tx + ty) & 1) != 0) {
                        painter.fillRect(QRectF(tx * kTile, ty * kTile, kTile, kTile).intersected(clipped), alt);
                    }
                }
            }
        }

        const double pxScale = drawRect.width() / std::max(1, image_.width());
        painter.setRenderHint(QPainter::SmoothPixmapTransform, pxScale < 1.5);
        painter.drawImage(drawRect, image_);

        painter.setPen(QColor(80, 80, 80));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(drawRect);
        painter.setClipping(false);
        painter.setPen(QColor(68, 68, 68));
        painter.drawRect(rect().adjusted(0, 0, -1, -1));
    }

    void wheelEvent(QWheelEvent *event) override {
        if (image_.isNull() || !sync_) {
            QWidget::wheelEvent(event);
            return;
        }
        const int deltaY = event->angleDelta().y();
        if (deltaY == 0) {
            return;
        }
        const QPointF cursor = event->position();
        const QRectF oldRect = computeDrawRect();
        if (oldRect.width() <= 1.0 || oldRect.height() <= 1.0) {
            return;
        }
        const double nx = (cursor.x() - oldRect.left()) / oldRect.width();
        const double ny = (cursor.y() - oldRect.top()) / oldRect.height();

        const double factor = std::pow(1.2, static_cast<double>(deltaY) / 120.0);
        const double newZoom = std::clamp(sync_->relZoom * factor, 0.25, 24.0);
        sync_->relZoom = newZoom;

        const double fit = baseFitScale();
        const double newW = image_.width() * fit * newZoom;
        const double newH = image_.height() * fit * newZoom;
        sync_->centerNorm.setX(std::clamp(nx - (cursor.x() - width() * 0.5) / std::max(1.0, newW), -0.15, 1.15));
        sync_->centerNorm.setY(std::clamp(ny - (cursor.y() - height() * 0.5) / std::max(1.0, newH), -0.15, 1.15));

        if (onSyncChanged_) {
            onSyncChanged_();
        }
        event->accept();
    }

    void mousePressEvent(QMouseEvent *event) override {
        if (!image_.isNull() && (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton)) {
            dragging_ = true;
            lastDragPos_ = event->position();
            setCursor(Qt::ClosedHandCursor);
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override {
        if (dragging_ && !image_.isNull() && sync_) {
            const QPointF cur = event->position();
            const QPointF delta = cur - lastDragPos_;
            lastDragPos_ = cur;
            const QRectF r = computeDrawRect();
            if (r.width() > 1.0 && r.height() > 1.0) {
                sync_->centerNorm.setX(std::clamp(sync_->centerNorm.x() - delta.x() / r.width(), -0.15, 1.15));
                sync_->centerNorm.setY(std::clamp(sync_->centerNorm.y() - delta.y() / r.height(), -0.15, 1.15));
                if (onSyncChanged_) {
                    onSyncChanged_();
                }
            }
            event->accept();
            return;
        }
        QWidget::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override {
        if (dragging_ && (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton)) {
            dragging_ = false;
            setCursor(Qt::OpenHandCursor);
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override {
        if (!image_.isNull() && sync_ && event->button() == Qt::LeftButton) {
            if (std::abs(sync_->relZoom - 1.0) < 0.05) {
                const QPointF cursor = event->position();
                const QRectF oldRect = computeDrawRect();
                const double nx = (cursor.x() - oldRect.left()) / std::max(1.0, oldRect.width());
                const double ny = (cursor.y() - oldRect.top()) / std::max(1.0, oldRect.height());
                sync_->relZoom = 3.0;
                sync_->centerNorm.setX(std::clamp(nx, 0.0, 1.0));
                sync_->centerNorm.setY(std::clamp(ny, 0.0, 1.0));
            } else {
                sync_->relZoom = 1.0;
                sync_->centerNorm = QPointF(0.5, 0.5);
            }
            if (onSyncChanged_) {
                onSyncChanged_();
            }
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

private:
    double baseFitScale() const {
        if (image_.isNull() || image_.width() <= 0 || image_.height() <= 0) {
            return 1.0;
        }
        const double availW = std::max(1.0, static_cast<double>(width() - 8));
        const double availH = std::max(1.0, static_cast<double>(height() - 8));
        return std::min(availW / static_cast<double>(image_.width()),
                        availH / static_cast<double>(image_.height()));
    }

    QRectF computeDrawRect() const {
        const double zoom = sync_ ? sync_->relZoom : 1.0;
        const QPointF center = sync_ ? sync_->centerNorm : QPointF(0.5, 0.5);
        const double scale = baseFitScale() * zoom;
        const double dw = image_.width() * scale;
        const double dh = image_.height() * scale;
        return QRectF(width() * 0.5 - center.x() * dw,
                      height() * 0.5 - center.y() * dh,
                      dw, dh);
    }

    std::shared_ptr<PreviewSyncState> sync_;
    std::function<void()> onSyncChanged_;
    QImage image_;
    QString placeholder_;
    bool dragging_ = false;
    QPointF lastDragPos_;
};

namespace {

constexpr quint16 kShapeSquare = 101;
constexpr quint16 kShapeCircle = 102;
constexpr quint16 kShapeTriangle = 103;
constexpr quint32 kFh6TypeCodeBase = 0x100000u;

// Half extents from assets/vector/shape_geometry.json.gz
constexpr double kSquareHalfWidth = 64.0;
constexpr double kSquareHalfHeight = 64.0;
constexpr double kCircleHalfWidth = 64.0;
constexpr double kCircleHalfHeight = 64.0;
constexpr double kTriangleHalfWidth = 64.00550842285156;
constexpr double kTriangleHalfHeight = 55.43040084838867;

constexpr char kEngineSetting[] = "geometrize/engine";
constexpr char kShapeSetSetting[] = "geometrize/shapeSet";
constexpr char kPresetSetting[] = "geometrize/preset";
constexpr char kExePathSetting[] = "geometrize/executablePath";
constexpr char kBackendSetting[] = "geometrize/backend";
constexpr char kMetricSetting[] = "geometrize/errorMetric";
constexpr char kBudgetSetting[] = "geometrize/budget";
constexpr char kMaxResSetting[] = "geometrize/maxResolution";
constexpr char kRandomSamplesSetting[] = "geometrize/randomSamples";
constexpr char kMutatedSamplesSetting[] = "geometrize/mutatedSamples";
constexpr char kAllowSkewSetting[] = "geometrize/allowSkew";
constexpr char kProtectAlphaSetting[] = "geometrize/protectAlpha";
constexpr char kDetailFocusSetting[] = "geometrize/detailFocus";
constexpr char kEdgeToleranceSetting[] = "geometrize/edgeTolerance";
constexpr char kMultiPrimitiveSetting[] = "geometrize/multiPrimitive";
constexpr char kForceOpaqueSetting[] = "geometrize/forceOpaque";
constexpr char kIncludeBackgroundSetting[] = "geometrize/includeBackground";

const ShapeGeometryStore *cachedGeometryStore(QString *error = nullptr) {
    static std::mutex mutex;
    static std::unique_ptr<ShapeGeometryStore> store;
    std::lock_guard<std::mutex> lock(mutex);
    if (!store) {
        auto loaded = std::make_unique<ShapeGeometryStore>();
        if (!loaded->loadDefault(error)) {
            return nullptr;
        }
        store = std::move(loaded);
    }
    return store.get();
}

QSizeF primitiveHalfExtents(quint16 shapeId) {
    switch (shapeId) {
    case kShapeSquare:
        return {kSquareHalfWidth, kSquareHalfHeight};
    case kShapeTriangle:
        return {kTriangleHalfWidth, kTriangleHalfHeight};
    case kShapeCircle:
        return {kCircleHalfWidth, kCircleHalfHeight};
    default:
        break;
    }
    if (const ShapeGeometryStore *store = cachedGeometryStore()) {
        if (const ShapeGeometry *geo = store->shape(shapeId)) {
            double maxAbsX = 0.0;
            double maxAbsY = 0.0;
            for (const ShapeTriangle &tri : geo->triangles) {
                for (const QPointF &p : {tri.p0, tri.p1, tri.p2}) {
                    maxAbsX = std::max(maxAbsX, std::abs(p.x()));
                    maxAbsY = std::max(maxAbsY, std::abs(p.y()));
                }
            }
            if (maxAbsX >= 1.0 && maxAbsY >= 1.0) {
                return {maxAbsX, maxAbsY};
            }
            if (geo->width >= 1.0 && geo->height >= 1.0) {
                return {geo->width * 0.5, geo->height * 0.5};
            }
        }
    }
    return {64.0, 64.0};
}

QString friendlyShapeLabel(quint16 shapeId) {
    const QString name = fls::detail::shapeName(shapeId);
    if (!name.isEmpty()) {
        return name;
    }
    switch (shapeId) {
    case kShapeSquare:
        return QStringLiteral("Square");
    case kShapeTriangle:
        return QStringLiteral("Triangle");
    case kShapeCircle:
    default:
        return QStringLiteral("Circle");
    }
}

quint8 clampChannel(int value) {
    return static_cast<quint8>(std::clamp(value, 0, 255));
}

bool parseFlexibleInt(const QJsonValue &value, qint64 *out) {
    if (value.isDouble()) {
        *out = static_cast<qint64>(std::llround(value.toDouble()));
        return true;
    }
    if (value.isString()) {
        const QString text = value.toString().trimmed();
        if (text.isEmpty()) {
            return false;
        }
        bool ok = false;
        const qint64 parsed = text.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)
            ? static_cast<qint64>(text.mid(2).toULongLong(&ok, 16))
            : text.toLongLong(&ok, 10);
        if (ok) {
            *out = parsed;
            return true;
        }
    }
    return false;
}

quint16 resolveTypeCodeShapeId(const QJsonObject &obj) {
    qint64 numeric = 0;
    for (const char *key : {"type_word", "typeWord", "shape_word", "shapeWord"}) {
        const QJsonValue val = obj.value(QLatin1String(key));
        if (!val.isUndefined() && parseFlexibleInt(val, &numeric) && numeric > 0) {
            return static_cast<quint16>(numeric & 0xFFFF);
        }
    }
    if (parseFlexibleInt(obj.value(QStringLiteral("type")), &numeric)
        && numeric >= static_cast<qint64>(kFh6TypeCodeBase)) {
        return static_cast<quint16>(numeric & 0xFFFF);
    }
    return 0;
}

QString buildCheckpointList(int budget) {
    if (budget <= 0) {
        return {};
    }
    const int step = budget <= 300 ? 50 : (budget <= 1200 ? 100 : 200);
    QStringList items;
    for (int n = step; n < budget; n += step) {
        items.push_back(QString::number(n));
    }
    items.push_back(QString::number(budget));
    return items.join(QLatin1Char(','));
}

int parseCheckpointStep(const QString &fileName, const QString &stem) {
    const QString prefix = stem + QLatin1Char('.');
    const QString suffix = QStringLiteral(".json");
    if (!fileName.startsWith(prefix, Qt::CaseInsensitive)
        || !fileName.endsWith(suffix, Qt::CaseInsensitive)) {
        return -1;
    }
    const QString middle = fileName.mid(prefix.size(), fileName.size() - prefix.size() - suffix.size());
    bool ok = false;
    const int step = middle.toInt(&ok);
    return ok ? step : -1;
}

int parsePreviewStep(const QString &fileName, const QString &stem) {
    const QString prefix = stem + QLatin1Char('.');
    const QString suffix = QStringLiteral(".png");
    if (!fileName.startsWith(prefix, Qt::CaseInsensitive)
        || !fileName.endsWith(suffix, Qt::CaseInsensitive)) {
        return -1;
    }
    const QString middle = fileName.mid(prefix.size(), fileName.size() - prefix.size() - suffix.size());
    bool ok = false;
    const int step = middle.toInt(&ok);
    return ok ? step : -1;
}

} // namespace

QString defaultGeometrizeExecutablePath() {
    const QString configured = QSettings().value(QLatin1String(kExePathSetting)).toString().trimmed();
    if (!configured.isEmpty() && QFileInfo(configured).isFile()) {
        return configured;
    }

    const QString exeName =
#ifdef Q_OS_WIN
        QStringLiteral("forza-painter-geometrize-c.exe");
#else
        QStringLiteral("forza-painter-geometrize-c");
#endif
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir(appDir).filePath(exeName),
        QDir(appDir).filePath(QStringLiteral("tools/") + exeName),
        QDir(appDir).filePath(QStringLiteral("../../forza-painter-geometrize-gpu-c/c/") + exeName),
        QDir::current().filePath(QStringLiteral("../forza-painter-geometrize-gpu-c/c/") + exeName),
    };
    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.isFile()) {
            return info.absoluteFilePath();
        }
    }
    return configured;
}

bool parseGeometrizeJson(const QByteArray &jsonBytes,
                         GeometrizeImportData *outData,
                         QString *error,
                         const QSize &fallbackSize) {
    if (outData == nullptr) {
        return false;
    }
    *outData = {};

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error != nullptr) {
            *error = QStringLiteral("Invalid Geometrize JSON: %1").arg(parseError.errorString());
        }
        return false;
    }

    const QJsonValue shapesValue = doc.object().value(QStringLiteral("shapes"));
    if (!shapesValue.isArray()) {
        if (error != nullptr) {
            *error = QStringLiteral("Geometrize JSON does not contain a 'shapes' array.");
        }
        return false;
    }

    const QJsonArray shapesArray = shapesValue.toArray();
    double inferredWidth = 0.0;
    double inferredHeight = 0.0;
    bool hasExactBounds = false;
    GeometrizeImportData result;
    QSet<quint16> uniqueIds;
    result.shapes.reserve(shapesArray.size());

    for (int i = 0; i < shapesArray.size(); ++i) {
        const QJsonValue entryValue = shapesArray.at(i);
        if (!entryValue.isObject()) {
            continue;
        }
        const QJsonObject obj = entryValue.toObject();
        const int type = obj.value(QStringLiteral("type")).toInt(-1);
        const quint16 typeCodeId = resolveTypeCodeShapeId(obj);
        const QJsonArray data = obj.value(QStringLiteral("data")).toArray();
        const QJsonArray color = obj.value(QStringLiteral("color")).toArray();
        if (color.size() < 3) {
            continue;
        }

        const quint8 r = clampChannel(color.at(0).toInt(255));
        const quint8 g = clampChannel(color.at(1).toInt(255));
        const quint8 b = clampChannel(color.at(2).toInt(255));
        const quint8 a = color.size() >= 4 ? clampChannel(color.at(3).toInt(255)) : 255;

        GeometrizeShape shape;
        shape.colorBgra = {b, g, r, a};
        shape.skew = obj.value(QStringLiteral("skew")).toDouble(0.0);
        if (!std::isfinite(shape.skew)) {
            shape.skew = 0.0;
        }
        shape.isBackground = (i == 0 && type == 1 && typeCodeId == 0 && data.size() == 4);

        if (typeCodeId != 0 && data.size() >= 4) {
            // forza-painter-fh6 full-shape / type-code JSON: [cx, cy, rx, ry, theta?]
            shape.shapeId = typeCodeId;
            shape.cx = data.at(0).toDouble();
            shape.cy = data.at(1).toDouble();
            shape.rx = std::abs(data.at(2).toDouble());
            shape.ry = std::abs(data.at(3).toDouble());
            shape.thetaDeg = data.size() >= 5 ? data.at(4).toDouble() : 0.0;
        } else if (type == 1 && data.size() == 4) {
            // Axis-aligned rectangle [x0, y0, x1, y1] (used for background shape in Geometrize)
            const double x0 = data.at(0).toDouble();
            const double y0 = data.at(1).toDouble();
            const double x1 = data.at(2).toDouble();
            const double y1 = data.at(3).toDouble();
            if (shape.isBackground && x0 == 0.0 && y0 == 0.0 && x1 > 0.0 && y1 > 0.0) {
                inferredWidth = x1;
                inferredHeight = y1;
                hasExactBounds = true;
            } else if (!hasExactBounds) {
                inferredWidth = std::max(inferredWidth, std::max(x0, x1));
                inferredHeight = std::max(inferredHeight, std::max(y0, y1));
            }
            shape.shapeId = kShapeSquare;
            shape.cx = (x0 + x1) * 0.5;
            shape.cy = (y0 + y1) * 0.5;
            shape.rx = std::abs(x1 - x0) * 0.5;
            shape.ry = std::abs(y1 - y0) * 0.5;
            shape.thetaDeg = 0.0;
        } else if (type == 0 && data.size() >= 5) {
            shape.shapeId = kShapeSquare;
            shape.cx = data.at(0).toDouble();
            shape.cy = data.at(1).toDouble();
            shape.rx = std::abs(data.at(2).toDouble());
            shape.ry = std::abs(data.at(3).toDouble());
            shape.thetaDeg = data.at(4).toDouble();
        } else if (type == 2 && data.size() >= 5) {
            shape.shapeId = kShapeTriangle;
            shape.cx = data.at(0).toDouble();
            shape.cy = data.at(1).toDouble();
            shape.rx = std::abs(data.at(2).toDouble());
            shape.ry = std::abs(data.at(3).toDouble());
            shape.thetaDeg = data.at(4).toDouble();
        } else if (type == 8 && data.size() >= 4) {
            shape.shapeId = kShapeCircle;
            shape.cx = data.at(0).toDouble();
            shape.cy = data.at(1).toDouble();
            shape.rx = std::abs(data.at(2).toDouble());
            shape.ry = std::abs(data.at(3).toDouble());
            shape.thetaDeg = 0.0;
        } else if (type == 16 && data.size() >= 5) {
            shape.shapeId = kShapeCircle;
            shape.cx = data.at(0).toDouble();
            shape.cy = data.at(1).toDouble();
            shape.rx = std::abs(data.at(2).toDouble());
            shape.ry = std::abs(data.at(3).toDouble());
            shape.thetaDeg = data.at(4).toDouble();
        } else {
            continue;
        }

        if (!std::isfinite(shape.cx) || !std::isfinite(shape.cy)
            || !std::isfinite(shape.rx) || !std::isfinite(shape.ry)
            || !std::isfinite(shape.thetaDeg)) {
            continue;
        }
        if (shape.rx <= 0.0 || shape.ry <= 0.0) {
            continue;
        }
        if (shape.colorBgra[ColorByteAlpha] == 0) {
            continue;
        }
        if (!hasExactBounds) {
            inferredWidth = std::max(inferredWidth, shape.cx + shape.rx);
            inferredHeight = std::max(inferredHeight, shape.cy + shape.ry);
        }
        uniqueIds.insert(shape.shapeId);
        result.shapes.push_back(shape);
    }

    if (inferredWidth > 0.0 && inferredHeight > 0.0) {
        result.imageSize = QSize(std::max(1, static_cast<int>(std::lround(inferredWidth))),
                                 std::max(1, static_cast<int>(std::lround(inferredHeight))));
    } else if (fallbackSize.isValid()) {
        result.imageSize = fallbackSize;
    } else {
        result.imageSize = QSize(1024, 1024);
    }
    result.uniqueShapesUsed = uniqueIds.size();

    if (result.shapes.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("No importable visible shapes found in Geometrize JSON.");
        }
        return false;
    }

    *outData = std::move(result);
    return true;
}

bool parseGeometrizeJsonFile(const QString &path,
                             GeometrizeImportData *outData,
                             QString *error,
                             const QSize &fallbackSize) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("Could not open JSON file: %1").arg(path);
        }
        return false;
    }
    return parseGeometrizeJson(file.readAll(), outData, error, fallbackSize);
}

fls::Matrix3 geometrizeShapeWorldMatrix(const GeometrizeShape &shape,
                                        const QSize &sourceImageSize,
                                        const fls::Matrix3 &imageLocalToWorld,
                                        const QSizeF &targetLocalSize) {
    const double imgW = std::max(1.0, static_cast<double>(sourceImageSize.width()));
    const double imgH = std::max(1.0, static_cast<double>(sourceImageSize.height()));
    const double dstW = targetLocalSize.width() > 0.0 ? targetLocalSize.width() : imgW;
    const double dstH = targetLocalSize.height() > 0.0 ? targetLocalSize.height() : imgH;

    const QSizeF half = (shape.halfW > 0.0 && shape.halfH > 0.0)
        ? QSizeF(shape.halfW, shape.halfH)
        : primitiveHalfExtents(shape.shapeId);
    const double sx = shape.rx / half.width();
    const double sy = shape.ry / half.height();

    const double rad = shape.thetaDeg * kPi / 180.0;
    const double c = std::cos(rad);
    const double s = std::sin(rad);

    // Shape-local (Y-up) -> Geometrize top-down image pixel space (Y-down):
    //   sx2 = sx * lx + skew * sy * ly,  sy2 = sy * ly
    //   ux = sx2,  uy = -sy2
    //   dx = cos*ux - sin*uy =  cos*sx*lx + (cos*skew + sin)*sy*ly
    //   dy = sin*ux + cos*uy =  sin*sx*lx + (sin*skew - cos)*sy*ly
    const fls::Matrix3 shapeToImage = fls::affine(
        c * sx, (c * shape.skew + s) * sy, shape.cx,
        s * sx, (s * shape.skew - c) * sy, shape.cy);

    // Geometrize image pixel space -> centered Y-up guide local space.
    const fls::Matrix3 imageToLocal = fls::affine(
        dstW / imgW, 0.0, -dstW * 0.5,
        0.0, -dstH / imgH, dstH * 0.5);

    return fls::detail::multiply(
        imageLocalToWorld,
        fls::detail::multiply(imageToLocal, shapeToImage));
}

std::unique_ptr<fls::scene::Group> buildGeometrizeGroup(
    const GeometrizeImportData &data,
    const QString &groupName,
    const fls::Matrix3 &targetLocalToWorld,
    const QSizeF &targetLocalSize,
    bool includeBackground,
    QSet<QString> *outShapeIds) {
    auto group = std::make_unique<fls::scene::Group>();
    group->id = QStringLiteral("group_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    group->name = groupName.isEmpty() ? QStringLiteral("Geometrize") : groupName;

    if (outShapeIds != nullptr) {
        outShapeIds->reserve(data.shapes.size());
    }
    for (const GeometrizeShape &item : data.shapes) {
        if (item.isBackground && !includeBackground) {
            continue;
        }
        auto shape = std::make_unique<fls::scene::Shape>();
        shape->id = QStringLiteral("layer_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        shape->name = item.isBackground
            ? QStringLiteral("Background")
            : friendlyShapeLabel(item.shapeId);
        shape->setVectorShape(item.shapeId);
        const fls::Matrix3 world = geometrizeShapeWorldMatrix(
            item, data.imageSize, targetLocalToWorld, targetLocalSize);
        shape->transform = fls::decomposeTransform2D(world);
        shape->color = item.colorBgra;
        shape->opacity = static_cast<double>(item.colorBgra[ColorByteAlpha]) / 255.0;
        if (outShapeIds != nullptr) {
            outShapeIds->insert(shape->id);
        }
        group->append(std::move(shape));
    }
    return group;
}

GeometrizeImportDialog::GeometrizeImportDialog(Request request, QWidget *parent)
    : QDialog(parent),
      request_(std::move(request)),
      sourceImage_(request_.sourceImage),
      sourceImagePath_(request_.initialImagePath) {
    setWindowTitle(QStringLiteral("Image to Vinyl (Multi-Shape GPU)"));
    resize(1040, 760);

    process_ = new QProcess(this);
    process_->setProcessChannelMode(QProcess::MergedChannels);
    connect(process_, &QProcess::readyReadStandardOutput,
            this, &GeometrizeImportDialog::handleProcessOutput);
    connect(process_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this, &GeometrizeImportDialog::handleProcessFinished);

    previewTimer_ = new QTimer(this);
    previewTimer_->setInterval(350);
    connect(previewTimer_, &QTimer::timeout,
            this, &GeometrizeImportDialog::refreshLivePreview);

    QSettings settings;

    auto *rootLayout = new QVBoxLayout(this);

    auto *topRow = new QHBoxLayout();
    rootLayout->addLayout(topRow, 1);

    // Left panel: synchronized zoomable previews
    previewSync_ = std::make_shared<PreviewSyncState>();
    auto onSyncChanged = [this]() {
        if (originalPreviewView_ != nullptr) {
            originalPreviewView_->refreshSync();
        }
        if (generatedPreviewView_ != nullptr) {
            generatedPreviewView_->refreshSync();
        }
        updateZoomReadout();
    };

    auto *previewContainer = new QWidget(this);
    auto *previewOuterLayout = new QVBoxLayout(previewContainer);
    previewOuterLayout->setContentsMargins(0, 0, 0, 0);

    auto *previewLayout = new QHBoxLayout();
    previewLayout->setContentsMargins(0, 0, 0, 0);

    auto makePreviewBox = [previewContainer, this, onSyncChanged](const QString &title, ZoomablePreviewView **outView) {
        auto *box = new QGroupBox(title, previewContainer);
        auto *boxLayout = new QVBoxLayout(box);
        auto *view = new ZoomablePreviewView(previewSync_, onSyncChanged, box);
        view->setPlaceholder(QStringLiteral("No image"));
        boxLayout->addWidget(view, 1);
        *outView = view;
        return box;
    };

    previewLayout->addWidget(makePreviewBox(QStringLiteral("Original"), &originalPreviewView_), 1);
    previewLayout->addWidget(makePreviewBox(QStringLiteral("Live Preview"), &generatedPreviewView_), 1);
    previewOuterLayout->addLayout(previewLayout, 1);

    auto *zoomBar = new QHBoxLayout();
    zoomBar->setContentsMargins(0, 2, 0, 0);
    auto *zoomHint = new QLabel(QStringLiteral("Wheel: zoom  |  Drag: pan  |  Double-click: 3x / Fit  (synced)"), previewContainer);
    zoomHint->setStyleSheet(QStringLiteral("color: #9a9a9a;"));
    auto *zoomOutBtn = new QPushButton(QStringLiteral("-"), previewContainer);
    zoomOutBtn->setFixedWidth(28);
    zoomReadoutLabel_ = new QLabel(QStringLiteral("100% (Fit)"), previewContainer);
    zoomReadoutLabel_->setMinimumWidth(78);
    zoomReadoutLabel_->setAlignment(Qt::AlignCenter);
    auto *zoomInBtn = new QPushButton(QStringLiteral("+"), previewContainer);
    zoomInBtn->setFixedWidth(28);
    auto *zoom2Btn = new QPushButton(QStringLiteral("200%"), previewContainer);
    auto *zoom4Btn = new QPushButton(QStringLiteral("400%"), previewContainer);
    auto *zoomFitBtn = new QPushButton(QStringLiteral("Fit"), previewContainer);
    zoomBar->addWidget(zoomHint);
    zoomBar->addStretch(1);
    zoomBar->addWidget(zoomOutBtn);
    zoomBar->addWidget(zoomReadoutLabel_);
    zoomBar->addWidget(zoomInBtn);
    zoomBar->addWidget(zoom2Btn);
    zoomBar->addWidget(zoom4Btn);
    zoomBar->addWidget(zoomFitBtn);
    previewOuterLayout->addLayout(zoomBar);

    connect(zoomOutBtn, &QPushButton::clicked, this, [this]() { applyPreviewZoom(previewSync_->relZoom / 1.35); });
    connect(zoomInBtn, &QPushButton::clicked, this, [this]() { applyPreviewZoom(previewSync_->relZoom * 1.35); });
    connect(zoom2Btn, &QPushButton::clicked, this, [this]() { applyPreviewZoom(2.0); });
    connect(zoom4Btn, &QPushButton::clicked, this, [this]() { applyPreviewZoom(4.0); });
    connect(zoomFitBtn, &QPushButton::clicked, this, [this]() { resetPreviewView(); });

    topRow->addWidget(previewContainer, 1);

    // Right panel: settings
    auto *settingsGroup = new QGroupBox(QStringLiteral("Generation Settings"), this);
    settingsGroup->setMinimumWidth(330);
    auto *form = new QFormLayout(settingsGroup);

    engineCombo_ = new QComboBox(settingsGroup);
    if (multiShapeVulkanAvailable()) {
        engineCombo_->addItem(QStringLiteral("Built-in Multi-Shape Forza (Vulkan)"), QStringLiteral("builtin"));
    }
    engineCombo_->addItem(QStringLiteral("External forza-painter-geometrize-c.exe"), QStringLiteral("external"));
    const QString savedEngine = settings.value(QLatin1String(kEngineSetting), QStringLiteral("builtin")).toString();
    const int engineIdx = engineCombo_->findData(savedEngine);
    engineCombo_->setCurrentIndex(engineIdx >= 0 ? engineIdx : 0);
    form->addRow(QStringLiteral("Engine:"), engineCombo_);

    shapeSetLabel_ = new QLabel(QStringLiteral("Forza Shape Set:"), settingsGroup);
    shapeSetCombo_ = new QComboBox(settingsGroup);
    shapeSetCombo_->addItem(QStringLiteral("Clean Curves + Gradients (recommended)"),
                            static_cast<int>(MultiShapePreset::CurvesAndGradients));
    shapeSetCombo_->addItem(QStringLiteral("Compact + Curves (95 shapes)"),
                            static_cast<int>(MultiShapePreset::CompactCurves));
    shapeSetCombo_->addItem(QStringLiteral("Primitives (40 shapes)"),
                            static_cast<int>(MultiShapePreset::Primitives));
    shapeSetCombo_->addItem(QStringLiteral("Gradient Shapes Only (120)"),
                            static_cast<int>(MultiShapePreset::GradientsOnly));
    shapeSetCombo_->addItem(QStringLiteral("All Graphic Shapes (560)"),
                            static_cast<int>(MultiShapePreset::AllGraphics));
    shapeSetCombo_->addItem(QStringLiteral("Ellipses Only (classic)"),
                            static_cast<int>(MultiShapePreset::EllipsesOnly));
    const int savedShapeSet = settings.value(QLatin1String(kShapeSetSetting),
                                             static_cast<int>(MultiShapePreset::CurvesAndGradients)).toInt();
    const int shapeSetIdx = shapeSetCombo_->findData(savedShapeSet);
    shapeSetCombo_->setCurrentIndex(shapeSetIdx >= 0 ? shapeSetIdx : 0);
    form->addRow(shapeSetLabel_, shapeSetCombo_);

    presetLabel_ = new QLabel(QStringLiteral("Quality Preset:"), settingsGroup);
    presetCombo_ = new QComboBox(settingsGroup);
    presetCombo_->addItem(QStringLiteral("Fast (4k / 1.5k / 512px)"), QStringLiteral("fast"));
    presetCombo_->addItem(QStringLiteral("Balanced (16k / 4k / 768px)"), QStringLiteral("balanced"));
    presetCombo_->addItem(QStringLiteral("High (48k / 8k / 1024px)"), QStringLiteral("high"));
    presetCombo_->addItem(QStringLiteral("Ultra (120k / 16k / 1400px)"), QStringLiteral("ultra"));
    presetCombo_->addItem(QStringLiteral("Custom"), QStringLiteral("custom"));
    const QString savedPreset = settings.value(QLatin1String(kPresetSetting), QStringLiteral("balanced")).toString();
    const int presetIdx = presetCombo_->findData(savedPreset);
    presetCombo_->setCurrentIndex(presetIdx >= 0 ? presetIdx : 1);
    form->addRow(presetLabel_, presetCombo_);

    exeLabel_ = new QLabel(QStringLiteral("Generator EXE:"), settingsGroup);
    exeRow_ = new QWidget(settingsGroup);
    auto *exeLayout = new QHBoxLayout(exeRow_);
    exeLayout->setContentsMargins(0, 0, 0, 0);
    exePathEdit_ = new QLineEdit(defaultGeometrizeExecutablePath(), exeRow_);
    exePathEdit_->setPlaceholderText(QStringLiteral("Path to forza-painter-geometrize-c.exe"));
    exeBrowseButton_ = new QPushButton(QStringLiteral("..."), exeRow_);
    exeBrowseButton_->setFixedWidth(30);
    exeLayout->addWidget(exePathEdit_, 1);
    exeLayout->addWidget(exeBrowseButton_);
    form->addRow(exeLabel_, exeRow_);

    auto *imageRow = new QWidget(settingsGroup);
    auto *imageLayout = new QHBoxLayout(imageRow);
    imageLayout->setContentsMargins(0, 0, 0, 0);
    imagePathEdit_ = new QLineEdit(sourceImagePath_, imageRow);
    imagePathEdit_->setReadOnly(true);
    imagePathEdit_->setPlaceholderText(request_.usingGuidePlacement
        ? QStringLiteral("Using selected guide layer")
        : QStringLiteral("Choose an image file..."));
    imageBrowseButton_ = new QPushButton(QStringLiteral("..."), imageRow);
    imageBrowseButton_->setFixedWidth(30);
    imageLayout->addWidget(imagePathEdit_, 1);
    imageLayout->addWidget(imageBrowseButton_);
    form->addRow(QStringLiteral("Source Image:"), imageRow);

    backendLabel_ = new QLabel(QStringLiteral("GPU Backend:"), settingsGroup);
    backendCombo_ = new QComboBox(settingsGroup);
    backendCombo_->addItem(QStringLiteral("Vulkan (recommended)"), QStringLiteral("vulkan"));
    backendCombo_->addItem(QStringLiteral("OpenCL"), QStringLiteral("opencl"));
    const QString savedBackend = settings.value(QLatin1String(kBackendSetting), QStringLiteral("vulkan")).toString();
    const int backendIndex = backendCombo_->findData(savedBackend);
    backendCombo_->setCurrentIndex(backendIndex >= 0 ? backendIndex : 0);
    form->addRow(backendLabel_, backendCombo_);

    metricLabel_ = new QLabel(QStringLiteral("Error Metric:"), settingsGroup);
    metricCombo_ = new QComboBox(settingsGroup);
    metricCombo_->addItem(QStringLiteral("MSE (faster)"), QStringLiteral("mse"));
    metricCombo_->addItem(QStringLiteral("SSIM (detail-aware)"), QStringLiteral("ssim"));
    const QString savedMetric = settings.value(QLatin1String(kMetricSetting), QStringLiteral("mse")).toString();
    const int metricIndex = metricCombo_->findData(savedMetric);
    metricCombo_->setCurrentIndex(metricIndex >= 0 ? metricIndex : 0);
    form->addRow(metricLabel_, metricCombo_);

    budgetSpin_ = new QSpinBox(settingsGroup);
    budgetSpin_->setRange(1, 10000);
    int defaultBudget = settings.value(QLatin1String(kBudgetSetting), 1000).toInt();
    if (request_.hasSectionLimit) {
        const int remaining = std::max(0, request_.sectionMaxShapes - request_.sectionUsedShapes);
        if (remaining > 0) {
            defaultBudget = std::min(defaultBudget, remaining);
        }
    }
    budgetSpin_->setValue(std::clamp(defaultBudget, 1, 10000));
    form->addRow(QStringLiteral("Shape Budget:"), budgetSpin_);

    budgetInfoLabel_ = new QLabel(settingsGroup);
    budgetInfoLabel_->setWordWrap(true);
    if (request_.hasSectionLimit) {
        const int remaining = request_.sectionMaxShapes - request_.sectionUsedShapes;
        budgetInfoLabel_->setText(
            remaining > 0
                ? QStringLiteral("Active section: %1 / %2 used (%3 remaining).")
                      .arg(request_.sectionUsedShapes)
                      .arg(request_.sectionMaxShapes)
                      .arg(remaining)
                : QStringLiteral("Warning: active section is at or over limit (%1 / %2).")
                      .arg(request_.sectionUsedShapes)
                      .arg(request_.sectionMaxShapes));
    } else {
        budgetInfoLabel_->setText(QStringLiteral("Standalone group (no section limit)."));
    }
    form->addRow(QString(), budgetInfoLabel_);

    maxResSpin_ = new QSpinBox(settingsGroup);
    maxResSpin_->setRange(64, 4096);
    maxResSpin_->setSingleStep(64);
    maxResSpin_->setValue(std::clamp(settings.value(QLatin1String(kMaxResSetting), 768).toInt(), 64, 4096));
    form->addRow(QStringLiteral("Max Resolution:"), maxResSpin_);

    randomSamplesSpin_ = new QSpinBox(settingsGroup);
    randomSamplesSpin_->setRange(256, 200000);
    randomSamplesSpin_->setSingleStep(1000);
    randomSamplesSpin_->setValue(std::clamp(settings.value(QLatin1String(kRandomSamplesSetting), 16000).toInt(), 256, 200000));
    form->addRow(QStringLiteral("Random Samples:"), randomSamplesSpin_);

    mutatedSamplesSpin_ = new QSpinBox(settingsGroup);
    mutatedSamplesSpin_->setRange(0, 50000);
    mutatedSamplesSpin_->setSingleStep(500);
    mutatedSamplesSpin_->setValue(std::clamp(settings.value(QLatin1String(kMutatedSamplesSetting), 4000).toInt(), 0, 50000));
    form->addRow(QStringLiteral("Hill-Climb Samples:"), mutatedSamplesSpin_);

    seedSpin_ = new QSpinBox(settingsGroup);
    seedSpin_->setRange(0, 2147483647);
    seedSpin_->setSpecialValueText(QStringLiteral("Random"));
    seedSpin_->setValue(0);
    form->addRow(QStringLiteral("Seed:"), seedSpin_);

    allowSkewCheck_ = new QCheckBox(QStringLiteral("Allow skew transform"), settingsGroup);
    allowSkewCheck_->setChecked(settings.value(QLatin1String(kAllowSkewSetting), true).toBool());
    form->addRow(QString(), allowSkewCheck_);

    protectAlphaCheck_ = new QCheckBox(QStringLiteral("Strict edges && canvas bounds (no bleed)"), settingsGroup);
    protectAlphaCheck_->setChecked(settings.value(QLatin1String(kProtectAlphaSetting), true).toBool());
    form->addRow(QString(), protectAlphaCheck_);

    detailFocusLabel_ = new QLabel(QStringLiteral("Detail Focus:"), settingsGroup);
    detailFocusCombo_ = new QComboBox(settingsGroup);
    detailFocusCombo_->addItem(QStringLiteral("Balanced (recommended)"), 0.0);
    detailFocusCombo_->addItem(QStringLiteral("Sharp Edges (Anime / Logo)"), 1.0);
    detailFocusCombo_->addItem(QStringLiteral("Ultra Sharp Edges"), 1.5);
    const double savedFocus = settings.value(QLatin1String(kDetailFocusSetting), 0.0).toDouble();
    int focusIdx = detailFocusCombo_->findData(savedFocus);
    detailFocusCombo_->setCurrentIndex(focusIdx >= 0 ? focusIdx : 0);
    form->addRow(detailFocusLabel_, detailFocusCombo_);

    edgeToleranceLabel_ = new QLabel(QStringLiteral("Edge Tolerance:"), settingsGroup);
    edgeToleranceCombo_ = new QComboBox(settingsGroup);
    edgeToleranceCombo_->addItem(QStringLiteral("Strict (3% max bleed)"), 0.03);
    edgeToleranceCombo_->addItem(QStringLiteral("Balanced (6% max bleed)"), 0.06);
    edgeToleranceCombo_->addItem(QStringLiteral("Relaxed (12% max bleed)"), 0.12);
    const double savedTol = settings.value(QLatin1String(kEdgeToleranceSetting), 0.06).toDouble();
    int tolIdx = edgeToleranceCombo_->findData(savedTol);
    edgeToleranceCombo_->setCurrentIndex(tolIdx >= 0 ? tolIdx : 1);
    form->addRow(edgeToleranceLabel_, edgeToleranceCombo_);

    multiPrimitiveCheck_ = new QCheckBox(QStringLiteral("Square + Circle + Triangle"), settingsGroup);
    multiPrimitiveCheck_->setChecked(settings.value(QLatin1String(kMultiPrimitiveSetting), true).toBool());
    form->addRow(QString(), multiPrimitiveCheck_);

    forceOpaqueCheck_ = new QCheckBox(QStringLiteral("Force opaque shapes"), settingsGroup);
    forceOpaqueCheck_->setChecked(settings.value(QLatin1String(kForceOpaqueSetting), false).toBool());
    form->addRow(QString(), forceOpaqueCheck_);

    includeBackgroundCheck_ = new QCheckBox(QStringLiteral("Include background rectangle"), settingsGroup);
    includeBackgroundCheck_->setChecked(settings.value(QLatin1String(kIncludeBackgroundSetting), true).toBool());
    form->addRow(QString(), includeBackgroundCheck_);

    topRow->addWidget(settingsGroup);

    // Progress & status
    progressBar_ = new QProgressBar(this);
    progressBar_->setRange(0, budgetSpin_->value());
    progressBar_->setValue(0);
    rootLayout->addWidget(progressBar_);

    statusLabel_ = new QLabel(
        request_.usingGuidePlacement
            ? QStringLiteral("Ready. Generated Forza shapes will align exactly with the selected guide layer.")
            : QStringLiteral("Ready. Choose an image and click Generate, or load an existing JSON."),
        this);
    statusLabel_->setWordWrap(true);
    rootLayout->addWidget(statusLabel_);

    // Action buttons
    auto *buttonRow = new QHBoxLayout();
    generateButton_ = new QPushButton(QStringLiteral("Generate"), this);
    stopButton_ = new QPushButton(QStringLiteral("Stop && Keep"), this);
    loadJsonButton_ = new QPushButton(QStringLiteral("Load JSON..."), this);
    insertButton_ = new QPushButton(QStringLiteral("Insert Shapes"), this);
    cancelButton_ = new QPushButton(QStringLiteral("Cancel"), this);
    insertButton_->setEnabled(false);
    stopButton_->setEnabled(false);
    generateButton_->setDefault(true);

    buttonRow->addWidget(generateButton_);
    buttonRow->addWidget(stopButton_);
    buttonRow->addWidget(loadJsonButton_);
    buttonRow->addStretch(1);
    buttonRow->addWidget(insertButton_);
    buttonRow->addWidget(cancelButton_);
    rootLayout->addLayout(buttonRow);

    connect(engineCombo_, qOverload<int>(&QComboBox::currentIndexChanged),
            this, [this](int) { updateEngineUi(); });
    connect(presetCombo_, qOverload<int>(&QComboBox::currentIndexChanged),
            this, &GeometrizeImportDialog::applyQualityPreset);
    connect(exeBrowseButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::browseExecutable);
    connect(imageBrowseButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::browseImage);
    connect(generateButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::startGeneration);
    connect(stopButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::stopGeneration);
    connect(loadJsonButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::loadExistingJson);
    connect(insertButton_, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancelButton_, &QPushButton::clicked, this, &GeometrizeImportDialog::reject);

    updateEngineUi();
    updateImageLabels();
    updateControlStates(false);
}

GeometrizeImportDialog::~GeometrizeImportDialog() {
    shutdownWorkers();
}

bool GeometrizeImportDialog::isBuiltInEngine() const {
    return engineCombo_->currentData().toString() == QStringLiteral("builtin");
}

void GeometrizeImportDialog::updateEngineUi() {
    const bool builtIn = isBuiltInEngine();
    shapeSetLabel_->setVisible(builtIn);
    shapeSetCombo_->setVisible(builtIn);
    presetLabel_->setVisible(builtIn);
    presetCombo_->setVisible(builtIn);
    allowSkewCheck_->setVisible(builtIn);
    protectAlphaCheck_->setVisible(builtIn);
    detailFocusLabel_->setVisible(builtIn);
    detailFocusCombo_->setVisible(builtIn);
    edgeToleranceLabel_->setVisible(builtIn);
    edgeToleranceCombo_->setVisible(builtIn);

    exeLabel_->setVisible(!builtIn);
    exeRow_->setVisible(!builtIn);
    backendLabel_->setVisible(!builtIn);
    backendCombo_->setVisible(!builtIn);
    metricLabel_->setVisible(!builtIn);
    metricCombo_->setVisible(!builtIn);
    multiPrimitiveCheck_->setVisible(!builtIn);
}

void GeometrizeImportDialog::applyQualityPreset(int) {
    const QString preset = presetCombo_->currentData().toString();
    if (preset == QStringLiteral("fast")) {
        randomSamplesSpin_->setValue(4000);
        mutatedSamplesSpin_->setValue(1500);
        maxResSpin_->setValue(512);
    } else if (preset == QStringLiteral("balanced")) {
        randomSamplesSpin_->setValue(16000);
        mutatedSamplesSpin_->setValue(4000);
        maxResSpin_->setValue(768);
    } else if (preset == QStringLiteral("high")) {
        randomSamplesSpin_->setValue(48000);
        mutatedSamplesSpin_->setValue(8000);
        maxResSpin_->setValue(1024);
    } else if (preset == QStringLiteral("ultra")) {
        randomSamplesSpin_->setValue(120000);
        mutatedSamplesSpin_->setValue(16000);
        maxResSpin_->setValue(1400);
    }
}

void GeometrizeImportDialog::shutdownWorkers() {
    closingDialog_ = true;
    previewTimer_->stop();
    if (workerCancel_) {
        workerCancel_->store(true, std::memory_order_relaxed);
    }
    if (workerThread_ != nullptr) {
        workerThread_->wait(10000);
        delete workerThread_;
        workerThread_ = nullptr;
    }
    if (process_ != nullptr && process_->state() != QProcess::NotRunning) {
        process_->kill();
        process_->waitForFinished(3000);
    }
}

QString GeometrizeImportDialog::resultName() const {
    if (!request_.name.trimmed().isEmpty()) {
        return request_.name.trimmed();
    }
    const QString base = QFileInfo(sourceImagePath_).completeBaseName();
    return base.isEmpty() ? QStringLiteral("Image") : base;
}

bool GeometrizeImportDialog::includeBackground() const {
    return includeBackgroundCheck_->isChecked();
}

void GeometrizeImportDialog::closeEvent(QCloseEvent *event) {
    shutdownWorkers();
    QDialog::closeEvent(event);
}

void GeometrizeImportDialog::reject() {
    shutdownWorkers();
    QDialog::reject();
}

void GeometrizeImportDialog::savePreferences() const {
    QSettings settings;
    settings.setValue(QLatin1String(kEngineSetting), engineCombo_->currentData().toString());
    settings.setValue(QLatin1String(kShapeSetSetting), shapeSetCombo_->currentData().toInt());
    settings.setValue(QLatin1String(kPresetSetting), presetCombo_->currentData().toString());
    settings.setValue(QLatin1String(kExePathSetting), exePathEdit_->text().trimmed());
    settings.setValue(QLatin1String(kBackendSetting), backendCombo_->currentData().toString());
    settings.setValue(QLatin1String(kMetricSetting), metricCombo_->currentData().toString());
    settings.setValue(QLatin1String(kBudgetSetting), budgetSpin_->value());
    settings.setValue(QLatin1String(kMaxResSetting), maxResSpin_->value());
    settings.setValue(QLatin1String(kRandomSamplesSetting), randomSamplesSpin_->value());
    settings.setValue(QLatin1String(kMutatedSamplesSetting), mutatedSamplesSpin_->value());
    settings.setValue(QLatin1String(kAllowSkewSetting), allowSkewCheck_->isChecked());
    settings.setValue(QLatin1String(kProtectAlphaSetting), protectAlphaCheck_->isChecked());
    settings.setValue(QLatin1String(kDetailFocusSetting), detailFocusCombo_->currentData().toDouble());
    settings.setValue(QLatin1String(kEdgeToleranceSetting), edgeToleranceCombo_->currentData().toDouble());
    settings.setValue(QLatin1String(kMultiPrimitiveSetting), multiPrimitiveCheck_->isChecked());
    settings.setValue(QLatin1String(kForceOpaqueSetting), forceOpaqueCheck_->isChecked());
    settings.setValue(QLatin1String(kIncludeBackgroundSetting), includeBackgroundCheck_->isChecked());
}

void GeometrizeImportDialog::browseExecutable() {
    const QString startDir = QFileInfo(exePathEdit_->text().trimmed()).absolutePath();
    const QString picked = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Select forza-painter-geometrize executable"),
        startDir,
#ifdef Q_OS_WIN
        QStringLiteral("Executables (*.exe);;All files (*.*)")
#else
        QStringLiteral("All files (*)")
#endif
    );
    if (!picked.isEmpty()) {
        exePathEdit_->setText(picked);
        savePreferences();
    }
}

void GeometrizeImportDialog::browseImage() {
    const QString startDir = sourceImagePath_.isEmpty()
        ? QDir::homePath()
        : QFileInfo(sourceImagePath_).absolutePath();
    const QString picked = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Select Source Image"),
        startDir,
        imageDialogFilter());
    if (picked.isEmpty()) {
        return;
    }
    QByteArray format;
    QString error;
    const QImage image = readGuideImage(picked, &format, &error);
    if (image.isNull()) {
        QMessageBox::critical(this, QStringLiteral("Image load failed"),
                              error.isEmpty() ? QStringLiteral("Could not read image.") : error);
        return;
    }
    sourceImage_ = image;
    sourceImagePath_ = picked;
    request_.name = QFileInfo(picked).completeBaseName();
    request_.usingGuidePlacement = false;
    request_.targetLocalSize = QSizeF(image.width(), image.height());
    request_.targetLocalToWorld = fls::affine(1.0, 0.0, request_.targetLocalToWorld.m[0][2],
                                              0.0, 1.0, request_.targetLocalToWorld.m[1][2]);
    imagePathEdit_->setText(picked);
    updateImageLabels();
    statusLabel_->setText(QStringLiteral("Loaded %1 (%2 x %3). Ready to generate.")
                              .arg(QFileInfo(picked).fileName())
                              .arg(image.width())
                              .arg(image.height()));
}

void GeometrizeImportDialog::loadExistingJson() {
    const QString startDir = sourceImagePath_.isEmpty()
        ? QDir::homePath()
        : QFileInfo(sourceImagePath_).absolutePath();
    const QString picked = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Load Geometrize / FH6 Type-Code JSON"),
        startDir,
        QStringLiteral("JSON files (*.json);;All files (*.*)"));
    if (picked.isEmpty()) {
        return;
    }
    loadResultFromPath(picked, false);
}

void GeometrizeImportDialog::loadResultFromPath(const QString &jsonPath, bool acceptOnSuccess) {
    QString error;
    GeometrizeImportData data;
    const QSize fallback = sourceImage_.isNull() ? QSize() : sourceImage_.size();
    if (!parseGeometrizeJsonFile(jsonPath, &data, &error, fallback)) {
        QMessageBox::critical(this, QStringLiteral("JSON Import Error"), error);
        return;
    }
    resultData_ = std::move(data);
    insertButton_->setEnabled(true);
    const int bgCount = (!resultData_.shapes.isEmpty() && resultData_.shapes.front().isBackground) ? 1 : 0;
    const int effectiveCount = resultData_.shapes.size() - bgCount;
    statusLabel_->setText(
        QStringLiteral("Loaded %1 shapes (+%2 background, %3 unique Forza shapes) from %4.")
            .arg(effectiveCount)
            .arg(bgCount)
            .arg(resultData_.uniqueShapesUsed)
            .arg(QFileInfo(jsonPath).fileName()));
    if (acceptOnSuccess) {
        accept();
    }
}

void GeometrizeImportDialog::updateImageLabels() {
    if (!sourceImage_.isNull()) {
        originalPreviewView_->setImage(sourceImage_);
    } else {
        originalPreviewView_->setPlaceholder(QStringLiteral("No image selected"));
    }
    if (!latestPreviewImage_.isNull()) {
        generatedPreviewView_->setImage(latestPreviewImage_);
    }
    updateZoomReadout();
}

void GeometrizeImportDialog::updatePreviewPixmap(const QImage &image) {
    if (image.isNull()) {
        return;
    }
    latestPreviewImage_ = image;
    generatedPreviewView_->setImage(image);
}

void GeometrizeImportDialog::applyPreviewZoom(double newZoom) {
    if (!previewSync_) {
        return;
    }
    previewSync_->relZoom = std::clamp(newZoom, 0.25, 24.0);
    originalPreviewView_->refreshSync();
    generatedPreviewView_->refreshSync();
    updateZoomReadout();
}

void GeometrizeImportDialog::resetPreviewView() {
    if (!previewSync_) {
        return;
    }
    previewSync_->relZoom = 1.0;
    previewSync_->centerNorm = QPointF(0.5, 0.5);
    originalPreviewView_->refreshSync();
    generatedPreviewView_->refreshSync();
    updateZoomReadout();
}

void GeometrizeImportDialog::updateZoomReadout() {
    if (zoomReadoutLabel_ == nullptr || !previewSync_) {
        return;
    }
    const int pct = static_cast<int>(std::lround(previewSync_->relZoom * 100.0));
    zoomReadoutLabel_->setText(std::abs(previewSync_->relZoom - 1.0) < 0.02
        ? QStringLiteral("100% (Fit)")
        : QStringLiteral("%1%").arg(pct));
}

void GeometrizeImportDialog::updateControlStates(bool running) {
    engineCombo_->setEnabled(!running);
    shapeSetCombo_->setEnabled(!running);
    presetCombo_->setEnabled(!running);
    exePathEdit_->setEnabled(!running);
    exeBrowseButton_->setEnabled(!running);
    imageBrowseButton_->setEnabled(!running);
    backendCombo_->setEnabled(!running);
    metricCombo_->setEnabled(!running);
    budgetSpin_->setEnabled(!running);
    maxResSpin_->setEnabled(!running);
    randomSamplesSpin_->setEnabled(!running);
    mutatedSamplesSpin_->setEnabled(!running);
    seedSpin_->setEnabled(!running);
    allowSkewCheck_->setEnabled(!running);
    protectAlphaCheck_->setEnabled(!running);
    detailFocusCombo_->setEnabled(!running);
    edgeToleranceCombo_->setEnabled(!running);
    multiPrimitiveCheck_->setEnabled(!running);
    forceOpaqueCheck_->setEnabled(!running);
    includeBackgroundCheck_->setEnabled(!running);
    generateButton_->setEnabled(!running);
    stopButton_->setEnabled(running);
    loadJsonButton_->setEnabled(!running);
    if (running) {
        insertButton_->setEnabled(false);
    }
}

void GeometrizeImportDialog::startGeneration() {
    if (sourceImage_.isNull()) {
        QMessageBox::warning(this, QStringLiteral("No source image"),
                             QStringLiteral("Choose a source image or select a guide layer first."));
        return;
    }
    savePreferences();
    if (isBuiltInEngine()) {
        startBuiltInGeneration();
    } else {
        startExternalGeneration();
    }
}

void GeometrizeImportDialog::startBuiltInGeneration() {
    activeBudget_ = budgetSpin_->value();
    resultData_ = {};
    lastShapeCount_ = 0;
    latestPreviewImage_ = {};
    generatedPreviewView_->setPlaceholder(QStringLiteral("Building Forza shape atlas & starting Vulkan GPU..."));

    progressBar_->setRange(0, activeBudget_);
    progressBar_->setValue(0);
    statusLabel_->setText(QStringLiteral("Loading Forza shapes and initializing Vulkan GPU..."));
    builtInRunning_ = true;
    updateControlStates(true);

    MultiShapeOptions opts;
    opts.sourceImage = sourceImage_;
    opts.preset = static_cast<MultiShapePreset>(shapeSetCombo_->currentData().toInt());
    opts.maxShapes = activeBudget_;
    opts.maxResolution = maxResSpin_->value();
    opts.randomSamples = randomSamplesSpin_->value();
    opts.mutatedSamples = mutatedSamplesSpin_->value();
    opts.seed = seedSpin_->value();
    opts.allowSkew = allowSkewCheck_->isChecked();
    opts.forceOpaque = forceOpaqueCheck_->isChecked();
    opts.includeBackground = includeBackgroundCheck_->isChecked();
    opts.protectTransparency = protectAlphaCheck_->isChecked();
    opts.edgeWeight = static_cast<float>(detailFocusCombo_->currentData().toDouble());
    opts.maxSpillRatio = static_cast<float>(edgeToleranceCombo_->currentData().toDouble());

    workerCancel_ = std::make_shared<std::atomic_bool>(false);
    const auto cancelToken = workerCancel_;
    QPointer<GeometrizeImportDialog> guard(this);

    workerThread_ = QThread::create([guard, opts, cancelToken]() {
        QString loadError;
        const ShapeGeometryStore *store = cachedGeometryStore(&loadError);
        if (store == nullptr) {
            QMetaObject::invokeMethod(guard.data(), [guard, loadError]() {
                if (!guard) return;
                guard->builtInRunning_ = false;
                if (guard->workerThread_ != nullptr) {
                    guard->workerThread_->wait();
                    delete guard->workerThread_;
                    guard->workerThread_ = nullptr;
                }
                guard->updateControlStates(false);
                QMessageBox::critical(guard.data(), QStringLiteral("Shape Geometry Error"),
                                      loadError.isEmpty()
                                          ? QStringLiteral("Could not load shape_geometry.json.gz.")
                                          : loadError);
            }, Qt::QueuedConnection);
            return;
        }

        MultiShapeOutput output;
        QString error;
        const bool ok = runMultiShapeGeometrize(
            opts,
            *store,
            cancelToken.get(),
            [guard](const MultiShapeProgress &prog) {
                if (!guard) {
                    return;
                }
                QMetaObject::invokeMethod(guard.data(), [guard, prog]() {
                    if (!guard || guard->closingDialog_) {
                        return;
                    }
                    guard->lastShapeCount_ = prog.step;
                    guard->progressBar_->setValue(std::clamp(prog.step, 0, guard->progressBar_->maximum()));
                    guard->statusLabel_->setText(
                        QStringLiteral("[%1/%2] %3 unique shapes · %4 ms/shape · %5 (%6)")
                            .arg(prog.step)
                            .arg(prog.total)
                            .arg(prog.uniqueShapesUsed)
                            .arg(prog.msPerShape, 0, 'f', 1)
                            .arg(friendlyShapeLabel(prog.latestShapeId))
                            .arg(prog.deviceName));
                    if (!prog.preview.isNull()) {
                        guard->updatePreviewPixmap(prog.preview);
                    }
                }, Qt::QueuedConnection);
            },
            &output,
            &error);

        QMetaObject::invokeMethod(guard.data(), [guard, ok, output = std::move(output), error]() mutable {
            if (!guard) {
                return;
            }
            guard->builtInRunning_ = false;
            if (guard->workerThread_ != nullptr) {
                guard->workerThread_->wait();
                delete guard->workerThread_;
                guard->workerThread_ = nullptr;
            }
            if (guard->closingDialog_) {
                return;
            }
            guard->updateControlStates(false);
            if (!ok) {
                QMessageBox::critical(guard.data(), QStringLiteral("Multi-Shape GPU Failed"),
                                      error.isEmpty() ? QStringLiteral("Vulkan generation failed.") : error);
                guard->statusLabel_->setText(error);
                return;
            }

            GeometrizeImportData converted;
            converted.imageSize = output.imageSize;
            converted.uniqueShapesUsed = output.uniqueShapesUsed;
            converted.shapes.reserve(output.shapes.size());
            for (const MultiShapeResultItem &item : output.shapes) {
                GeometrizeShape s;
                s.shapeId = item.shapeId;
                s.cx = item.cx;
                s.cy = item.cy;
                s.rx = item.rx;
                s.ry = item.ry;
                s.halfW = item.halfW;
                s.halfH = item.halfH;
                s.thetaDeg = item.thetaDeg;
                s.skew = item.skew;
                s.colorBgra = item.colorBgra;
                s.isBackground = item.isBackground;
                converted.shapes.push_back(s);
            }
            guard->resultData_ = std::move(converted);
            if (!output.finalPreview.isNull()) {
                guard->updatePreviewPixmap(output.finalPreview);
            }
            const int bgCount = (!guard->resultData_.shapes.isEmpty()
                                 && guard->resultData_.shapes.front().isBackground) ? 1 : 0;
            const int effectiveCount = guard->resultData_.shapes.size() - bgCount;
            guard->insertButton_->setEnabled(effectiveCount + bgCount > 0);
            if (!output.cancelled) {
                guard->progressBar_->setValue(guard->progressBar_->maximum());
            }
            guard->statusLabel_->setText(
                QStringLiteral("%1 %2 shapes (+%3 bg) using %4 unique Forza shapes in %5s on %6. Click \"Insert Shapes\".")
                    .arg(output.cancelled ? QStringLiteral("Stopped early — kept") : QStringLiteral("Done! Generated"))
                    .arg(effectiveCount)
                    .arg(bgCount)
                    .arg(output.uniqueShapesUsed)
                    .arg(output.elapsedMs / 1000.0, 0, 'f', 1)
                    .arg(output.deviceName));
        }, Qt::QueuedConnection);
    });
    workerThread_->start();
}

void GeometrizeImportDialog::startExternalGeneration() {
    const QString exePath = exePathEdit_->text().trimmed();
    if (exePath.isEmpty() || !QFileInfo(exePath).isFile()) {
        QMessageBox::warning(this, QStringLiteral("Generator not found"),
                             QStringLiteral("Select forza-painter-geometrize-c.exe first."));
        return;
    }

    tempDir_ = std::make_unique<QTemporaryDir>();
    if (!tempDir_->isValid()) {
        QMessageBox::critical(this, QStringLiteral("Temporary directory error"),
                              QStringLiteral("Could not create a temporary working directory."));
        return;
    }

    const QString inputPng = tempDir_->filePath(QStringLiteral("input.png"));
    if (!sourceImage_.convertToFormat(QImage::Format_RGBA8888).save(inputPng, "PNG")) {
        QMessageBox::critical(this, QStringLiteral("Image export error"),
                              QStringLiteral("Could not write temporary PNG for the generator."));
        return;
    }

    activeBudget_ = budgetSpin_->value();
    const int previewEvery = std::clamp(activeBudget_ / 40, 10, 50);
    const QString iniPath = tempDir_->filePath(QStringLiteral("geometrize.ini"));
    QFile iniFile(iniPath);
    if (!iniFile.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        QMessageBox::critical(this, QStringLiteral("Settings error"),
                              QStringLiteral("Could not write temporary generator settings file."));
        return;
    }
    QTextStream out(&iniFile);
    out << "description = FLS Geometrize run\n"
        << "maxPreviewSize = 1024\n"
        << "maxResolution = " << maxResSpin_->value() << "\n"
        << "maxThreads = 0\n"
        << "mutatedSamples = " << mutatedSamplesSpin_->value() << "\n"
        << "randomSamples = " << randomSamplesSpin_->value() << "\n"
        << "forceOpaqueShapes = " << (forceOpaqueCheck_->isChecked() ? "true" : "false") << "\n"
        << "enableMultiPrimitiveShapes = " << (multiPrimitiveCheck_->isChecked() ? "true" : "false") << "\n"
        << "posterizeLevels = 20\n"
        << "previewEvery = " << previewEvery << "\n"
        << "saveEvery = " << previewEvery << "\n"
        << "saveAt = " << buildCheckpointList(activeBudget_) << "\n"
        << "stopAt = " << activeBudget_ << "\n"
        << "enableProgressiveSampling = false\n"
        << "errorGridSize = 64\n"
        << "errorMetric = " << metricCombo_->currentData().toString() << "\n"
        << "ssimWeight = 0.5\n";
    iniFile.close();

    runOutputBase_ = tempDir_->filePath(QStringLiteral("output.json"));
    runPreviewPath_ = tempDir_->filePath(QStringLiteral("preview.png"));
    lastPreviewPath_.clear();
    runLogBuffer_.clear();
    resultData_ = {};
    lastShapeCount_ = 0;
    stoppingForKeep_ = false;
    latestPreviewImage_ = {};
    generatedPreviewView_->setPlaceholder(QStringLiteral("Starting GPU generator..."));

    progressBar_->setRange(0, activeBudget_);
    progressBar_->setValue(0);
    statusLabel_->setText(QStringLiteral("Launching %1 (%2)...")
                              .arg(QFileInfo(exePath).fileName(),
                                   backendCombo_->currentData().toString()));
    updateControlStates(true);

    QStringList args;
    args << QStringLiteral("--backend") << backendCombo_->currentData().toString()
         << QStringLiteral("--settings") << iniPath
         << QStringLiteral("--output") << runOutputBase_
         << QStringLiteral("--preview") << runPreviewPath_;
    if (seedSpin_->value() > 0) {
        args << QStringLiteral("--seed") << QString::number(seedSpin_->value());
    }
    args << inputPng;

    process_->setWorkingDirectory(QFileInfo(exePath).absolutePath());
    process_->start(exePath, args);
    if (!process_->waitForStarted(5000)) {
        updateControlStates(false);
        QMessageBox::critical(this, QStringLiteral("Launch failed"),
                              QStringLiteral("Could not start generator: %1").arg(process_->errorString()));
        return;
    }
    previewTimer_->start();
}

void GeometrizeImportDialog::stopGeneration() {
    if (builtInRunning_ && workerCancel_) {
        stoppingForKeep_ = true;
        stopButton_->setEnabled(false);
        statusLabel_->setText(QStringLiteral("Stopping after current shape and keeping all generated shapes..."));
        workerCancel_->store(true, std::memory_order_relaxed);
        return;
    }
    if (process_ == nullptr || process_->state() == QProcess::NotRunning) {
        return;
    }
    stoppingForKeep_ = true;
    stopButton_->setEnabled(false);
    statusLabel_->setText(QStringLiteral("Stopping and looking for the latest saved checkpoint..."));
    process_->kill();
}

void GeometrizeImportDialog::handleProcessOutput() {
    const QString chunk = QString::fromLocal8Bit(process_->readAllStandardOutput());
    runLogBuffer_ += chunk;
    if (runLogBuffer_.size() > 65536) {
        runLogBuffer_ = runLogBuffer_.right(32768);
    }

    static const QRegularExpression kStepRe(QStringLiteral(R"(\[(\d+)/(\d+)\]\s+(.+))"));
    const QStringList lines = chunk.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QRegularExpressionMatch match = kStepRe.match(line);
        if (match.hasMatch()) {
            const int step = match.captured(1).toInt();
            const int total = match.captured(2).toInt();
            if (total > 0 && progressBar_->maximum() != total) {
                progressBar_->setRange(0, total);
            }
            lastShapeCount_ = step;
            progressBar_->setValue(std::clamp(step, 0, progressBar_->maximum()));
            statusLabel_->setText(line.trimmed());
        } else if (line.startsWith(QStringLiteral("Error:"), Qt::CaseInsensitive)
                   || line.startsWith(QStringLiteral("Backend:"), Qt::CaseInsensitive)) {
            statusLabel_->setText(line.trimmed());
        }
    }
}

void GeometrizeImportDialog::refreshLivePreview() {
    if (!tempDir_ || runPreviewPath_.isEmpty()) {
        return;
    }
    const QFileInfo previewInfo(runPreviewPath_);
    const QDir dir = previewInfo.absoluteDir();
    const QString stem = previewInfo.completeBaseName();

    QString bestPath;
    int bestStep = -1;
    if (previewInfo.isFile()) {
        bestPath = previewInfo.absoluteFilePath();
        bestStep = std::numeric_limits<int>::max();
    } else {
        const QFileInfoList files = dir.entryInfoList({stem + QStringLiteral(".*.png")}, QDir::Files);
        for (const QFileInfo &file : files) {
            const int step = parsePreviewStep(file.fileName(), stem);
            if (step > bestStep) {
                bestStep = step;
                bestPath = file.absoluteFilePath();
            }
        }
    }
    if (!bestPath.isEmpty() && bestPath != lastPreviewPath_) {
        QImage preview(bestPath);
        if (!preview.isNull()) {
            lastPreviewPath_ = bestPath;
            updatePreviewPixmap(preview);
        }
    }
}

QString GeometrizeImportDialog::findBestCheckpointJson() const {
    if (!tempDir_ || runOutputBase_.isEmpty()) {
        return {};
    }
    const QFileInfo baseInfo(runOutputBase_);
    if (baseInfo.isFile()) {
        return baseInfo.absoluteFilePath();
    }
    const QDir dir = baseInfo.absoluteDir();
    const QString stem = baseInfo.completeBaseName();
    QString bestPath;
    int bestStep = -1;
    const QFileInfoList files = dir.entryInfoList({stem + QStringLiteral(".*.json")}, QDir::Files);
    for (const QFileInfo &file : files) {
        const int step = parseCheckpointStep(file.fileName(), stem);
        if (step > bestStep) {
            bestStep = step;
            bestPath = file.absoluteFilePath();
        }
    }
    return bestPath;
}

void GeometrizeImportDialog::handleProcessFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    previewTimer_->stop();
    if (closingDialog_) {
        return;
    }
    refreshLivePreview();
    updateControlStates(false);

    const QString checkpoint = findBestCheckpointJson();
    if (stoppingForKeep_) {
        stoppingForKeep_ = false;
        if (!checkpoint.isEmpty()) {
            loadResultFromPath(checkpoint, false);
            return;
        }
        statusLabel_->setText(
            QStringLiteral("Stopped before the first checkpoint was saved (reached %1 shapes).")
                .arg(lastShapeCount_));
        return;
    }

    if (exitStatus != QProcess::NormalExit || exitCode != 0) {
        if (!checkpoint.isEmpty()) {
            loadResultFromPath(checkpoint, false);
            statusLabel_->setText(
                QStringLiteral("Generator exited early (code %1), but recovered checkpoint %2.")
                    .arg(exitCode)
                    .arg(QFileInfo(checkpoint).fileName()));
            return;
        }
        const QString tail = runLogBuffer_.trimmed().right(400);
        QMessageBox::critical(this, QStringLiteral("Geometrize Failed"),
                              tail.isEmpty()
                                  ? QStringLiteral("Generator failed with exit code %1.").arg(exitCode)
                                  : tail);
        statusLabel_->setText(QStringLiteral("Generation failed (exit code %1).").arg(exitCode));
        return;
    }

    if (checkpoint.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("No output found"),
                             QStringLiteral("Generator finished, but no output JSON file was found."));
        return;
    }

    progressBar_->setValue(progressBar_->maximum());
    loadResultFromPath(checkpoint, false);
}

} // namespace gui
