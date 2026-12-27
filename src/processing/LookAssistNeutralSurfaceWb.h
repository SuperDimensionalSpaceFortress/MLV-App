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
enum class LowCoverageCause {
    NotLowCoverage,         // the decision is another one
    LittleNeutralSurface,   // ordinary light or painted surfaces (an orange court), just too little wall
    SkinTones,              // skin fills a large enough part of what the clip shows
    LightOutsideLimits,     // the clip's own light is outside minEstimatedKelvin..maxEstimatedKelvin
    NoUsableEstimate        // too dark or too bright to measure any light
};

inline const char* lowCoverageReason(LowCoverageCause c) {
    switch (c) {
        case LowCoverageCause::SkinTones:            return "low-neutral-coverage-skin";
        case LowCoverageCause::LightOutsideLimits:   return "low-neutral-coverage-creative-light";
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
    float maxSpread = 0.055f;       // tile-to-tile r/g + b/g spread (rejects mixed light)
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
    int qualifyingTiles = 0;
    int totalTiles = 0;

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

inline NeutralWbResult finalizeFromRgb(
    float nr, float ng, float nb,
    float coverage, float spread,
    int qualTiles, int totalTiles,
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

// Says why a clip has too few neutral tiles. `visible` holds the tiles in the luma range plus every skin-like tile.
// minCoverage is the one share used throughout: of the frame that must be visible, and of the visible part that must be skin.
// ownKelvin is set when the clip shows any light colour.
inline LowCoverageCause explainLowCoverage(
    const std::vector<NeutralWbTile>& visible,
    int totalTiles,
    const NeutralWbConfig& cfg,
    float& ownKelvin)
{
    if (visible.empty()
        || static_cast<float>(visible.size()) / static_cast<float>(totalTiles) < cfg.minCoverage) {
        return LowCoverageCause::NoUsableEstimate;
    }

    std::vector<float> rs, gs, bs;
    size_t skinTiles = 0;
    for (const auto& t : visible) {
        if (t.isSkinLike) ++skinTiles;
        if (isPaintNotLight(t)) continue;
        rs.push_back(t.meanR);
        gs.push_back(t.meanG);
        bs.push_back(t.meanB);
    }
    if (!rs.empty()) {
        ownKelvin = estimateOwnLightKelvin(medianOf(rs), medianOf(gs), medianOf(bs));
        if (ownKelvin < cfg.minEstimatedKelvin || ownKelvin > cfg.maxEstimatedKelvin) {
            return LowCoverageCause::LightOutsideLimits;
        }
    }
    if (skinTiles > 0
        && static_cast<float>(skinTiles) / static_cast<float>(visible.size()) >= cfg.minCoverage) {
        return LowCoverageCause::SkinTones;
    }
    return LowCoverageCause::LittleNeutralSurface;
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

    const int totalTiles = cfg.gridCols * cfg.gridRows;
    res.totalTiles = totalTiles;

    std::vector<NeutralWbTile> qualifying;
    qualifying.reserve(totalTiles);
    std::vector<NeutralWbTile> visible;
    visible.reserve(totalTiles);

    for (int ty = 0; ty < cfg.gridRows; ++ty) {
        const int y0 = (ty * height) / cfg.gridRows;
        const int y1 = ((ty + 1) * height) / cfg.gridRows;
        for (int tx = 0; tx < cfg.gridCols; ++tx) {
            const int x0 = (tx * width) / cfg.gridCols;
            const int x1 = ((tx + 1) * width) / cfg.gridCols;

            double sumR = 0.0, sumG = 0.0, sumB = 0.0;
            double sumY = 0.0, sumY2 = 0.0;
            int count = 0;
            int skinCount = 0;

            for (int y = y0; y < y1; ++y) {
                const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(width) * 3u;
                for (int x = x0; x < x1; ++x) {
                    const size_t idx = rowBase + static_cast<size_t>(x) * 3u;
                    const float r = detail::clampf(rgb[idx + 0], 0.0f, 1.0f);
                    const float g = detail::clampf(rgb[idx + 1], 0.0f, 1.0f);
                    const float b = detail::clampf(rgb[idx + 2], 0.0f, 1.0f);
                    const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;

                    sumR += r;
                    sumG += g;
                    sumB += b;
                    sumY += luma;
                    sumY2 += static_cast<double>(luma) * static_cast<double>(luma);
                    if (cfg.excludeSkinTones && detail::isLikelySkinYCbCr(r, g, b)) {
                        ++skinCount;
                    }
                    ++count;
                }
            }
            if (count <= 0) continue;

            NeutralWbTile tile;
            tile.meanR = static_cast<float>(sumR / count);
            tile.meanG = static_cast<float>(sumG / count);
            tile.meanB = static_cast<float>(sumB / count);
            tile.meanLuma = static_cast<float>(sumY / count);
            const float var = std::max(0.0f, static_cast<float>(sumY2 / count) - tile.meanLuma * tile.meanLuma);
            tile.lumaStd = std::sqrt(var);
            const float mx = std::max({tile.meanR, tile.meanG, tile.meanB});
            const float mn = std::min({tile.meanR, tile.meanG, tile.meanB});
            tile.saturation = (mx > 1e-5f) ? ((mx - mn) / mx) : 0.0f;
            tile.isSkinLike = (skinCount > count / 2);

            const bool okLuma = (tile.meanLuma >= cfg.minLuma && tile.meanLuma <= cfg.maxLuma);
            const bool okSat = (tile.saturation <= cfg.maxSaturation);
            const bool okFlat = (tile.lumaStd <= cfg.maxTextureStd);
            const bool okSkin = (!cfg.excludeSkinTones || !tile.isSkinLike);

            if (okLuma || tile.isSkinLike) {
                visible.push_back(tile);
            }
            if (okLuma && okSat && okFlat && okSkin) {
                tile.valid = true;
                qualifying.push_back(tile);
            }
        }
    }

    res.qualifyingTiles = static_cast<int>(qualifying.size());
    res.coverage = static_cast<float>(qualifying.size()) / static_cast<float>(totalTiles);
    if (qualifying.empty() || res.coverage < cfg.minCoverage) {
        res.decision = NeutralWbDecision::PreservedLowNeutralCoverage;
        res.lowCoverageCause = detail::explainLowCoverage(visible, totalTiles, cfg, res.estimatedKelvin);
        return res;
    }

    // Measure chromaticity uniformity across qualifying tiles (rejects mixed lighting).
    std::vector<float> chromR, chromB, rs, gs, bs;
    chromR.reserve(qualifying.size());
    chromB.reserve(qualifying.size());
    rs.reserve(qualifying.size());
    gs.reserve(qualifying.size());
    bs.reserve(qualifying.size());

    double sumCr = 0.0, sumCb = 0.0;
    for (const auto& t : qualifying) {
        const float s = std::max(t.meanR + t.meanG + t.meanB, 1e-5f);
        const float cr = t.meanR / s;
        const float cb = t.meanB / s;
        chromR.push_back(cr);
        chromB.push_back(cb);
        sumCr += cr;
        sumCb += cb;
        rs.push_back(t.meanR);
        gs.push_back(t.meanG);
        bs.push_back(t.meanB);
    }

    const float meanCr = static_cast<float>(sumCr / qualifying.size());
    const float meanCb = static_cast<float>(sumCb / qualifying.size());
    double varCr = 0.0, varCb = 0.0;
    for (size_t i = 0; i < qualifying.size(); ++i) {
        const double dr = chromR[i] - meanCr;
        const double db = chromB[i] - meanCb;
        varCr += dr * dr;
        varCb += db * db;
    }
    const float spread = std::sqrt(static_cast<float>((varCr + varCb) / qualifying.size()));
    res.illuminantSpread = spread;

    if (spread > cfg.maxSpread) {
        res.decision = NeutralWbDecision::PreservedMixedLighting;
        return res;
    }

    // Robust median prevents a stray slightly-tinted tile from biasing the wall lock.
    const float medR = detail::medianOf(rs);
    const float medG = detail::medianOf(gs);
    const float medB = detail::medianOf(bs);

    return detail::finalizeFromRgb(
        medR, medG, medB,
        res.coverage, spread,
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
    if (!rgb8 || width <= 0 || height <= 0) {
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
        mr, mg, mb, 1.0f, 0.0f, static_cast<int>(rs.size()), static_cast<int>(clipResults.size()),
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
