#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mlvapp {
namespace lookassist {

enum class NeutralWbDecision {
    AppliedNeutralSurfaceLock,
    AppliedSessionAnchor,
    PreservedManualOverride,
    PreservedLowNeutralCoverage,
    PreservedMixedLighting,
    PreservedCreativeIlluminant,
    PreservedInvalidInput
};

inline const char* neutralWbDecisionReason(NeutralWbDecision d) {
    switch (d) {
        case NeutralWbDecision::AppliedNeutralSurfaceLock:    return "neutral-surface-lock";
        case NeutralWbDecision::AppliedSessionAnchor:         return "session-anchor-lock";
        case NeutralWbDecision::PreservedManualOverride:      return "manual-override";
        case NeutralWbDecision::PreservedLowNeutralCoverage:  return "low-neutral-coverage";
        case NeutralWbDecision::PreservedMixedLighting:       return "mixed-lighting";
        case NeutralWbDecision::PreservedCreativeIlluminant:  return "creative-warm-or-cool";
        case NeutralWbDecision::PreservedInvalidInput:        return "invalid-input";
    }
    return "unknown";
}

// Why a clip ended as PreservedLowNeutralCoverage, measured on the clip itself. Only LittleNeutralSurface may take a
// session anchor: in every other case the anchor would recolour a clip that another guard protects.
// A clip that shows only paint-like tiles counts as LittleNeutralSurface although by colour alone a deep red light and an
// orange court are the same thing: whoever wires this solver into the app has to settle that case first.
enum class LowCoverageCause {
    NotLowCoverage,         // the decision is another one
    LittleNeutralSurface,   // ordinary light or painted surfaces (an orange court), just too little wall
    SkinTones,              // skin fills a large enough part of what the clip shows; at half of it, whatever the wall share
    LightOutsideLimits,     // the clip's own light, that of enough of its tiles, or that of its wall is outside the Kelvin limits
    MixedLight,             // the tiles that show light, or the wall tiles alone, do not agree on its colour
    NoUsableEstimate        // too dark or too bright to measure any light
};

inline const char* lowCoverageReason(LowCoverageCause c) {
    switch (c) {
        case LowCoverageCause::SkinTones:            return "low-neutral-coverage-skin";
        case LowCoverageCause::LightOutsideLimits:   return "low-neutral-coverage-creative-light";
        case LowCoverageCause::MixedLight:           return "low-neutral-coverage-mixed-light";
        case LowCoverageCause::NoUsableEstimate:     return "low-neutral-coverage-no-light-estimate";
        case LowCoverageCause::LittleNeutralSurface:
        case LowCoverageCause::NotLowCoverage:       break;
    }
    return neutralWbDecisionReason(NeutralWbDecision::PreservedLowNeutralCoverage);
}

struct NeutralWbConfig {
    int gridCols = 12;
    int gridRows = 8;
    float minLuma = 0.25f;          // ~64 / 255
    float maxLuma = 0.80f;          // ~204 / 255
    float maxSaturation = 0.30f;    // excludes orange courts, turf, saturated jerseys
    float maxTextureStd = 0.09f;    // prefers smooth walls/ceilings/concrete
    float minCoverage = 0.15f;      // require >= 15% qualifying neutral tiles
    float maxSpread = 0.055f;       // tile-to-tile spread of r/(r+g+b) and b/(r+g+b) (rejects mixed light)
    float minEstimatedKelvin = 2700.0f; // preserves candlelight / deep sunset
    float maxEstimatedKelvin = 7500.0f; // preserves blue hour / extreme stage blue
    float dampingStrength = 0.80f;  // natural pull without sterilizing warmth
    float minGainR = 0.84f;
    float maxGainR = 1.16f;
    float minGainG = 0.90f;
    float maxGainG = 1.10f;
    float minGainB = 0.84f;
    float maxGainB = 1.22f;
    bool excludeSkinTones = true;
    bool manualOverride = false;
};

struct NeutralWbTile {
    bool valid = false;
    float meanR = 0.0f;
    float meanG = 0.0f;
    float meanB = 0.0f;
    float meanLuma = 0.0f;
    float lumaStd = 0.0f;
    float saturation = 0.0f;
    bool isSkinLike = false;
};

struct NeutralWbResult {
    NeutralWbDecision decision = NeutralWbDecision::PreservedInvalidInput;
    LowCoverageCause lowCoverageCause = LowCoverageCause::NotLowCoverage;
    bool applied = false;
    float gainR = 1.0f;
    float gainG = 1.0f;
    float gainB = 1.0f;
    float coverage = 0.0f;          // fraction of grid tiles passing neutral gates
    float illuminantSpread = 0.0f;  // stddev of normalized r/(r+g+b) and b/(r+g+b)
    float estimatedKelvin = 5500.0f;
    float meanNeutralR = 0.0f;
    float meanNeutralG = 0.0f;
    float meanNeutralB = 0.0f;
    int64_t qualifyingTiles = 0;
    int64_t totalTiles = 0;

    const char* reason() const {
        return decision == NeutralWbDecision::PreservedLowNeutralCoverage
            ? lowCoverageReason(lowCoverageCause)
            : neutralWbDecisionReason(decision);
    }
};

struct SessionNeutralAnchor {
    bool valid = false;
    float meanR = 0.0f;
    float meanG = 0.0f;
    float meanB = 0.0f;
    float gainR = 1.0f;
    float gainG = 1.0f;
    float gainB = 1.0f;
    float estimatedKelvin = 5500.0f;
    int contributingClips = 0;
};

namespace detail {

inline float clampf(float v, float lo, float hi) {
    return std::max(lo, std::min(hi, v));
}

inline float medianOf(std::vector<float> v) {
    if (v.empty()) return 0.0f;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return (n % 2 == 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

inline bool isLikelySkinYCbCr(float r, float g, float b) {
    // Tightened BT.601 YCbCr skin locus that excludes true portraits/hands
    // without misclassifying mildly warm indoor concrete/gray walls as skin.
    const float mx = std::max({r, g, b});
    const float mn = std::min({r, g, b});
    const float sat = (mx > 1e-5f) ? ((mx - mn) / mx) : 0.0f;
    if (sat < 0.24f) return false;
    const float cb = 128.0f + (-0.168736f * r - 0.331264f * g + 0.5f * b) * 255.0f;
    const float cr = 128.0f + (0.5f * r - 0.418688f * g - 0.081312f * b) * 255.0f;
    return (cb >= 77.0f && cb <= 122.0f && cr >= 140.0f && cr <= 173.0f);
}

constexpr float kWarmestEstimateKelvin = 1500.0f; // the estimate is clamped here, at a red/blue ratio of about 4.7

// Fast monotonic R/B ratio -> approximate correlated color temperature (Kelvin).
// Calibrated for neutral indoor/daylight drift gating (not a spectral colorimeter).
inline float estimateKelvinFromRgb(float r, float g, float b) {
    (void)g;
    if (r <= 1e-5f || b <= 1e-5f) return 5500.0f;
    const float ratio = r / b;
    // ratio 2.2 -> ~2335K, 1.5 -> ~3240K, 1.0 -> 5500K, 0.85 -> ~7630K, 0.7 -> ~14200K.
    // The creative limits of NeutralWbConfig sit at ratio ~1.83 (2700K) and ~0.856 (7500K).
    // KelvinEstimateMatchesItsComment in the console suite pins these numbers.
    const float logRatio = std::log(ratio);
    const float invT = (1.0f / 5500.0f) + logRatio * (1.0f / 3200.0f);
    if (invT <= 1e-6f) return 12000.0f;
    return clampf(1.0f / invT, kWarmestEstimateKelvin, 15000.0f);
}

// The estimate for a tile of any colour. A channel that is clipped to zero counts as a very small one: deep tungsten with no
// blue left is very warm, not the 5500K that estimateKelvinFromRgb() returns when it cannot form the ratio.
inline float estimateOwnLightKelvin(float r, float g, float b) {
    return estimateKelvinFromRgb(std::max(r, 1e-4f), g, std::max(b, 1e-4f));
}

// A painted surface (an orange court, a red mat) says nothing about the light. It counts as paint only when it is redder than
// any light the estimate can describe AND has less green than the geometric mean of its red and blue, where warm light has
// more. Every other colour counts as light, so a doubtful clip is left as it is.
inline bool isPaintNotLight(const NeutralWbTile& t) {
    return estimateOwnLightKelvin(t.meanR, t.meanG, t.meanB) <= kWarmestEstimateKelvin
        && t.meanG * t.meanG < t.meanR * t.meanB;
}

// Tile-to-tile chromaticity spread. The one measure of mixed light, for the wall tiles of the direct lock and for every tile
// that shows light when there is too little wall. Compared with NeutralWbConfig::maxSpread. `tiles` must not be empty.
inline float chromaticitySpread(const std::vector<NeutralWbTile>& tiles) {
    double sumCr = 0.0, sumCb = 0.0, varCr = 0.0, varCb = 0.0;
    std::vector<float> chromR, chromB;
    for (const auto& t : tiles) {
        const float s = std::max(t.meanR + t.meanG + t.meanB, 1e-5f);
        chromR.push_back(t.meanR / s);
        chromB.push_back(t.meanB / s);
        sumCr += chromR.back();
        sumCb += chromB.back();
    }
    const float meanCr = static_cast<float>(sumCr / tiles.size());
    const float meanCb = static_cast<float>(sumCb / tiles.size());
    for (size_t i = 0; i < tiles.size(); ++i) {
        const double dr = chromR[i] - meanCr;
        const double db = chromB[i] - meanCb;
        varCr += dr * dr;
        varCb += db * db;
    }
    return std::sqrt(static_cast<float>((varCr + varCb) / tiles.size()));
}

inline NeutralWbResult finalizeFromRgb(
    float nr, float ng, float nb,
    float coverage, float spread,
    int64_t qualTiles, int64_t totalTiles,
    const NeutralWbConfig& cfg,
    NeutralWbDecision applyKind)
{
    NeutralWbResult out;
    out.coverage = coverage;
    out.illuminantSpread = spread;
    out.qualifyingTiles = qualTiles;
    out.totalTiles = totalTiles;
    out.meanNeutralR = nr;
    out.meanNeutralG = ng;
    out.meanNeutralB = nb;
    out.estimatedKelvin = estimateKelvinFromRgb(nr, ng, nb);

    if (out.estimatedKelvin < cfg.minEstimatedKelvin || out.estimatedKelvin > cfg.maxEstimatedKelvin) {
        out.decision = NeutralWbDecision::PreservedCreativeIlluminant;
        return out;
    }

    const float target = (nr + ng + nb) / 3.0f;
    const float rawR = target / std::max(nr, 1e-4f);
    const float rawG = target / std::max(ng, 1e-4f);
    const float rawB = target / std::max(nb, 1e-4f);

    out.gainR = clampf(1.0f + cfg.dampingStrength * (rawR - 1.0f), cfg.minGainR, cfg.maxGainR);
    out.gainG = clampf(1.0f + cfg.dampingStrength * (rawG - 1.0f), cfg.minGainG, cfg.maxGainG);
    out.gainB = clampf(1.0f + cfg.dampingStrength * (rawB - 1.0f), cfg.minGainB, cfg.maxGainB);
    out.applied = true;
    out.decision = applyKind;
    return out;
}

inline bool isOutsideLimits(float kelvin, const NeutralWbConfig& cfg) {
    return kelvin < cfg.minEstimatedKelvin || kelvin > cfg.maxEstimatedKelvin;
}

// The colour of a set of tiles, each channel by its own median: a stray slightly tinted tile does not move it.
inline NeutralWbTile medianTile(const std::vector<NeutralWbTile>& tiles) {
    std::vector<float> rs, gs, bs;
    for (const auto& t : tiles) {
        rs.push_back(t.meanR);
        gs.push_back(t.meanG);
        bs.push_back(t.meanB);
    }
    NeutralWbTile m;
    m.meanR = medianOf(rs);
    m.meanG = medianOf(gs);
    m.meanB = medianOf(bs);
    return m;
}

inline float medianLightKelvin(const std::vector<NeutralWbTile>& tiles) {
    const NeutralWbTile m = medianTile(tiles);
    return estimateOwnLightKelvin(m.meanR, m.meanG, m.meanB);
}

// Sums over some of the pixels of a tile, and the tile they give.
struct TileSums {
    double r = 0.0, g = 0.0, b = 0.0, y = 0.0, y2 = 0.0;
    int64_t count = 0;

    void add(float pr, float pg, float pb) {
        const float luma = 0.2126f * pr + 0.7152f * pg + 0.0722f * pb;
        r += pr;
        g += pg;
        b += pb;
        y += luma;
        y2 += static_cast<double>(luma) * static_cast<double>(luma);
        ++count;
    }

    // `count` must not be 0.
    NeutralWbTile tile() const {
        NeutralWbTile t;
        t.meanR = static_cast<float>(r / count);
        t.meanG = static_cast<float>(g / count);
        t.meanB = static_cast<float>(b / count);
        t.meanLuma = static_cast<float>(y / count);
        const float var = std::max(0.0f, static_cast<float>(y2 / count) - t.meanLuma * t.meanLuma);
        t.lumaStd = std::sqrt(var);
        const float mx = std::max({t.meanR, t.meanG, t.meanB});
        const float mn = std::min({t.meanR, t.meanG, t.meanB});
        t.saturation = (mx > 1e-5f) ? ((mx - mn) / mx) : 0.0f;
        return t;
    }
};

inline bool isInLumaRange(const NeutralWbTile& t, const NeutralWbConfig& cfg) {
    return t.meanLuma >= cfg.minLuma && t.meanLuma <= cfg.maxLuma;
}

// The gates of a wall tile, apart from skin: luma, saturation and texture.
inline bool looksLikeWall(const NeutralWbTile& t, const NeutralWbConfig& cfg) {
    return isInLumaRange(t, cfg) && t.saturation <= cfg.maxSaturation && t.lumaStd <= cfg.maxTextureStd;
}

// What a set of tiles says about the light: MixedLight, LightOutsideLimits, or LittleNeutralSurface for no objection.
inline LowCoverageCause judgeLight(const std::vector<NeutralWbTile>& tiles, const NeutralWbConfig& cfg) {
    if (tiles.empty()) return LowCoverageCause::LittleNeutralSurface;
    if (chromaticitySpread(tiles) > cfg.maxSpread) return LowCoverageCause::MixedLight;
    return isOutsideLimits(medianLightKelvin(tiles), cfg) ? LowCoverageCause::LightOutsideLimits
                                                          : LowCoverageCause::LittleNeutralSurface;
}

// The tiles of a frame that say something about its light. A tile that holds some skin has two colours: the mean of all its
// pixels, and the mean of its pixels that are not skin. Tiles measured in different ways must not be compared: skin in some of
// them would look like a second light.
struct LightTiles {
    std::vector<NeutralWbTile> visible;       // in the luma range or skin-like; half-skin tiles by their wall, the others whole
    std::vector<NeutralWbTile> visibleWhole;  // the same tiles, every one by all its pixels
    std::vector<NeutralWbTile> visibleNoSkin; // the frame without its skin: any tile whose other pixels are in the luma range
    std::vector<NeutralWbTile> wall;          // the qualifying tiles, by all their pixels
    std::vector<NeutralWbTile> wallNoSkin;    // the wall of the frame without its skin: any tile whose other pixels look like wall
    bool hasHalfSkinWall = false;             // at least one tile is exactly half skin and its other pixels look like wall
};

// The one place that judges the light of the wall, for the direct lock and for a clip with too little wall. The wall tiles are
// asked first and by themselves, however few they are. Tiles of exactly half skin are heard only when the wall tiles do not
// object, so they can add an objection and never take one away. When they are heard, every tile is measured by its pixels that
// are not skin, as if the frame had no skin. A tile whose other pixels do not look like wall is left out of this second step,
// also when it qualifies: its full mean would be a second light that is only skin, and its other pixels alone (a window beside
// a face) are no wall. `judged` receives the tiles that the answer is about.
inline LowCoverageCause judgeWallLight(
    const LightTiles& tiles,
    const NeutralWbConfig& cfg,
    std::vector<NeutralWbTile>& judged)
{
    judged = tiles.wall;
    const LowCoverageCause wallCause = judgeLight(judged, cfg);
    if (wallCause != LowCoverageCause::LittleNeutralSurface || !tiles.hasHalfSkinWall) return wallCause;
    judged = tiles.wallNoSkin;
    return judgeLight(judged, cfg);
}

// What the visible tiles of a clip say about its light, paint left out.
struct ClipLight {
    bool shown = false;         // at least one tile shows light
    float kelvin = 5500.0f;     // of the median light
    float spread = 0.0f;
    float outsideShare = 0.0f;  // the part of the visible tiles that shows light outside the Kelvin limits
};

inline ClipLight measureClipLight(const std::vector<NeutralWbTile>& visible, const NeutralWbConfig& cfg) {
    ClipLight out;
    std::vector<NeutralWbTile> light;
    size_t outsideTiles = 0;
    for (const auto& t : visible) {
        if (isPaintNotLight(t)) continue;
        if (isOutsideLimits(estimateOwnLightKelvin(t.meanR, t.meanG, t.meanB), cfg)) ++outsideTiles;
        light.push_back(t);
    }
    if (light.empty()) return out;
    out.shown = true;
    out.kelvin = medianLightKelvin(light);
    out.spread = chromaticitySpread(light);
    out.outsideShare = static_cast<float>(outsideTiles) / static_cast<float>(visible.size());
    return out;
}

inline bool hasShareOutside(const ClipLight& light, const NeutralWbConfig& cfg) {
    return light.outsideShare > 0.0f && light.outsideShare >= cfg.minCoverage;
}

// Says why a clip has too few neutral tiles.
// minCoverage is the one share used throughout: of the frame that must be visible, and of the visible part that must be skin
// or show light outside the Kelvin limits. The median alone is not enough: candlelight beside a blue-hour window has an
// ordinary median that no tile shows. ownKelvin (from that median) and spread are set when the clip shows any light colour;
// when the wall tiles decide, they are those of the tiles that judgeWallLight() judged.
// The order: the median light goes first because candlelight gives other things a skin colour too. Then half a clip of skin is
// the reason whatever the other tiles show. The wall tiles come last, so they only ever keep an anchor away.
inline LowCoverageCause explainLowCoverage(
    const LightTiles& tiles,
    int64_t totalTiles,
    const NeutralWbConfig& cfg,
    float& ownKelvin,
    float& spread)
{
    const std::vector<NeutralWbTile>& visible = tiles.visible;
    if (visible.empty()
        || static_cast<float>(visible.size()) / static_cast<float>(totalTiles) < cfg.minCoverage) {
        return LowCoverageCause::NoUsableEstimate;
    }

    size_t skinTiles = 0;
    for (const auto& t : visible) {
        if (t.isSkinLike) ++skinTiles;
    }
    const ClipLight light = measureClipLight(visible, cfg);
    if (light.shown) {
        ownKelvin = light.kelvin;
        spread = light.spread;
        if (isOutsideLimits(ownKelvin, cfg)) return LowCoverageCause::LightOutsideLimits;
    }
    if (skinTiles * 2u >= visible.size()) return LowCoverageCause::SkinTones;
    if (hasShareOutside(light, cfg)) return LowCoverageCause::LightOutsideLimits;

    // `visible` mixes tiles with and without their skin, so skin alone can make it spread. When every tile whole gives the other
    // answer, the frame without its skin decides. When both spread they are believed: candlelight on a wall reads as skin, and
    // the frame without its skin would lose it. Without a half-skin tile that shows wall, both are the same number.
    const float wholeSpread = measureClipLight(tiles.visibleWhole, cfg).spread;
    if (spread > cfg.maxSpread && wholeSpread > cfg.maxSpread) return LowCoverageCause::MixedLight;
    if (spread > cfg.maxSpread || wholeSpread > cfg.maxSpread) {
        const ClipLight noSkin = measureClipLight(tiles.visibleNoSkin, cfg);
        if (noSkin.spread > cfg.maxSpread) {
            spread = noSkin.spread;
            return LowCoverageCause::MixedLight;
        }
        if (noSkin.shown && (isOutsideLimits(noSkin.kelvin, cfg) || hasShareOutside(noSkin, cfg))) {
            ownKelvin = noSkin.kelvin;
            return LowCoverageCause::LightOutsideLimits;
        }
        spread = std::min(spread, wholeSpread);
    }
    if (skinTiles > 0
        && static_cast<float>(skinTiles) / static_cast<float>(visible.size()) >= cfg.minCoverage) {
        return LowCoverageCause::SkinTones;
    }
    std::vector<NeutralWbTile> judged;
    const LowCoverageCause wallCause = judgeWallLight(tiles, cfg, judged);
    if (wallCause != LowCoverageCause::LittleNeutralSurface) {
        ownKelvin = medianLightKelvin(judged);
        spread = chromaticitySpread(judged);
    }
    return wallCause;
}

} // namespace detail

// Solves neutral-surface white balance from normalized RGB float pixels [0..1]
// stored tightly as RGBRGB... with dimensions (width x height).
inline NeutralWbResult solveNeutralSurfaceWbFloat(
    const float* rgb,
    int width,
    int height,
    const NeutralWbConfig& cfg = NeutralWbConfig())
{
    NeutralWbResult res;
    if (cfg.manualOverride) {
        res.decision = NeutralWbDecision::PreservedManualOverride;
        return res;
    }
    if (!rgb || width < cfg.gridCols || height < cfg.gridRows || cfg.gridCols <= 0 || cfg.gridRows <= 0) {
        res.decision = NeutralWbDecision::PreservedInvalidInput;
        return res;
    }

    const int64_t totalTiles = static_cast<int64_t>(cfg.gridCols) * cfg.gridRows;
    res.totalTiles = totalTiles;

    detail::LightTiles tiles;
    tiles.wall.reserve(totalTiles);
    tiles.visible.reserve(totalTiles);

    // 64 bit throughout: tile index times frame size passes INT_MAX from a 50000 pixel side with as many tiles.
    for (int64_t ty = 0; ty < cfg.gridRows; ++ty) {
        const int64_t y0 = (ty * height) / cfg.gridRows;
        const int64_t y1 = ((ty + 1) * height) / cfg.gridRows;
        for (int64_t tx = 0; tx < cfg.gridCols; ++tx) {
            const int64_t x0 = (tx * width) / cfg.gridCols;
            const int64_t x1 = ((tx + 1) * width) / cfg.gridCols;

            detail::TileSums all, notSkin;
            bool finite = true;

            for (int64_t y = y0; y < y1; ++y) {
                const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(width) * 3u;
                for (int64_t x = x0; x < x1; ++x) {
                    const size_t idx = rowBase + static_cast<size_t>(x) * 3u;
                    finite = finite && std::isfinite(rgb[idx]) && std::isfinite(rgb[idx + 1]) && std::isfinite(rgb[idx + 2]);
                    const float r = detail::clampf(rgb[idx + 0], 0.0f, 1.0f);
                    const float g = detail::clampf(rgb[idx + 1], 0.0f, 1.0f);
                    const float b = detail::clampf(rgb[idx + 2], 0.0f, 1.0f);
                    all.add(r, g, b);
                    if (!cfg.excludeSkinTones || !detail::isLikelySkinYCbCr(r, g, b)) {
                        notSkin.add(r, g, b);
                    }
                }
            }
            // One sample that is not finite says that the tile was not measured: it is neither visible nor neutral.
            if (all.count <= 0 || !finite) continue;

            NeutralWbTile tile = all.tile();
            tile.isSkinLike = (notSkin.count * 2 <= all.count); // exactly half is skin
            const NeutralWbTile whole = tile;
            const NeutralWbTile noSkin = notSkin.count > 0 ? notSkin.tile() : NeutralWbTile();
            // A tile of exactly half skin is no wall to balance on, but when its other pixels look like wall they show the light.
            if (notSkin.count * 2 == all.count && detail::looksLikeWall(noSkin, cfg)) {
                tiles.hasHalfSkinWall = true;
                tile = noSkin;
                tile.isSkinLike = true; // still a skin tile in every share, but the skin is not taken for the colour of the light
            }

            if (detail::isInLumaRange(tile, cfg) || tile.isSkinLike) {
                tiles.visible.push_back(tile);
                tiles.visibleWhole.push_back(whole);
            }
            // Not asked of the whole tile: bright skin can lift it out of the luma range while its wall pixels are in it.
            if (notSkin.count > 0 && detail::isInLumaRange(noSkin, cfg)) tiles.visibleNoSkin.push_back(noSkin);
            if (notSkin.count > 0 && detail::looksLikeWall(noSkin, cfg)) tiles.wallNoSkin.push_back(noSkin);
            if (detail::looksLikeWall(tile, cfg) && !tile.isSkinLike) {
                tile.valid = true;
                tiles.wall.push_back(tile);
            }
        }
    }
    const std::vector<NeutralWbTile>& qualifying = tiles.wall;

    res.qualifyingTiles = static_cast<int64_t>(qualifying.size());
    res.coverage = static_cast<float>(qualifying.size()) / static_cast<float>(totalTiles);
    if (qualifying.empty() || res.coverage < cfg.minCoverage) {
        res.decision = NeutralWbDecision::PreservedLowNeutralCoverage;
        res.lowCoverageCause = detail::explainLowCoverage(
            tiles, totalTiles, cfg, res.estimatedKelvin, res.illuminantSpread);
        return res;
    }

    // A skin close-up beside enough wall is still a skin close-up: no lock when at least half of what the clip shows is skin.
    const auto skinTiles = std::count_if(
        tiles.visible.begin(), tiles.visible.end(), [](const NeutralWbTile& t) { return t.isSkinLike; });
    if (static_cast<size_t>(skinTiles) * 2u >= tiles.visible.size()) {
        res.decision = NeutralWbDecision::PreservedLowNeutralCoverage;
        res.lowCoverageCause = LowCoverageCause::SkinTones;
        return res;
    }

    // Measure chromaticity uniformity across the wall tiles (rejects mixed lighting).
    std::vector<NeutralWbTile> judged;
    const LowCoverageCause wallCause = detail::judgeWallLight(tiles, cfg, judged);
    res.illuminantSpread = detail::chromaticitySpread(judged);
    if (wallCause == LowCoverageCause::MixedLight) {
        res.decision = NeutralWbDecision::PreservedMixedLighting;
        return res;
    }

    if (wallCause == LowCoverageCause::LightOutsideLimits) {
        const NeutralWbTile own = detail::medianTile(judged);
        res.meanNeutralR = own.meanR;
        res.meanNeutralG = own.meanG;
        res.meanNeutralB = own.meanB;
        res.estimatedKelvin = detail::medianLightKelvin(judged);
        res.decision = NeutralWbDecision::PreservedCreativeIlluminant;
        return res;
    }

    // Only qualifying tiles set the gains.
    const NeutralWbTile med = detail::medianTile(qualifying);
    return detail::finalizeFromRgb(
        med.meanR, med.meanG, med.meanB,
        res.coverage, res.illuminantSpread,
        res.qualifyingTiles, totalTiles,
        cfg,
        NeutralWbDecision::AppliedNeutralSurfaceLock);
}

// Convenience wrapper for tightly-packed 8-bit RGB buffers.
inline NeutralWbResult solveNeutralSurfaceWbRgb8(
    const uint8_t* rgb8,
    int width,
    int height,
    const NeutralWbConfig& cfg = NeutralWbConfig())
{
    NeutralWbResult res;
    // The override comes before the float copy: a frame that is not measured needs no buffer.
    if (cfg.manualOverride || !rgb8 || width <= 0 || height <= 0) {
        res.decision = cfg.manualOverride
            ? NeutralWbDecision::PreservedManualOverride
            : NeutralWbDecision::PreservedInvalidInput;
        return res;
    }
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
    std::vector<float> buf(n);
    constexpr float inv255 = 1.0f / 255.0f;
    for (size_t i = 0; i < n; ++i) {
        buf[i] = static_cast<float>(rgb8[i]) * inv255;
    }
    return solveNeutralSurfaceWbFloat(buf.data(), width, height, cfg);
}

// Pools neutral-surface results from adjacent clips in the same session
// (e.g. same RTCI window / lens) to produce one robust median WB anchor.
inline SessionNeutralAnchor solveSessionNeutralAnchor(
    const std::vector<NeutralWbResult>& clipResults,
    const NeutralWbConfig& cfg = NeutralWbConfig())
{
    SessionNeutralAnchor anchor;
    std::vector<float> rs, gs, bs;
    for (const auto& r : clipResults) {
        if (r.applied && r.decision == NeutralWbDecision::AppliedNeutralSurfaceLock) {
            rs.push_back(r.meanNeutralR);
            gs.push_back(r.meanNeutralG);
            bs.push_back(r.meanNeutralB);
        }
    }
    if (rs.empty()) {
        return anchor;
    }
    const float mr = detail::medianOf(rs);
    const float mg = detail::medianOf(gs);
    const float mb = detail::medianOf(bs);
    const NeutralWbResult solved = detail::finalizeFromRgb(
        mr, mg, mb, 1.0f, 0.0f, static_cast<int64_t>(rs.size()), static_cast<int64_t>(clipResults.size()),
        cfg, NeutralWbDecision::AppliedSessionAnchor);
    if (!solved.applied) {
        return anchor;
    }
    anchor.valid = true;
    anchor.meanR = mr;
    anchor.meanG = mg;
    anchor.meanB = mb;
    anchor.gainR = solved.gainR;
    anchor.gainG = solved.gainG;
    anchor.gainB = solved.gainB;
    anchor.estimatedKelvin = solved.estimatedKelvin;
    anchor.contributingClips = static_cast<int>(rs.size());
    return anchor;
}

// Applies a valid session anchor to a clip whose own frame merely showed too little
// neutral wall (e.g. orange court filling 75% of the frame). A clip that was refused for
// its skin tones, for its own creative light, or because it has no usable light estimate
// keeps its own result: the solver decided that from the clip alone, never from the anchor.
inline NeutralWbResult applySessionAnchorFallback(
    const NeutralWbResult& clipResult,
    const SessionNeutralAnchor& anchor,
    bool manualOverride = false)
{
    if (manualOverride || clipResult.decision == NeutralWbDecision::PreservedManualOverride) {
        return clipResult;
    }
    if (!clipResult.applied
        && clipResult.decision == NeutralWbDecision::PreservedLowNeutralCoverage
        && clipResult.lowCoverageCause == LowCoverageCause::LittleNeutralSurface
        && anchor.valid)
    {
        NeutralWbResult out = clipResult;
        out.applied = true;
        out.decision = NeutralWbDecision::AppliedSessionAnchor;
        out.gainR = anchor.gainR;
        out.gainG = anchor.gainG;
        out.gainB = anchor.gainB;
        out.estimatedKelvin = anchor.estimatedKelvin;
        return out;
    }
    return clipResult;
}

} // namespace lookassist
} // namespace mlvapp
