#include "multishape_geometrize.h"

#include "gui_constants.h"
#include "shape_geometry_store.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#ifdef FLS_HAS_VULKAN
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static const uint32_t kMsEvalSpv[] = {
#include "ms_eval.inc"
};
static const uint32_t kMsApplySpv[] = {
#include "ms_apply.inc"
};
static const uint32_t kMsErrorGridSpv[] = {
#include "ms_error_grid.inc"
};
#endif

namespace gui {
namespace {

constexpr int kEvalWorkgroupSize = 128;
constexpr int kEvalCandFloats = 8; // 2 x vec4
constexpr int kEvalResFloats = 4;  // 1 x vec4
constexpr int kMaxNoImproveRetries = 80;
constexpr float kMinImproveDelta = -1e-4f;

// Curated solid primitives, clean organic curves, and smooth linear/radial gradients
// (excludes hollow frames, scrollwork/swirls, noisy decorative graphics, and font glyphs).
constexpr int kCleanCurveAndGradientIds[] = {
    // Solid geometric primitives
    101, 102, 103, 105, 106, 107, 109, 110, 122, 124,
    126, 127, 128, 129, 130, 132, 133, 134, 135, 136,
    137, 138, 139,
    // Clean organic curves & strokes (great for illustrations, contours, hair highlights)
    2103, 2104, 2105, 2107, 2108, 2109, 2110, 2112, 2114, 2117,
    2123, 2126, 2127, 2128, 2131, 2133, 2136,
    2206, 2207, 2214, 2215, 2222, 2230,
    // Smooth linear & radial gradients (no smoke/flags/flames/tires/bursts/patterns)
    204, 211, 212, 213, 214, 215, 216, 217, 221, 222,
    226, 227, 228, 229,
    2201, 2202, 2203, 2204, 2210, 2211, 2212, 2213,
    2218, 2219, 2220, 2221, 2223, 2226, 2227, 2228, 2229, 2231,
    2404, 2405, 2410, 2413, 2414, 2420, 2424, 2429, 2432, 2433, 2434,
};

QVector<int> loadCompactFitShapeIds() {
    const QStringList candidates = {
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("assets/compact_fit_shapes.json")),
        QDir::current().filePath(QStringLiteral("assets/compact_fit_shapes.json")),
    };
    QVector<int> ids;
    for (const QString &path : candidates) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
        if (!doc.isObject()) {
            continue;
        }
        for (const QJsonValue &val : doc.object().value(QStringLiteral("shape_ids")).toArray()) {
            const int id = val.toInt(0);
            if (id > 0) {
                ids.push_back(id);
            }
        }
        if (!ids.isEmpty()) {
            break;
        }
    }
    return ids;
}

bool isGradientShapeRange(int id) {
    return (id >= 201 && id <= 240)
        || (id >= 2201 && id <= 2240)
        || (id >= 2401 && id <= 2440);
}

bool isGraphicShapeRange(int id) {
    return (id >= 101 && id <= 1040)
        || (id >= 2101 && id <= 2440);
}

bool shapeHasValidGeometry(const ShapeGeometryStore &store, int shapeId) {
    const ShapeGeometry *geo = store.shape(shapeId);
    if (geo == nullptr || geo->triangles.isEmpty()) {
        return false;
    }
    return geo->width > 0.0 && geo->height > 0.0;
}

} // namespace

QVector<int> multiShapePresetIds(MultiShapePreset preset, const ShapeGeometryStore &store) {
    QVector<int> result;
    QSet<int> seen;
    auto addId = [&](int id) {
        if (!seen.contains(id) && shapeHasValidGeometry(store, id)) {
            seen.insert(id);
            result.push_back(id);
        }
    };

    switch (preset) {
    case MultiShapePreset::EllipsesOnly:
        addId(102);
        break;
    case MultiShapePreset::Primitives:
        for (int id = 101; id <= 140; ++id) {
            addId(id);
        }
        break;
    case MultiShapePreset::CompactCurves: {
        const QVector<int> compact = loadCompactFitShapeIds();
        if (compact.isEmpty()) {
            for (int id = 101; id <= 140; ++id) {
                addId(id);
            }
        } else {
            for (int id : compact) {
                addId(id);
            }
        }
        break;
    }
    case MultiShapePreset::GradientsOnly:
        for (int id : store.shapeIds()) {
            if (isGradientShapeRange(id)) {
                addId(id);
            }
        }
        std::sort(result.begin(), result.end());
        break;
    case MultiShapePreset::CurvesAndGradients: {
        for (int id : kCleanCurveAndGradientIds) {
            addId(id);
        }
        break;
    }
    case MultiShapePreset::AllGraphics: {
        QVector<int> all = store.shapeIds();
        std::sort(all.begin(), all.end());
        for (int id : all) {
            if (isGraphicShapeRange(id)) {
                addId(id);
            }
        }
        break;
    }
    }

    if (result.isEmpty()) {
        addId(102);
        addId(101);
        addId(103);
    }
    return result;
}

#ifndef FLS_HAS_VULKAN

bool multiShapeVulkanAvailable() {
    return false;
}

bool runMultiShapeGeometrize(
    const MultiShapeOptions &,
    const ShapeGeometryStore &,
    const std::atomic_bool *,
    const std::function<void(const MultiShapeProgress &)> &,
    MultiShapeOutput *,
    QString *outError) {
    if (outError != nullptr) {
        *outError = QStringLiteral("Built-in Vulkan multi-shape engine is not enabled in this build.");
    }
    return false;
}

#else

namespace {

struct ShapeMeta {
    quint16 shapeId = 102;
    double halfW = 64.0;
    double halfH = 64.0;
};

struct AtlasData {
    QVector<ShapeMeta> meta;
    std::vector<uint8_t> pixels; // tileSize * tileSize * meta.size(), R8_UNORM
};

// Half-extents centered on Forza's exact local origin (0, 0) so exported matrices
// never introduce an unintended translation shift.
void computeOriginHalfExtents(const ShapeGeometry &geo, double *outHalfW, double *outHalfH) {
    double maxAbsX = 0.0;
    double maxAbsY = 0.0;
    for (const ShapeTriangle &tri : geo.triangles) {
        for (const QPointF &p : {tri.p0, tri.p1, tri.p2}) {
            maxAbsX = std::max(maxAbsX, std::abs(p.x()));
            maxAbsY = std::max(maxAbsY, std::abs(p.y()));
        }
    }
    if (maxAbsX < 1.0) {
        maxAbsX = std::max(1.0, geo.width * 0.5);
    }
    if (maxAbsY < 1.0) {
        maxAbsY = std::max(1.0, geo.height * 0.5);
    }
    *outHalfW = maxAbsX;
    *outHalfH = maxAbsY;
}

void rasterizeShapeTile(const ShapeGeometry &geo, double halfW, double halfH, int tileSize, uint8_t *dstTile) {
    const int T = tileSize;
    constexpr int SS = 2; // 2x2 supersampling for crisp anti-aliased edges
    const int S = T * SS;
    const float subHalf = static_cast<float>(S) * 0.5f;
    const float subExtent = static_cast<float>((T / 2 - 1) * SS);

    std::vector<float> accum(static_cast<size_t>(S) * S, 0.0f);

    const float invHalfW = static_cast<float>(1.0 / halfW);
    const float invHalfH = static_cast<float>(1.0 / halfH);

    for (const ShapeTriangle &tri : geo.triangles) {
        const float x0 = subHalf + static_cast<float>(tri.p0.x()) * invHalfW * subExtent;
        const float y0 = subHalf - static_cast<float>(tri.p0.y()) * invHalfH * subExtent;
        const float x1 = subHalf + static_cast<float>(tri.p1.x()) * invHalfW * subExtent;
        const float y1 = subHalf - static_cast<float>(tri.p1.y()) * invHalfH * subExtent;
        const float x2 = subHalf + static_cast<float>(tri.p2.x()) * invHalfW * subExtent;
        const float y2 = subHalf - static_cast<float>(tri.p2.y()) * invHalfH * subExtent;

        const float a0 = static_cast<float>(tri.alpha0);
        const float a1 = static_cast<float>(tri.alpha1);
        const float a2 = static_cast<float>(tri.alpha2);

        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (std::abs(area) < 1e-6f) {
            continue;
        }
        const float invArea = 1.0f / area;

        const int minX = std::max(0, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
        const int maxX = std::min(S - 1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
        const int minY = std::max(0, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
        const int maxY = std::min(S - 1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));

        for (int y = minY; y <= maxY; ++y) {
            const float py = static_cast<float>(y) + 0.5f;
            for (int x = minX; x <= maxX; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                const float w0 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) * invArea;
                const float w1 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) * invArea;
                const float w2 = 1.0f - w0 - w1;
                if (w0 >= -1e-4f && w1 >= -1e-4f && w2 >= -1e-4f) {
                    const float alpha = std::clamp(w0 * a0 + w1 * a1 + w2 * a2, 0.0f, 1.0f);
                    float &cell = accum[static_cast<size_t>(y) * S + static_cast<size_t>(x)];
                    if (alpha > cell) {
                        cell = alpha;
                    }
                }
            }
        }
    }

    for (int y = 0; y < T; ++y) {
        for (int x = 0; x < T; ++x) {
            const size_t base0 = static_cast<size_t>(y * 2) * S + static_cast<size_t>(x * 2);
            const size_t base1 = static_cast<size_t>(y * 2 + 1) * S + static_cast<size_t>(x * 2);
            const float avg = 0.25f * (accum[base0] + accum[base0 + 1] + accum[base1] + accum[base1 + 1]);
            dstTile[static_cast<size_t>(y) * T + static_cast<size_t>(x)] =
                static_cast<uint8_t>(std::lround(std::clamp(avg, 0.0f, 1.0f) * 255.0f));
        }
    }
}

AtlasData buildShapeAtlas(const ShapeGeometryStore &store, const QVector<int> &shapeIds, int maxLayers, int tileSize) {
    AtlasData atlas;
    const int count = std::min(static_cast<int>(shapeIds.size()), maxLayers);
    const size_t tileBytes = static_cast<size_t>(tileSize) * tileSize;
    atlas.meta.reserve(count);
    atlas.pixels.resize(static_cast<size_t>(count) * tileBytes, 0);

    for (int i = 0; i < count; ++i) {
        const int id = shapeIds[i];
        const ShapeGeometry *geo = store.shape(id);
        if (geo == nullptr || geo->triangles.isEmpty()) {
            continue;
        }
        double halfW = 64.0;
        double halfH = 64.0;
        computeOriginHalfExtents(*geo, &halfW, &halfH);
        const int layerIdx = atlas.meta.size();
        atlas.meta.push_back({static_cast<quint16>(id), halfW, halfH});
        uint8_t *tile = atlas.pixels.data() + static_cast<size_t>(layerIdx) * tileBytes;
        rasterizeShapeTile(*geo, halfW, halfH, tileSize, tile);
    }
    atlas.pixels.resize(static_cast<size_t>(atlas.meta.size()) * tileBytes);
    return atlas;
}

std::vector<float> buildEdgeWeights(const std::vector<uint32_t> &targetPacked, int w, int h, float edgeWeight) {
    const size_t nPix = static_cast<size_t>(w) * h;
    std::vector<float> weights(nPix, 1.0f);
    if (edgeWeight <= 0.0f || w < 3 || h < 3) {
        return weights;
    }
    auto chanAt = [&](int x, int y, int shift) -> float {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return static_cast<float>((targetPacked[static_cast<size_t>(y) * w + x] >> shift) & 0xFFu) / 255.0f;
    };
    float maxMag = 0.0f;
    std::vector<float> mag(nPix, 0.0f);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float m2 = 0.0f;
            for (int shift : {0, 8, 16, 24}) {
                const float gx = -chanAt(x - 1, y - 1, shift) - 2.0f * chanAt(x - 1, y, shift) - chanAt(x - 1, y + 1, shift)
                               +  chanAt(x + 1, y - 1, shift) + 2.0f * chanAt(x + 1, y, shift) + chanAt(x + 1, y + 1, shift);
                const float gy = -chanAt(x - 1, y - 1, shift) - 2.0f * chanAt(x, y - 1, shift) - chanAt(x + 1, y - 1, shift)
                               +  chanAt(x - 1, y + 1, shift) + 2.0f * chanAt(x, y + 1, shift) + chanAt(x + 1, y + 1, shift);
                m2 = std::max(m2, gx * gx + gy * gy);
            }
            const float m = std::sqrt(m2);
            mag[static_cast<size_t>(y) * w + x] = m;
            if (m > maxMag) {
                maxMag = m;
            }
        }
    }
    if (maxMag > 1e-4f) {
        const float invMax = 1.0f / maxMag;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float best = mag[static_cast<size_t>(y) * w + x];
                if (x > 0) best = std::max(best, mag[static_cast<size_t>(y) * w + (x - 1)]);
                if (x + 1 < w) best = std::max(best, mag[static_cast<size_t>(y) * w + (x + 1)]);
                if (y > 0) best = std::max(best, mag[static_cast<size_t>(y - 1) * w + x]);
                if (y + 1 < h) best = std::max(best, mag[static_cast<size_t>(y + 1) * w + x]);
                const float norm = std::clamp(best * invMax * 1.8f, 0.0f, 1.0f);
                weights[static_cast<size_t>(y) * w + x] = 1.0f + edgeWeight * norm;
            }
        }
    }
    return weights;
}

inline uint16_t floatToHalf(float f) {
    const uint32_t x = std::bit_cast<uint32_t>(f);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<uint16_t>(sign);
        }
        mant = (mant | 0x00800000u) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((mant + 0x00001000u) >> 13));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7BFFu);
    }
    const uint32_t rounded = mant + 0x00001000u;
    if (rounded & 0x00800000u) {
        ++exp;
        if (exp >= 31) {
            return static_cast<uint16_t>(sign | 0x7BFFu);
        }
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10));
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (rounded >> 13));
}

inline float halfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    if (exp == 0) {
        if (mant == 0) {
            return std::bit_cast<float>(sign);
        }
        float val = static_cast<float>(mant) * (1.0f / 16777216.0f);
        return (h & 0x8000u) ? -val : val;
    }
    if (exp == 31) {
        return std::bit_cast<float>(sign | 0x7F800000u | (mant << 13));
    }
    const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
    return std::bit_cast<float>(bits);
}

inline uint32_t packUnorm4x8(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r)
        | (static_cast<uint32_t>(g) << 8)
        | (static_cast<uint32_t>(b) << 16)
        | (static_cast<uint32_t>(a) << 24);
}

inline uint64_t packHalf4(float r, float g, float b, float a) {
    const uint64_t h0 = floatToHalf(r);
    const uint64_t h1 = floatToHalf(g);
    const uint64_t h2 = floatToHalf(b);
    const uint64_t h3 = floatToHalf(a);
    return h0 | (h1 << 16) | (h2 << 32) | (h3 << 48);
}

struct VoseSampler {
    int n = 0;
    int gw = 0;
    int gh = 0;
    int imgW = 0;
    int imgH = 0;
    bool uniform = true;
    std::vector<float> prob;
    std::vector<uint32_t> alias;

    void init(int gridW, int gridH, int width, int height) {
        gw = gridW;
        gh = gridH;
        n = gridW * gridH;
        imgW = width;
        imgH = height;
        uniform = true;
        prob.assign(static_cast<size_t>(n), 1.0f);
        alias.assign(static_cast<size_t>(n), 0);
    }

    void rebuild(const float *grid) {
        double total = 0.0;
        for (int i = 0; i < n; ++i) {
            if (grid[i] > 0.0f) {
                total += static_cast<double>(grid[i]);
            }
        }
        if (total <= 0.0) {
            uniform = true;
            return;
        }
        uniform = false;
        const double scale = static_cast<double>(n) / total;
        std::vector<double> scaled(static_cast<size_t>(n));
        std::vector<int> smallStack;
        std::vector<int> largeStack;
        smallStack.reserve(static_cast<size_t>(n));
        largeStack.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            const double v = grid[i] > 0.0f ? static_cast<double>(grid[i]) * scale : 0.0;
            scaled[static_cast<size_t>(i)] = v;
            if (v < 1.0) {
                smallStack.push_back(i);
            } else {
                largeStack.push_back(i);
            }
        }
        while (!smallStack.empty() && !largeStack.empty()) {
            const int s = smallStack.back();
            smallStack.pop_back();
            const int l = largeStack.back();
            largeStack.pop_back();
            prob[static_cast<size_t>(s)] = static_cast<float>(scaled[static_cast<size_t>(s)]);
            alias[static_cast<size_t>(s)] = static_cast<uint32_t>(l);
            scaled[static_cast<size_t>(l)] = (scaled[static_cast<size_t>(l)] + scaled[static_cast<size_t>(s)]) - 1.0;
            if (scaled[static_cast<size_t>(l)] < 1.0) {
                smallStack.push_back(l);
            } else {
                largeStack.push_back(l);
            }
        }
        for (int i : largeStack) {
            prob[static_cast<size_t>(i)] = 1.0f;
            alias[static_cast<size_t>(i)] = static_cast<uint32_t>(i);
        }
        for (int i : smallStack) {
            prob[static_cast<size_t>(i)] = 1.0f;
            alias[static_cast<size_t>(i)] = static_cast<uint32_t>(i);
        }
    }

    void sample(std::mt19937_64 &rng, float *outX, float *outY) const {
        auto rand01 = [&]() -> float {
            return static_cast<float>(rng() >> 40) * (1.0f / 16777216.0f);
        };
        if (uniform || n <= 0) {
            *outX = rand01() * static_cast<float>(imgW);
            *outY = rand01() * static_cast<float>(imgH);
            return;
        }
        const uint32_t idx = static_cast<uint32_t>(rng() % static_cast<uint64_t>(n));
        const uint32_t cell = (rand01() < prob[idx]) ? idx : alias[idx];
        const int gy = static_cast<int>(cell) / gw;
        const int gx = static_cast<int>(cell) - gy * gw;
        const float x0 = static_cast<float>((gx * imgW) / gw);
        const float x1 = static_cast<float>(((gx + 1) * imgW) / gw);
        const float y0 = static_cast<float>((gy * imgH) / gh);
        const float y1 = static_cast<float>(((gy + 1) * imgH) / gh);
        *outX = x0 + rand01() * std::max(1.0f, x1 - x0);
        *outY = y0 + rand01() * std::max(1.0f, y1 - y0);
    }
};

struct RawCandidate {
    float cx = 0.0f;
    float cy = 0.0f;
    float rx = 16.0f;
    float ry = 16.0f;
    float theta = 0.0f;
    float skew = 0.0f;
    float alpha = 1.0f;
    int shapeIdx = 0;
};

struct EvalPush {
    int32_t width;
    int32_t height;
    int32_t sampleStep;
    int32_t candidateCount;
    int32_t hasTransparency;
    float spillPenalty;
    float shapeUvScale;
    int32_t candOffset;
    int32_t protectBounds;
    float maxSpillRatio;
    int32_t usePixelWeights;
    float rgbWeightR;
    float rgbWeightG;
    float rgbWeightB;
};

struct ApplyPush {
    int32_t width;
    int32_t height;
    int32_t xMin;
    int32_t yMin;
    int32_t boxW;
    int32_t boxH;
    float cx;
    float cy;
    float rx;
    float ry;
    float thetaDeg;
    float skew;
    float r;
    float g;
    float b;
    float alpha;
    float layerIdx;
    float shapeUvScale;
};

struct GridPush {
    int32_t width;
    int32_t height;
    int32_t gridW;
    int32_t gridH;
    int32_t hasTransparency;
    int32_t usePixelWeights;
};

struct VkApi {
    void *lib = nullptr;
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateDevice vkCreateDevice = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;

    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkCreateBuffer vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
    PFN_vkMapMemory vkMapMemory = nullptr;
    PFN_vkUnmapMemory vkUnmapMemory = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkCreateImageView vkCreateImageView = nullptr;
    PFN_vkDestroyImageView vkDestroyImageView = nullptr;
    PFN_vkCreateSampler vkCreateSampler = nullptr;
    PFN_vkDestroySampler vkDestroySampler = nullptr;
    PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;
    PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
    PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
    PFN_vkCreateComputePipelines vkCreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants vkCmdPushConstants = nullptr;
    PFN_vkCmdDispatch vkCmdDispatch = nullptr;
    PFN_vkCmdCopyBuffer vkCmdCopyBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;

    bool loadLibrary() {
#ifdef _WIN32
        lib = static_cast<void *>(LoadLibraryW(L"vulkan-1.dll"));
        if (!lib) {
            return false;
        }
        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(static_cast<HMODULE>(lib), "vkGetInstanceProcAddr"));
#else
        lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        }
        if (!lib) {
            return false;
        }
        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(lib, "vkGetInstanceProcAddr"));
#endif
        if (!vkGetInstanceProcAddr) {
            unload();
            return false;
        }
        vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
            vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
        return vkCreateInstance != nullptr;
    }

    void loadInstanceProcs(VkInstance instance) {
#define LOAD_I(fn) fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(instance, #fn))
        LOAD_I(vkDestroyInstance);
        LOAD_I(vkEnumeratePhysicalDevices);
        LOAD_I(vkGetPhysicalDeviceProperties);
        LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties);
        LOAD_I(vkGetPhysicalDeviceMemoryProperties);
        LOAD_I(vkCreateDevice);
        LOAD_I(vkGetDeviceProcAddr);
#undef LOAD_I
    }

    void loadDeviceProcs(VkDevice device) {
#define LOAD_D(fn) fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(device, #fn))
        LOAD_D(vkDestroyDevice);
        LOAD_D(vkGetDeviceQueue);
        LOAD_D(vkCreateCommandPool);
        LOAD_D(vkDestroyCommandPool);
        LOAD_D(vkAllocateCommandBuffers);
        LOAD_D(vkResetCommandBuffer);
        LOAD_D(vkBeginCommandBuffer);
        LOAD_D(vkEndCommandBuffer);
        LOAD_D(vkCreateBuffer);
        LOAD_D(vkDestroyBuffer);
        LOAD_D(vkGetBufferMemoryRequirements);
        LOAD_D(vkAllocateMemory);
        LOAD_D(vkFreeMemory);
        LOAD_D(vkBindBufferMemory);
        LOAD_D(vkMapMemory);
        LOAD_D(vkUnmapMemory);
        LOAD_D(vkCreateImage);
        LOAD_D(vkDestroyImage);
        LOAD_D(vkGetImageMemoryRequirements);
        LOAD_D(vkBindImageMemory);
        LOAD_D(vkCreateImageView);
        LOAD_D(vkDestroyImageView);
        LOAD_D(vkCreateSampler);
        LOAD_D(vkDestroySampler);
        LOAD_D(vkCreateDescriptorSetLayout);
        LOAD_D(vkDestroyDescriptorSetLayout);
        LOAD_D(vkCreateDescriptorPool);
        LOAD_D(vkDestroyDescriptorPool);
        LOAD_D(vkAllocateDescriptorSets);
        LOAD_D(vkUpdateDescriptorSets);
        LOAD_D(vkCreateShaderModule);
        LOAD_D(vkDestroyShaderModule);
        LOAD_D(vkCreatePipelineLayout);
        LOAD_D(vkDestroyPipelineLayout);
        LOAD_D(vkCreateComputePipelines);
        LOAD_D(vkDestroyPipeline);
        LOAD_D(vkCreateFence);
        LOAD_D(vkDestroyFence);
        LOAD_D(vkResetFences);
        LOAD_D(vkWaitForFences);
        LOAD_D(vkCmdBindPipeline);
        LOAD_D(vkCmdBindDescriptorSets);
        LOAD_D(vkCmdPushConstants);
        LOAD_D(vkCmdDispatch);
        LOAD_D(vkCmdCopyBuffer);
        LOAD_D(vkCmdCopyBufferToImage);
        LOAD_D(vkCmdPipelineBarrier);
        LOAD_D(vkQueueSubmit);
        LOAD_D(vkDeviceWaitIdle);
#undef LOAD_D
    }

    void unload() {
        if (lib != nullptr) {
#ifdef _WIN32
            FreeLibrary(static_cast<HMODULE>(lib));
#else
            dlclose(lib);
#endif
            lib = nullptr;
        }
    }
};

struct VkBuf {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void *mapped = nullptr;
};

class MultiShapeGpuContext {
public:
    VkApi vk;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkPhysicalDeviceMemoryProperties memProps{};
    VkPhysicalDeviceProperties devProps{};
    QString deviceName;

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    VkBuf targetBuf;
    VkBuf currentBuf;
    VkBuf readbackBuf;
    VkBuf candBuf;
    VkBuf resultBuf;
    VkBuf gridBuf;
    VkBuf weightBuf;

    VkImage atlasImage = VK_NULL_HANDLE;
    VkDeviceMemory atlasMemory = VK_NULL_HANDLE;
    VkImageView atlasView = VK_NULL_HANDLE;
    VkSampler atlasSampler = VK_NULL_HANDLE;

    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSetLayout evalLayout = VK_NULL_HANDLE;
    VkPipelineLayout evalPipeLayout = VK_NULL_HANDLE;
    VkPipeline evalPipe = VK_NULL_HANDLE;
    VkDescriptorSet evalSet = VK_NULL_HANDLE;

    VkDescriptorSetLayout applyLayout = VK_NULL_HANDLE;
    VkPipelineLayout applyPipeLayout = VK_NULL_HANDLE;
    VkPipeline applyPipe = VK_NULL_HANDLE;
    VkDescriptorSet applySet = VK_NULL_HANDLE;

    VkDescriptorSetLayout gridLayout = VK_NULL_HANDLE;
    VkPipelineLayout gridPipeLayout = VK_NULL_HANDLE;
    VkPipeline gridPipe = VK_NULL_HANDLE;
    VkDescriptorSet gridSet = VK_NULL_HANDLE;

    int maxBatch = 0;
    int width = 0;
    int height = 0;
    int gridW = 64;
    int gridH = 64;
    int atlasTileSize = 128;
    float shapeUvScale = 63.0f / 128.0f;

    ~MultiShapeGpuContext() {
        destroy();
    }

    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
            if ((typeBits & (1u << i)) && ((flags & (required | preferred)) == (required | preferred))) {
                return i;
            }
        }
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
            if ((typeBits & (1u << i)) && ((flags & required) == required)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                      VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred,
                      bool map, VkBuf &out) {
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = std::max<VkDeviceSize>(16, size);
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vk.vkCreateBuffer(device, &info, nullptr, &out.buffer) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(device, out.buffer, &req);
        const uint32_t memIdx = findMemoryType(req.memoryTypeBits, required, preferred);
        if (memIdx == UINT32_MAX) {
            return false;
        }
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memIdx;
        if (vk.vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS) {
            return false;
        }
        if (vk.vkBindBufferMemory(device, out.buffer, out.memory, 0) != VK_SUCCESS) {
            return false;
        }
        out.size = info.size;
        if (map) {
            if (vk.vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS) {
                return false;
            }
        }
        return true;
    }

    void destroyBuffer(VkBuf &buf) {
        if (device == VK_NULL_HANDLE) {
            return;
        }
        if (buf.mapped != nullptr) {
            vk.vkUnmapMemory(device, buf.memory);
            buf.mapped = nullptr;
        }
        if (buf.buffer != VK_NULL_HANDLE) {
            vk.vkDestroyBuffer(device, buf.buffer, nullptr);
            buf.buffer = VK_NULL_HANDLE;
        }
        if (buf.memory != VK_NULL_HANDLE) {
            vk.vkFreeMemory(device, buf.memory, nullptr);
            buf.memory = VK_NULL_HANDLE;
        }
    }

    bool submitAndWait() {
        if (vk.vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            return false;
        }
        vk.vkResetFences(device, 1, &fence);
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        if (vk.vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS) {
            return false;
        }
        return vk.vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    }

    bool beginCmd() {
        vk.vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        return vk.vkBeginCommandBuffer(cmd, &info) == VK_SUCCESS;
    }

    bool createComputePipeline(const uint32_t *code, size_t byteSize,
                               const std::vector<VkDescriptorSetLayoutBinding> &bindings,
                               uint32_t pushBytes,
                               VkDescriptorSetLayout &outLayout,
                               VkPipelineLayout &outPipeLayout,
                               VkPipeline &outPipe) {
        VkDescriptorSetLayoutCreateInfo dslInfo{};
        dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslInfo.bindingCount = static_cast<uint32_t>(bindings.size());
        dslInfo.pBindings = bindings.data();
        if (vk.vkCreateDescriptorSetLayout(device, &dslInfo, nullptr, &outLayout) != VK_SUCCESS) {
            return false;
        }
        VkPushConstantRange push{};
        push.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        push.offset = 0;
        push.size = pushBytes;
        VkPipelineLayoutCreateInfo plInfo{};
        plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plInfo.setLayoutCount = 1;
        plInfo.pSetLayouts = &outLayout;
        plInfo.pushConstantRangeCount = 1;
        plInfo.pPushConstantRanges = &push;
        if (vk.vkCreatePipelineLayout(device, &plInfo, nullptr, &outPipeLayout) != VK_SUCCESS) {
            return false;
        }
        VkShaderModuleCreateInfo smInfo{};
        smInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smInfo.codeSize = byteSize;
        smInfo.pCode = code;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vk.vkCreateShaderModule(device, &smInfo, nullptr, &mod) != VK_SUCCESS) {
            return false;
        }
        VkComputePipelineCreateInfo cpInfo{};
        cpInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpInfo.stage.module = mod;
        cpInfo.stage.pName = "main";
        cpInfo.layout = outPipeLayout;
        const VkResult res = vk.vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpInfo, nullptr, &outPipe);
        vk.vkDestroyShaderModule(device, mod, nullptr);
        return res == VK_SUCCESS;
    }

    bool initInstanceAndDevice(QString *error) {
        if (!vk.loadLibrary()) {
            if (error != nullptr) {
                *error = QStringLiteral("Vulkan runtime (vulkan-1.dll) could not be loaded.");
            }
            return false;
        }
        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "ForzaLiveryStudio";
        appInfo.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instInfo{};
        instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo = &appInfo;
        if (vk.vkCreateInstance(&instInfo, nullptr, &instance) != VK_SUCCESS) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to create Vulkan instance.");
            }
            return false;
        }
        vk.loadInstanceProcs(instance);

        uint32_t devCount = 0;
        if (vk.vkEnumeratePhysicalDevices(instance, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
            if (error != nullptr) {
                *error = QStringLiteral("No Vulkan GPU device found.");
            }
            return false;
        }
        std::vector<VkPhysicalDevice> devs(devCount);
        vk.vkEnumeratePhysicalDevices(instance, &devCount, devs.data());

        int bestScore = -1;
        for (VkPhysicalDevice pd : devs) {
            VkPhysicalDeviceProperties props{};
            vk.vkGetPhysicalDeviceProperties(pd, &props);
            uint32_t qCount = 0;
            vk.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> qProps(qCount);
            vk.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, qProps.data());
            int computeQ = -1;
            for (uint32_t qi = 0; qi < qCount; ++qi) {
                if ((qProps[qi].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
                    computeQ = static_cast<int>(qi);
                    break;
                }
            }
            if (computeQ < 0) {
                continue;
            }
            int score = 1;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                score = 1000;
            } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
                score = 100;
            }
            if (score > bestScore) {
                bestScore = score;
                physDev = pd;
                queueFamily = static_cast<uint32_t>(computeQ);
                devProps = props;
            }
        }
        if (physDev == VK_NULL_HANDLE) {
            if (error != nullptr) {
                *error = QStringLiteral("No Vulkan compute-capable GPU found.");
            }
            return false;
        }
        deviceName = QString::fromLatin1(devProps.deviceName);
        vk.vkGetPhysicalDeviceMemoryProperties(physDev, &memProps);

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{};
        queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueInfo.queueFamilyIndex = queueFamily;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;

        VkDeviceCreateInfo dInfo{};
        dInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dInfo.queueCreateInfoCount = 1;
        dInfo.pQueueCreateInfos = &queueInfo;
        if (vk.vkCreateDevice(physDev, &dInfo, nullptr, &device) != VK_SUCCESS) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to create Vulkan device on %1.").arg(deviceName);
            }
            return false;
        }
        vk.loadDeviceProcs(device);
        vk.vkGetDeviceQueue(device, queueFamily, 0, &queue);

        VkCommandPoolCreateInfo cpInfo{};
        cpInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpInfo.queueFamilyIndex = queueFamily;
        if (vk.vkCreateCommandPool(device, &cpInfo, nullptr, &cmdPool) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo cbInfo{};
        cbInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbInfo.commandPool = cmdPool;
        cbInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbInfo.commandBufferCount = 1;
        if (vk.vkAllocateCommandBuffers(device, &cbInfo, &cmd) != VK_SUCCESS) {
            return false;
        }
        VkFenceCreateInfo fInfo{};
        fInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vk.vkCreateFence(device, &fInfo, nullptr, &fence) != VK_SUCCESS) {
            return false;
        }
        return true;
    }

    bool uploadAtlasAndImages(const AtlasData &atlas,
                              const std::vector<uint32_t> &targetPacked,
                              const std::vector<uint64_t> &initialCurrent,
                              const std::vector<float> &pixelWeights,
                              int tileSize,
                              int w, int h, int batchCap, int gridSize,
                              QString *error) {
        width = w;
        height = h;
        maxBatch = std::max(1, batchCap);
        gridW = gridSize;
        gridH = gridSize;
        atlasTileSize = tileSize;
        shapeUvScale = static_cast<float>(tileSize / 2 - 1) / static_cast<float>(tileSize);

        const uint32_t layers = static_cast<uint32_t>(atlas.meta.size());
        VkImageCreateInfo imgInfo{};
        imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = VK_FORMAT_R8_UNORM;
        imgInfo.extent = {static_cast<uint32_t>(atlasTileSize), static_cast<uint32_t>(atlasTileSize), 1};
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = layers;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vk.vkCreateImage(device, &imgInfo, nullptr, &atlasImage) != VK_SUCCESS) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to create Vulkan shape atlas image.");
            }
            return false;
        }
        VkMemoryRequirements imgReq{};
        vk.vkGetImageMemoryRequirements(device, atlasImage, &imgReq);
        const uint32_t imgMemIdx = findMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (imgMemIdx == UINT32_MAX) {
            return false;
        }
        VkMemoryAllocateInfo imgAlloc{};
        imgAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        imgAlloc.allocationSize = imgReq.size;
        imgAlloc.memoryTypeIndex = imgMemIdx;
        if (vk.vkAllocateMemory(device, &imgAlloc, nullptr, &atlasMemory) != VK_SUCCESS
            || vk.vkBindImageMemory(device, atlasImage, atlasMemory, 0) != VK_SUCCESS) {
            return false;
        }

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = atlasImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        viewInfo.format = VK_FORMAT_R8_UNORM;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        if (vk.vkCreateImageView(device, &viewInfo, nullptr, &atlasView) != VK_SUCCESS) {
            return false;
        }

        VkSamplerCreateInfo sampInfo{};
        sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sampInfo.magFilter = VK_FILTER_LINEAR;
        sampInfo.minFilter = VK_FILTER_LINEAR;
        sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vk.vkCreateSampler(device, &sampInfo, nullptr, &atlasSampler) != VK_SUCCESS) {
            return false;
        }

        const VkDeviceSize targetBytes = targetPacked.size() * sizeof(uint32_t);
        const VkDeviceSize currentBytes = initialCurrent.size() * sizeof(uint64_t);
        const VkDeviceSize candBytes = static_cast<VkDeviceSize>(maxBatch) * kEvalCandFloats * sizeof(float);
        const VkDeviceSize resultBytes = static_cast<VkDeviceSize>(maxBatch) * kEvalResFloats * sizeof(float);
        const VkDeviceSize gridBytes = static_cast<VkDeviceSize>(gridW) * gridH * sizeof(float);
        const VkDeviceSize weightBytes = pixelWeights.size() * sizeof(float);
        const VkDeviceSize atlasBytes = atlas.pixels.size();

        const VkDeviceSize stagingSize = std::max({atlasBytes, targetBytes, currentBytes, weightBytes});
        VkBuf staging;
        if (!createBuffer(stagingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          0, true, staging)) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to allocate Vulkan staging buffer.");
            }
            return false;
        }

        const bool okBuffers =
            createBuffer(targetBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, targetBuf)
            && createBuffer(currentBytes,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, currentBuf)
            && createBuffer(currentBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, readbackBuf)
            && createBuffer(candBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, candBuf)
            && createBuffer(resultBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, resultBuf)
            && createBuffer(gridBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true, gridBuf)
            && createBuffer(weightBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false, weightBuf);
        if (!okBuffers) {
            destroyBuffer(staging);
            if (error != nullptr) {
                *error = QStringLiteral("Failed to allocate Vulkan compute buffers.");
            }
            return false;
        }

        auto copyBuf = [&](const void *src, VkDeviceSize bytes, VkBuf &dst) -> bool {
            std::memcpy(staging.mapped, src, static_cast<size_t>(bytes));
            if (!beginCmd()) {
                return false;
            }
            VkBufferCopy copy{0, 0, bytes};
            vk.vkCmdCopyBuffer(cmd, staging.buffer, dst.buffer, 1, &copy);
            return submitAndWait();
        };

        // Upload atlas texture array.
        std::memcpy(staging.mapped, atlas.pixels.data(), static_cast<size_t>(atlasBytes));
        if (!beginCmd()) {
            destroyBuffer(staging);
            return false;
        }
        VkImageMemoryBarrier toTransfer{};
        toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toTransfer.image = atlasImage;
        toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        toTransfer.srcAccessMask = 0;
        toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &toTransfer);

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {static_cast<uint32_t>(atlasTileSize), static_cast<uint32_t>(atlasTileSize), 1};
        vk.vkCmdCopyBufferToImage(cmd, staging.buffer, atlasImage,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier toSample{};
        toSample.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSample.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toSample.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toSample.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSample.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSample.image = atlasImage;
        toSample.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        toSample.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toSample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &toSample);

        const bool uploaded = submitAndWait()
            && copyBuf(targetPacked.data(), targetBytes, targetBuf)
            && copyBuf(initialCurrent.data(), currentBytes, currentBuf)
            && copyBuf(pixelWeights.data(), weightBytes, weightBuf);
        destroyBuffer(staging);
        if (!uploaded) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to upload image/atlas data to Vulkan GPU.");
            }
            return false;
        }
        return buildPipelines(error);
    }

    bool buildPipelines(QString *error) {
        std::vector<VkDescriptorPoolSize> poolSizes = {
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 10},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
        };
        VkDescriptorPoolCreateInfo dpInfo{};
        dpInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpInfo.maxSets = 3;
        dpInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        dpInfo.pPoolSizes = poolSizes.data();
        if (vk.vkCreateDescriptorPool(device, &dpInfo, nullptr, &descPool) != VK_SUCCESS) {
            return false;
        }

        const std::vector<VkDescriptorSetLayoutBinding> evalBindings = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        const std::vector<VkDescriptorSetLayoutBinding> applyBindings = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        const std::vector<VkDescriptorSetLayoutBinding> gridBindings = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };

        if (!createComputePipeline(kMsEvalSpv, sizeof(kMsEvalSpv), evalBindings, sizeof(EvalPush),
                                   evalLayout, evalPipeLayout, evalPipe)
            || !createComputePipeline(kMsApplySpv, sizeof(kMsApplySpv), applyBindings, sizeof(ApplyPush),
                                      applyLayout, applyPipeLayout, applyPipe)
            || !createComputePipeline(kMsErrorGridSpv, sizeof(kMsErrorGridSpv), gridBindings, sizeof(GridPush),
                                      gridLayout, gridPipeLayout, gridPipe)) {
            if (error != nullptr) {
                *error = QStringLiteral("Failed to create Vulkan compute pipelines.");
            }
            return false;
        }

        const VkDescriptorSetLayout layouts[3] = {evalLayout, applyLayout, gridLayout};
        VkDescriptorSet sets[3] = {};
        VkDescriptorSetAllocateInfo dsInfo{};
        dsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsInfo.descriptorPool = descPool;
        dsInfo.descriptorSetCount = 3;
        dsInfo.pSetLayouts = layouts;
        if (vk.vkAllocateDescriptorSets(device, &dsInfo, sets) != VK_SUCCESS) {
            return false;
        }
        evalSet = sets[0];
        applySet = sets[1];
        gridSet = sets[2];

        const VkDescriptorBufferInfo targetInfo{targetBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo currentInfo{currentBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo candInfo{candBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo resultInfo{resultBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo gridInfo{gridBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo weightInfo{weightBuf.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo atlasDesc{atlasSampler, atlasView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

        auto writeBuf = [](VkDescriptorSet set, uint32_t binding, const VkDescriptorBufferInfo *info) {
            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w.pBufferInfo = info;
            return w;
        };
        auto writeImg = [](VkDescriptorSet set, uint32_t binding, const VkDescriptorImageInfo *info) {
            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = info;
            return w;
        };

        const VkWriteDescriptorSet writes[] = {
            writeBuf(evalSet, 0, &targetInfo),
            writeBuf(evalSet, 1, &currentInfo),
            writeBuf(evalSet, 2, &candInfo),
            writeBuf(evalSet, 3, &resultInfo),
            writeImg(evalSet, 4, &atlasDesc),
            writeBuf(evalSet, 5, &weightInfo),

            writeBuf(applySet, 0, &currentInfo),
            writeImg(applySet, 1, &atlasDesc),

            writeBuf(gridSet, 0, &targetInfo),
            writeBuf(gridSet, 1, &currentInfo),
            writeBuf(gridSet, 2, &gridInfo),
            writeBuf(gridSet, 3, &weightInfo),
        };
        vk.vkUpdateDescriptorSets(device, static_cast<uint32_t>(std::size(writes)), writes, 0, nullptr);
        return true;
    }

    bool evalBatch(int count, int sampleStep, bool hasTransparency, float spillPenalty,
                   bool protectBounds, float maxSpillRatio, bool usePixelWeights,
                   float wR, float wG, float wB) {
        const int maxGroups = std::max(1, static_cast<int>(devProps.limits.maxComputeWorkGroupCount[0]));
        for (int offset = 0; offset < count; offset += maxGroups) {
            const int chunk = std::min(count - offset, maxGroups);
            if (!beginCmd()) {
                return false;
            }
            EvalPush push{};
            push.width = width;
            push.height = height;
            push.sampleStep = std::max(1, sampleStep);
            push.candidateCount = chunk;
            push.hasTransparency = hasTransparency ? 1 : 0;
            push.spillPenalty = spillPenalty;
            push.shapeUvScale = shapeUvScale;
            push.candOffset = offset;
            push.protectBounds = protectBounds ? 1 : 0;
            push.maxSpillRatio = maxSpillRatio;
            push.usePixelWeights = usePixelWeights ? 1 : 0;
            push.rgbWeightR = wR;
            push.rgbWeightG = wG;
            push.rgbWeightB = wB;

            vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, evalPipe);
            vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, evalPipeLayout, 0, 1, &evalSet, 0, nullptr);
            vk.vkCmdPushConstants(cmd, evalPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vk.vkCmdDispatch(cmd, static_cast<uint32_t>(chunk), 1, 1);
            if (!submitAndWait()) {
                return false;
            }
        }
        return true;
    }

    bool applyAndUpdateGrid(const RawCandidate &c, float r, float g, float b,
                            bool hasTransparency, bool usePixelWeights) {
        const float rad = c.theta * static_cast<float>(kPi / 180.0);
        const float cosT = std::cos(rad);
        const float sinT = std::sin(rad);
        const float rx = std::max(c.rx, 0.75f);
        const float ry = std::max(c.ry, 0.75f);
        const float b0x = cosT * rx;
        const float b0y = sinT * rx;
        const float b1x = (cosT * c.skew + sinT) * ry;
        const float b1y = (sinT * c.skew - cosT) * ry;
        const float ex = std::abs(b0x) + std::abs(b1x) + 1.0f;
        const float ey = std::abs(b0y) + std::abs(b1y) + 1.0f;
        const int xMin = std::max(0, static_cast<int>(std::floor(c.cx - ex)));
        const int xMax = std::min(width - 1, static_cast<int>(std::ceil(c.cx + ex)));
        const int yMin = std::max(0, static_cast<int>(std::floor(c.cy - ey)));
        const int yMax = std::min(height - 1, static_cast<int>(std::ceil(c.cy + ey)));
        const int boxW = xMax - xMin + 1;
        const int boxH = yMax - yMin + 1;
        if (boxW <= 0 || boxH <= 0) {
            return true;
        }

        if (!beginCmd()) {
            return false;
        }
        ApplyPush ap{};
        ap.width = width;
        ap.height = height;
        ap.xMin = xMin;
        ap.yMin = yMin;
        ap.boxW = boxW;
        ap.boxH = boxH;
        ap.cx = c.cx;
        ap.cy = c.cy;
        ap.rx = rx;
        ap.ry = ry;
        ap.thetaDeg = c.theta;
        ap.skew = c.skew;
        ap.r = r;
        ap.g = g;
        ap.b = b;
        ap.alpha = c.alpha;
        ap.layerIdx = static_cast<float>(c.shapeIdx);
        ap.shapeUvScale = shapeUvScale;

        vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, applyPipe);
        vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, applyPipeLayout, 0, 1, &applySet, 0, nullptr);
        vk.vkCmdPushConstants(cmd, applyPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ap), &ap);
        vk.vkCmdDispatch(cmd, static_cast<uint32_t>((boxW + 15) / 16), static_cast<uint32_t>((boxH + 15) / 16), 1);

        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                0, 1, &barrier, 0, nullptr, 0, nullptr);

        GridPush gp{width, height, gridW, gridH, hasTransparency ? 1 : 0, usePixelWeights ? 1 : 0};
        vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gridPipe);
        vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gridPipeLayout, 0, 1, &gridSet, 0, nullptr);
        vk.vkCmdPushConstants(cmd, gridPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(gp), &gp);
        vk.vkCmdDispatch(cmd, static_cast<uint32_t>((gridW + 15) / 16), static_cast<uint32_t>((gridH + 15) / 16), 1);
        return submitAndWait();
    }

    bool computeInitialGrid(bool hasTransparency, bool usePixelWeights) {
        if (!beginCmd()) {
            return false;
        }
        GridPush gp{width, height, gridW, gridH, hasTransparency ? 1 : 0, usePixelWeights ? 1 : 0};
        vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gridPipe);
        vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gridPipeLayout, 0, 1, &gridSet, 0, nullptr);
        vk.vkCmdPushConstants(cmd, gridPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(gp), &gp);
        vk.vkCmdDispatch(cmd, static_cast<uint32_t>((gridW + 15) / 16), static_cast<uint32_t>((gridH + 15) / 16), 1);
        return submitAndWait();
    }

    QImage readPreview() {
        if (!beginCmd()) {
            return {};
        }
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 1, &barrier, 0, nullptr, 0, nullptr);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * sizeof(uint64_t);
        VkBufferCopy copy{0, 0, bytes};
        vk.vkCmdCopyBuffer(cmd, currentBuf.buffer, readbackBuf.buffer, 1, &copy);
        if (!submitAndWait()) {
            return {};
        }
        QImage image(width, height, QImage::Format_RGBA8888_Premultiplied);
        const auto *src = static_cast<const uint16_t *>(readbackBuf.mapped);
        for (int y = 0; y < height; ++y) {
            uint8_t *row = image.scanLine(y);
            const uint16_t *srow = src + static_cast<size_t>(y) * width * 4;
            for (int x = 0; x < width; ++x) {
                for (int ch = 0; ch < 4; ++ch) {
                    const float val = std::clamp(halfToFloat(srow[x * 4 + ch]), 0.0f, 1.0f);
                    row[x * 4 + ch] = static_cast<uint8_t>(std::lround(val * 255.0f));
                }
            }
        }
        return image;
    }

    void destroy() {
        if (device != VK_NULL_HANDLE) {
            vk.vkDeviceWaitIdle(device);
            destroyBuffer(targetBuf);
            destroyBuffer(currentBuf);
            destroyBuffer(readbackBuf);
            destroyBuffer(candBuf);
            destroyBuffer(resultBuf);
            destroyBuffer(gridBuf);
            destroyBuffer(weightBuf);
            if (evalPipe != VK_NULL_HANDLE) vk.vkDestroyPipeline(device, evalPipe, nullptr);
            if (applyPipe != VK_NULL_HANDLE) vk.vkDestroyPipeline(device, applyPipe, nullptr);
            if (gridPipe != VK_NULL_HANDLE) vk.vkDestroyPipeline(device, gridPipe, nullptr);
            if (evalPipeLayout != VK_NULL_HANDLE) vk.vkDestroyPipelineLayout(device, evalPipeLayout, nullptr);
            if (applyPipeLayout != VK_NULL_HANDLE) vk.vkDestroyPipelineLayout(device, applyPipeLayout, nullptr);
            if (gridPipeLayout != VK_NULL_HANDLE) vk.vkDestroyPipelineLayout(device, gridPipeLayout, nullptr);
            if (evalLayout != VK_NULL_HANDLE) vk.vkDestroyDescriptorSetLayout(device, evalLayout, nullptr);
            if (applyLayout != VK_NULL_HANDLE) vk.vkDestroyDescriptorSetLayout(device, applyLayout, nullptr);
            if (gridLayout != VK_NULL_HANDLE) vk.vkDestroyDescriptorSetLayout(device, gridLayout, nullptr);
            if (descPool != VK_NULL_HANDLE) vk.vkDestroyDescriptorPool(device, descPool, nullptr);
            if (atlasSampler != VK_NULL_HANDLE) vk.vkDestroySampler(device, atlasSampler, nullptr);
            if (atlasView != VK_NULL_HANDLE) vk.vkDestroyImageView(device, atlasView, nullptr);
            if (atlasImage != VK_NULL_HANDLE) vk.vkDestroyImage(device, atlasImage, nullptr);
            if (atlasMemory != VK_NULL_HANDLE) vk.vkFreeMemory(device, atlasMemory, nullptr);
            if (fence != VK_NULL_HANDLE) vk.vkDestroyFence(device, fence, nullptr);
            if (cmdPool != VK_NULL_HANDLE) vk.vkDestroyCommandPool(device, cmdPool, nullptr);
            vk.vkDestroyDevice(device, nullptr);
            device = VK_NULL_HANDLE;
        }
        if (instance != VK_NULL_HANDLE) {
            vk.vkDestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
        vk.unload();
    }
};

inline void writeCand(float *dst, int idx, const RawCandidate &c) {
    float *p = dst + static_cast<size_t>(idx) * kEvalCandFloats;
    p[0] = c.cx;
    p[1] = c.cy;
    p[2] = c.rx;
    p[3] = c.ry;
    p[4] = c.theta;
    p[5] = c.skew;
    p[6] = c.alpha;
    p[7] = static_cast<float>(c.shapeIdx);
}

inline RawCandidate readCand(const float *src, int idx) {
    const float *p = src + static_cast<size_t>(idx) * kEvalCandFloats;
    return {p[0], p[1], p[2], p[3], p[4], p[5], p[6], static_cast<int>(std::lround(p[7]))};
}

} // namespace

bool multiShapeVulkanAvailable() {
    VkApi vk;
    if (!vk.loadLibrary()) {
        return false;
    }
    vk.unload();
    return true;
}

bool runMultiShapeGeometrize(
    const MultiShapeOptions &options,
    const ShapeGeometryStore &store,
    const std::atomic_bool *cancelFlag,
    const std::function<void(const MultiShapeProgress &)> &onProgress,
    MultiShapeOutput *outResult,
    QString *outError) {
    if (outResult == nullptr) {
        return false;
    }
    *outResult = {};
    if (options.sourceImage.isNull()) {
        if (outError != nullptr) {
            *outError = QStringLiteral("Source image is empty.");
        }
        return false;
    }

    QElapsedTimer totalTimer;
    totalTimer.start();

    QImage work = options.sourceImage.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    const int maxDim = std::max(work.width(), work.height());
    if (options.maxResolution > 0 && maxDim > options.maxResolution) {
        const double scale = static_cast<double>(options.maxResolution) / static_cast<double>(maxDim);
        work = work.scaled(std::max(1, static_cast<int>(std::lround(work.width() * scale))),
                           std::max(1, static_cast<int>(std::lround(work.height() * scale))),
                           Qt::IgnoreAspectRatio,
                           Qt::SmoothTransformation)
                   .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    }

    const int w = work.width();
    const int h = work.height();
    const size_t nPix = static_cast<size_t>(w) * h;

    std::vector<uint32_t> targetPacked(nPix);
    double sumR = 0.0;
    double sumG = 0.0;
    double sumB = 0.0;
    double opaqueCount = 0.0;
    bool hasTransparency = false;
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = work.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            const uint8_t r = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t b = row[x * 4 + 2];
            const uint8_t a = row[x * 4 + 3];
            targetPacked[static_cast<size_t>(y) * w + static_cast<size_t>(x)] = packUnorm4x8(r, g, b, a);
            if (a > 1) {
                sumR += r;
                sumG += g;
                sumB += b;
                opaqueCount += 1.0;
            } else {
                hasTransparency = true;
            }
        }
    }

    uint8_t bgR = 0;
    uint8_t bgG = 0;
    uint8_t bgB = 0;
    if (opaqueCount > 0.0) {
        bgR = static_cast<uint8_t>(std::clamp(std::lround(sumR / opaqueCount), 0L, 255L));
        bgG = static_cast<uint8_t>(std::clamp(std::lround(sumG / opaqueCount), 0L, 255L));
        bgB = static_cast<uint8_t>(std::clamp(std::lround(sumB / opaqueCount), 0L, 255L));
    }

    const bool useTransparentInit = hasTransparency && options.protectTransparency;
    std::vector<uint64_t> initialCurrent(nPix, useTransparentInit
        ? packHalf4(0.0f, 0.0f, 0.0f, 0.0f)
        : packHalf4(bgR / 255.0f, bgG / 255.0f, bgB / 255.0f, 1.0f));

    MultiShapeGpuContext gpu;
    if (!gpu.initInstanceAndDevice(outError)) {
        return false;
    }

    const QVector<int> presetIds = multiShapePresetIds(options.preset, store);
    const int maxLayers = std::max(1, static_cast<int>(gpu.devProps.limits.maxImageArrayLayers));
    const int tileSize = (options.atlasTileSize >= 256) ? 256 : 128;
    const AtlasData atlas = buildShapeAtlas(store, presetIds, maxLayers, tileSize);
    if (atlas.meta.isEmpty()) {
        if (outError != nullptr) {
            *outError = QStringLiteral("No valid Forza shape geometries were loaded for the selected preset.");
        }
        return false;
    }

    const bool usePixelWeights = options.edgeWeight > 0.0f;
    const std::vector<float> pixelWeights = buildEdgeWeights(targetPacked, w, h, options.edgeWeight);
    const float effectiveSpillPenalty = options.spillPenalty * (usePixelWeights ? (1.0f + options.edgeWeight * 0.45f) : 1.0f);
    const float wR = options.perceptualRgb ? 0.90f : 1.0f;
    const float wG = options.perceptualRgb ? 1.25f : 1.0f;
    const float wB = options.perceptualRgb ? 0.85f : 1.0f;

    const int randCount = std::clamp(options.randomSamples, 256, 200000);
    const int mutCount = std::clamp(options.mutatedSamples, 0, 50000);
    const int hcRounds = mutCount > 0 ? std::clamp(mutCount / 512, 1, 16) : 0;
    const int hcPerRound = hcRounds > 0 ? std::max(1, mutCount / hcRounds) : 0;
    const int batchCap = std::max({1, randCount, hcPerRound});
    const int gridSize = std::clamp(options.errorGridSize, 16, 128);

    if (!gpu.uploadAtlasAndImages(atlas, targetPacked, initialCurrent, pixelWeights, tileSize,
                                  w, h, batchCap, gridSize, outError)) {
        return false;
    }
    if (!gpu.computeInitialGrid(useTransparentInit, usePixelWeights)) {
        if (outError != nullptr) {
            *outError = QStringLiteral("Failed to compute initial error grid on Vulkan GPU.");
        }
        return false;
    }

    VoseSampler sampler;
    sampler.init(gridSize, gridSize, w, h);
    sampler.rebuild(static_cast<const float *>(gpu.gridBuf.mapped));

    const uint64_t seed = options.seed > 0
        ? static_cast<uint64_t>(options.seed)
        : static_cast<uint64_t>(totalTimer.nsecsElapsed()) ^ 0x9E3779B97F4A7C15ULL;
    std::mt19937_64 rng(seed);
    auto rand01 = [&]() -> float {
        return static_cast<float>(rng() >> 40) * (1.0f / 16777216.0f);
    };

    const int shapeTypeCount = atlas.meta.size();
    const float maxRadius = static_cast<float>(std::max(w, h)) * 0.42f;
    const float minRadius = options.allowFineMinRadius
        ? std::max(1.0f, static_cast<float>(std::min(w, h)) * 0.004f)
        : std::max(2.0f, static_cast<float>(std::min(w, h)) * 0.008f);
    const int totalBudget = std::max(1, options.maxShapes);
    const bool protectBounds = options.protectTransparency;
    const float maxSpillRatio = protectBounds ? std::max(0.0f, options.maxSpillRatio) : 0.0f;
    const int hcTopK = std::clamp(options.hcTopK, 1, 16);
    const float fineStrideStart = std::clamp(options.fineStrideStart, 0.0f, 1.0f);
    const float coarseStrideEnd = std::min(0.25f, fineStrideStart * 0.5f);

    MultiShapeOutput result;
    result.imageSize = QSize(w, h);
    result.deviceName = gpu.deviceName;
    result.shapes.reserve(totalBudget + 1);
    QSet<quint16> usedShapeIds;

    if (!useTransparentInit && options.includeBackground) {
        MultiShapeResultItem bg;
        bg.shapeId = 101;
        bg.cx = w * 0.5;
        bg.cy = h * 0.5;
        bg.rx = w * 0.5;
        bg.ry = h * 0.5;
        bg.thetaDeg = 0.0;
        bg.skew = 0.0;
        bg.colorBgra = {bgB, bgG, bgR, 255};
        bg.isBackground = true;
        result.shapes.push_back(bg);
    }

    QElapsedTimer previewTimer;
    previewTimer.start();

    int accepted = 0;
    int noImprove = 0;
    const bool allowSkew = options.allowSkew;
    const bool forceOpaque = options.forceOpaque;

    while (accepted < totalBudget) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            break;
        }

        const float progress = static_cast<float>(accepted) / static_cast<float>(totalBudget);
        // Evaluate larger shapes early with coarser stride, finer shapes later with stride 1.
        const int evalStride = (noImprove > 2 || progress >= fineStrideStart) ? 1
            : (progress < coarseStrideEnd ? 3 : 2);
        const float radiusShrink = std::pow(1.0f - progress * 0.85f, 1.35f);
        const float retryShrink = (noImprove > 2) ? std::pow(0.68f, static_cast<float>(noImprove - 2)) : 1.0f;
        const float curMaxR = std::max(minRadius * 2.0f, maxRadius * radiusShrink * retryShrink);
        const float hcMaxR = std::max(minRadius * 2.5f, curMaxR * 1.15f);

        auto *candPtr = static_cast<float *>(gpu.candBuf.mapped);
        for (int i = 0; i < randCount; ++i) {
            RawCandidate c;
            if (rand01() < 0.82f) {
                sampler.sample(rng, &c.cx, &c.cy);
            } else {
                c.cx = rand01() * static_cast<float>(w);
                c.cy = rand01() * static_cast<float>(h);
            }
            if (options.elongatedRatio > 0.0f && rand01() < options.elongatedRatio) {
                // Dedicated elongated strokes for crisp hair highlights, outlines, and eyelashes.
                const float major = minRadius * 2.0f + std::pow(rand01(), 1.1f) * std::max(1.0f, curMaxR - minRadius * 2.0f);
                const float minorMax = std::max(minRadius * 0.9f, std::min(curMaxR * 0.22f, major * 0.28f));
                const float minor = std::max(0.85f, minRadius * 0.55f) + rand01() * std::max(0.2f, minorMax - std::max(0.85f, minRadius * 0.55f));
                if (rand01() < 0.5f) {
                    c.rx = major;
                    c.ry = minor;
                } else {
                    c.rx = minor;
                    c.ry = major;
                }
            } else {
                // Bias toward smaller/medium shapes as detail grows.
                const float u1 = std::pow(rand01(), 1.6f);
                const float u2 = std::pow(rand01(), 1.6f);
                c.rx = minRadius + u1 * (curMaxR - minRadius);
                c.ry = minRadius + u2 * (curMaxR - minRadius);
            }
            c.theta = rand01() * 360.0f;
            c.skew = (allowSkew && rand01() < 0.30f) ? ((rand01() * 2.0f - 1.0f) * 0.45f) : 0.0f;
            if (forceOpaque) {
                c.alpha = 1.0f;
            } else if (options.progressiveOpacity && progress < 0.22f) {
                c.alpha = 0.85f + rand01() * 0.15f;
            } else if (options.progressiveOpacity && progress < 0.50f) {
                c.alpha = 0.55f + rand01() * 0.45f;
            } else {
                c.alpha = useTransparentInit ? (0.45f + rand01() * 0.55f) : (0.35f + rand01() * 0.65f);
            }
            c.shapeIdx = static_cast<int>(rng() % static_cast<uint64_t>(shapeTypeCount));
            writeCand(candPtr, i, c);
        }

        if (!gpu.evalBatch(randCount, evalStride, useTransparentInit, effectiveSpillPenalty,
                           protectBounds, maxSpillRatio, usePixelWeights, wR, wG, wB)) {
            if (outError != nullptr) {
                *outError = QStringLiteral("Vulkan eval dispatch failed.");
            }
            return false;
        }

        // Keep top K candidates to diversify hill-climbing.
        struct Ranked {
            float score = 1e30f;
            float r = 0.0f, g = 0.0f, b = 0.0f;
            RawCandidate cand;
        };
        std::vector<Ranked> top(static_cast<size_t>(hcTopK));
        const auto *resPtr = static_cast<const float *>(gpu.resultBuf.mapped);
        for (int i = 0; i < randCount; ++i) {
            const float score = resPtr[static_cast<size_t>(i) * kEvalResFloats + 0];
            if (!std::isfinite(score) || score >= top.back().score) {
                continue;
            }
            Ranked entry;
            entry.score = score;
            entry.r = resPtr[static_cast<size_t>(i) * kEvalResFloats + 1];
            entry.g = resPtr[static_cast<size_t>(i) * kEvalResFloats + 2];
            entry.b = resPtr[static_cast<size_t>(i) * kEvalResFloats + 3];
            entry.cand = readCand(candPtr, i);
            top.back() = entry;
            for (int k = static_cast<int>(top.size()) - 1; k > 0; --k) {
                if (top[k].score < top[k - 1].score) {
                    std::swap(top[k], top[k - 1]);
                } else {
                    break;
                }
            }
        }

        Ranked best = top[0];
        if (best.score < 0.0f && hcRounds > 0 && hcPerRound > 0) {
            const float moveBase = std::max(2.0f, static_cast<float>(std::min(w, h)) * (0.04f - 0.025f * progress));
            const float scaleBase = std::max(1.5f, curMaxR * 0.25f);
            for (int round = 0; round < hcRounds; ++round) {
                const float decay = std::max(0.18f, 1.0f - static_cast<float>(round) / static_cast<float>(hcRounds));
                for (int i = 0; i < hcPerRound; ++i) {
                    const RawCandidate &seedCand = (round == 0 && i < hcPerRound / 2)
                        ? top[static_cast<size_t>(i % hcTopK)].cand
                        : best.cand;
                    RawCandidate c = seedCand;
                    const float roll = rand01();
                    if (roll < 0.14f && shapeTypeCount > 1) {
                        // Try a different Forza shape at the exact same spot!
                        c.shapeIdx = static_cast<int>(rng() % static_cast<uint64_t>(shapeTypeCount));
                    } else {
                        c.cx = std::clamp(c.cx + (rand01() * 2.0f - 1.0f) * moveBase * decay, 0.0f, static_cast<float>(w - 1));
                        c.cy = std::clamp(c.cy + (rand01() * 2.0f - 1.0f) * moveBase * decay, 0.0f, static_cast<float>(h - 1));
                        c.rx = std::clamp(c.rx + (rand01() * 2.0f - 1.0f) * scaleBase * decay, 0.85f, hcMaxR);
                        c.ry = std::clamp(c.ry + (rand01() * 2.0f - 1.0f) * scaleBase * decay, 0.85f, hcMaxR);
                        c.theta = std::fmod(c.theta + (rand01() * 2.0f - 1.0f) * 35.0f * decay + 360.0f, 360.0f);
                        if (allowSkew && rand01() < 0.40f) {
                            c.skew = std::clamp(c.skew + (rand01() * 2.0f - 1.0f) * 0.25f * decay, -0.55f, 0.55f);
                        }
                        if (!forceOpaque) {
                            const float minA = (options.progressiveOpacity && progress < 0.22f) ? 0.80f
                                : (useTransparentInit ? 0.30f : 0.15f);
                            c.alpha = std::clamp(c.alpha + (rand01() * 2.0f - 1.0f) * 0.25f * decay, minA, 1.0f);
                        }
                    }
                    writeCand(candPtr, i, c);
                }
                if (!gpu.evalBatch(hcPerRound, evalStride, useTransparentInit, effectiveSpillPenalty,
                                   protectBounds, maxSpillRatio, usePixelWeights, wR, wG, wB)) {
                    if (outError != nullptr) {
                        *outError = QStringLiteral("Vulkan hill-climb dispatch failed.");
                    }
                    return false;
                }
                for (int i = 0; i < hcPerRound; ++i) {
                    const float score = resPtr[static_cast<size_t>(i) * kEvalResFloats + 0];
                    if (std::isfinite(score) && score < best.score) {
                        best.score = score;
                        best.r = resPtr[static_cast<size_t>(i) * kEvalResFloats + 1];
                        best.g = resPtr[static_cast<size_t>(i) * kEvalResFloats + 2];
                        best.b = resPtr[static_cast<size_t>(i) * kEvalResFloats + 3];
                        best.cand = readCand(candPtr, i);
                    }
                }
            }
        }

        // Exact full-resolution re-evaluation before accepting.
        writeCand(candPtr, 0, best.cand);
        if (!gpu.evalBatch(1, 1, useTransparentInit, effectiveSpillPenalty,
                           protectBounds, maxSpillRatio, usePixelWeights, wR, wG, wB)) {
            if (outError != nullptr) {
                *outError = QStringLiteral("Vulkan final eval dispatch failed.");
            }
            return false;
        }
        const float finalScore = resPtr[0];
        if (!std::isfinite(finalScore) || finalScore >= kMinImproveDelta) {
            ++noImprove;
            if (noImprove >= kMaxNoImproveRetries) {
                break;
            }
            continue;
        }
        noImprove = 0;
        const float optR = std::clamp(resPtr[1], 0.0f, 1.0f);
        const float optG = std::clamp(resPtr[2], 0.0f, 1.0f);
        const float optB = std::clamp(resPtr[3], 0.0f, 1.0f);

        if (!gpu.applyAndUpdateGrid(best.cand, optR, optG, optB, useTransparentInit, usePixelWeights)) {
            if (outError != nullptr) {
                *outError = QStringLiteral("Vulkan apply dispatch failed.");
            }
            return false;
        }
        sampler.rebuild(static_cast<const float *>(gpu.gridBuf.mapped));

        const ShapeMeta &meta = atlas.meta[best.cand.shapeIdx];
        MultiShapeResultItem item;
        item.shapeId = meta.shapeId;
        item.cx = best.cand.cx;
        item.cy = best.cand.cy;
        item.rx = best.cand.rx;
        item.ry = best.cand.ry;
        item.halfW = meta.halfW;
        item.halfH = meta.halfH;
        item.thetaDeg = best.cand.theta;
        item.skew = best.cand.skew;
        item.colorBgra = {
            static_cast<quint8>(std::lround(optB * 255.0f)),
            static_cast<quint8>(std::lround(optG * 255.0f)),
            static_cast<quint8>(std::lround(optR * 255.0f)),
            static_cast<quint8>(std::lround(std::clamp(best.cand.alpha, 0.0f, 1.0f) * 255.0f)),
        };
        result.shapes.push_back(item);
        usedShapeIds.insert(meta.shapeId);
        ++accepted;

        if (onProgress) {
            const bool emitPreview = (previewTimer.elapsed() >= options.previewIntervalMs) || (accepted == totalBudget);
            MultiShapeProgress prog;
            prog.step = accepted;
            prog.total = totalBudget;
            prog.uniqueShapesUsed = usedShapeIds.size();
            prog.latestShapeId = meta.shapeId;
            prog.msPerShape = static_cast<double>(totalTimer.elapsed()) / static_cast<double>(accepted);
            prog.deviceName = gpu.deviceName;
            if (emitPreview) {
                prog.preview = gpu.readPreview();
                previewTimer.restart();
            }
            onProgress(prog);
        }
    }

    result.finalPreview = gpu.readPreview();
    result.uniqueShapesUsed = usedShapeIds.size();
    result.elapsedMs = static_cast<double>(totalTimer.elapsed());
    *outResult = std::move(result);
    return true;
}

#endif // FLS_HAS_VULKAN

} // namespace gui
