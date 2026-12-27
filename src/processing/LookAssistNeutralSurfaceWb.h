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

    const char* reason() const { return neutralWbDecisionReason(decision); }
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

// Fast monotonic R/B ratio -> approximate correlated color temperature (Kelvin).
// Calibrated for neutral indoor/daylight drift gating (not a spectral colorimeter).
inline float estimateKelvinFromRgb(float r, float g, float b) {
    (void)g;
    if (r <= 1e-5f || b <= 1e-5f) return 5500.0f;
    const float ratio = r / b;
    // ratio ~ 2.2 -> ~2300K, ratio ~ 1.5 -> ~3400K, ratio ~ 1.0 -> ~5500K, ratio ~ 0.7 -> ~8500K
    const float logRatio = std::log(ratio);
    const float invT = (1.0f / 5500.0f) + logRatio * (1.0f / 3200.0f);
    if (invT <= 1e-6f) return 12000.0f;
    return clampf(1.0f / invT, 1500.0f, 15000.0f);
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
                const int rowBase = y * width * 3;
                for (int x = x0; x < x1; ++x) {
                    const int idx = rowBase + x * 3;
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

// Applies a valid session anchor to a clip whose own frame lacked sufficient
// neutral wall coverage (e.g. orange court filling 75% of the frame).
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
