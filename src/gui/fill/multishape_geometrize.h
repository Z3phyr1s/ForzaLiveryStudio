#pragma once

#include <QImage>
#include <QSize>
#include <QString>
#include <QVector>

#include <array>
#include <atomic>
#include <functional>

namespace gui {

class ShapeGeometryStore;

enum class MultiShapePreset {
    CurvesAndGradients,
    CompactCurves,
    Primitives,
    GradientsOnly,
    AllGraphics,
    EllipsesOnly,
};

struct MultiShapeResultItem {
    quint16 shapeId = 102;
    double cx = 0.0;
    double cy = 0.0;
    double rx = 1.0;
    double ry = 1.0;
    double halfW = 64.0;
    double halfH = 64.0;
    double thetaDeg = 0.0;
    double skew = 0.0;
    std::array<quint8, 4> colorBgra = {255, 255, 255, 255};
    bool isBackground = false;
};

struct MultiShapeOutput {
    QSize imageSize;
    QVector<MultiShapeResultItem> shapes;
    QImage finalPreview;
    QString deviceName;
    int uniqueShapesUsed = 0;
    double elapsedMs = 0.0;
    bool cancelled = false;
};

struct MultiShapeOptions {
    QImage sourceImage;
    MultiShapePreset preset = MultiShapePreset::CurvesAndGradients;
    int maxShapes = 1000;
    int maxResolution = 768;
    int randomSamples = 16000;
    int mutatedSamples = 4000;
    int errorGridSize = 64;
    int seed = 0;
    bool allowSkew = true;
    bool forceOpaque = false;
    bool includeBackground = true;
    bool protectTransparency = true;
    float spillPenalty = 18.0f;
    float maxSpillRatio = 0.06f;
    int atlasTileSize = 256;
    bool progressiveOpacity = false;
    float elongatedRatio = 0.25f;
    float edgeWeight = 0.0f;
    bool perceptualRgb = true;
    float fineStrideStart = 0.15f;
    int hcTopK = 8;
    bool allowFineMinRadius = true;
    int previewIntervalMs = 350;
};

struct MultiShapeProgress {
    int step = 0;
    int total = 0;
    int uniqueShapesUsed = 0;
    quint16 latestShapeId = 0;
    double msPerShape = 0.0;
    QString deviceName;
    QImage preview; // populated periodically, null otherwise
};

QVector<int> multiShapePresetIds(MultiShapePreset preset, const ShapeGeometryStore &store);
bool multiShapeVulkanAvailable();

bool runMultiShapeGeometrize(
    const MultiShapeOptions &options,
    const ShapeGeometryStore &store,
    const std::atomic_bool *cancelFlag,
    const std::function<void(const MultiShapeProgress &)> &onProgress,
    MultiShapeOutput *outResult,
    QString *outError = nullptr);

} // namespace gui
