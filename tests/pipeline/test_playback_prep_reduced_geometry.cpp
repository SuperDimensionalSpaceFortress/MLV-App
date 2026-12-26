/* CPU-AUTO-RESOLUTION-CADENCE-1 r2 (adversary r1c A4 on 23409b9c): every factor the CPU prep admits -- and every
 * reduced recon the GUI thread admits through playbackPrepHonourScaleOverallFactor -- has a config at the output
 * geometry, so the gradient / vignette / Shadows-Highlights masks are never read with a reduced frame's stride.
 *
 * The #1077 loosening (residual 2 admitted for odd dims) is right for an x8 frame from an exact x4 source
 * (1808x2268 -> 452x567 -> 226x283) and wrong for an x2 of an odd-height clip: 1808x2269 at x2 padded its
 * reduced recon to 904x1134, the prep refused the config (1134 * 2 != 2269) and the full-size config graded the
 * reduced frame (reduced pixel (4,600) read full-mask row 300, not rows 1200-1201).
 *
 * The oracle is the config builder itself (playbackPrepBuildReducedConfig / playbackPrepReducedSourceConfig),
 * swept over generated clip geometries: even, odd, not divisible by 4 or 8, and padded / cropped reduced sources. */

#include "../common/minitest.h"
#include "../../platform/qt/Debayered16ReconReusePolicy.h"
#include "../../platform/qt/PlaybackPrepCpuRoute.h"

#include <cstdio>
#include <vector>

namespace {

PlaybackPrepReducedInputs geometryInputs(int scale, int sourceWidth, int sourceHeight, int mlvWidth, int mlvHeight)
{
    PlaybackPrepReducedInputs in;
    in.playbackActive = true;
    in.zoomFit = true;
    in.requestedScale = scale;
    in.sourceWidth = sourceWidth;
    in.sourceHeight = sourceHeight;
    in.mlvWidth = mlvWidth;
    in.mlvHeight = mlvHeight;
    return in;
}

bool configBuildsAt(int width, int height, int factor)
{
    GpuPreviewProcessingConfig config;
    config.enabled = true;
    GpuPreviewProcessingConfig reduced;
    PlaybackPrepCpuWorkspace workspace;
    return playbackPrepBuildReducedConfig(workspace, config, 1, width, height, factor, &reduced);
}

std::vector<int> sweepDims(int lo, int hi)
{
    std::vector<int> dims;
    for (int v = lo; v <= hi; ++v) dims.push_back(v);
    return dims;
}

} // namespace

/* The adversary's own input: an odd-height 1808x2269 clip at x2. Neither the full-source prep nor the reduced
 * recon admission may claim x2, because no config exists at 904x1134.5. */
TEST(PlaybackPrepReducedGeometry, R2A4OddHeightX2IsNotAdmitted)
{
    ASSERT_EQ(1, playbackPrepDecideReduced(geometryInputs(2, 1808, 2269, 1808, 2269)).factor);
    ASSERT_EQ(1, playbackPrepHonourScaleOverallFactor(geometryInputs(2, 1808, 2269, 1808, 2269),
                                                      debayered16HonourScaleReducedReconScale(2)));
    /* The x8 case #1077 admitted stays admitted: 1808x2268 -> x4 452x567 -> x8 226x283. */
    ASSERT_EQ(8, playbackPrepHonourScaleOverallFactor(geometryInputs(8, 1808, 2268, 1808, 2268), 4));
    ASSERT_EQ(2, playbackPrepDecideReduced(geometryInputs(8, 452, 567, 1808, 2268)).factor);
    /* An even x2 clip is unchanged. */
    ASSERT_EQ(2, playbackPrepDecideReduced(geometryInputs(2, 1808, 2268, 1808, 2268)).factor);
    ASSERT_EQ(2, playbackPrepHonourScaleOverallFactor(geometryInputs(2, 1808, 2268, 1808, 2268),
                                                      debayered16HonourScaleReducedReconScale(2)));
}

/* Property sweep (exact oracle = the config builder): for every generated clip geometry and every requested
 * scale, (1) a full-source decision factor > 1 has a config at (w, h, factor); (2) an admitted reduced recon
 * (overall factor == requested on the recon scale) has a reduced-source config for the source the render hands
 * the prep; (3) any reduced source (exact, padded or cropped) the decision reduces further has one too. */
TEST(PlaybackPrepReducedGeometry, R2A4EveryAdmittedFactorHasAConfigAtItsOutputGeometry)
{
    int admittedFull = 0;
    int refusedFull = 0;
    int admittedRecon = 0;
    int checkedReduced = 0;
    std::vector<int> widths = sweepDims(1800, 1817);
    widths.push_back(1920);
    widths.push_back(3840);
    widths.push_back(5760);
    std::vector<int> heights = sweepDims(2260, 2277);
    for (const int h : { 1080, 1081, 1088, 1090, 1134, 1135, 567, 283, 9, 8, 17 }) heights.push_back(h);
    for (const int w : widths)
    {
        for (const int h : heights)
        {
            for (const int scale : { 2, 4, 8 })
            {
                const PlaybackPrepReducedDecision full = playbackPrepDecideReduced(geometryInputs(scale, w, h, w, h));
                if (full.factor > 1)
                {
                    ++admittedFull;
                    ASSERT_TRUE(configBuildsAt(w, h, full.factor));
                }
                else
                {
                    ++refusedFull;
                }
                const int reconScale = debayered16HonourScaleReducedReconScale(scale);
                if (reconScale > 1)
                {
                    const int overall = playbackPrepHonourScaleOverallFactor(geometryInputs(scale, w, h, w, h),
                                                                             reconScale);
                    if (overall == scale)
                    {
                        ++admittedRecon;
                        /* The reduced debayer hands the prep the clip / reconScale. */
                        const int sw = w / reconScale;
                        const int sh = h / reconScale;
                        const PlaybackPrepReducedDecision actual =
                            playbackPrepDecideReduced(geometryInputs(scale, sw, sh, w, h));
                        GpuPreviewProcessingConfig config;
                        config.enabled = true;
                        GpuPreviewProcessingConfig reduced;
                        PlaybackPrepCpuWorkspace workspace;
                        ASSERT_TRUE(playbackPrepReducedSourceConfig(workspace, config, 1, actual, sw, sh, w, h,
                                                                    &reduced));
                    }
                    else
                    {
                        ASSERT_EQ(1, overall);
                    }
                }
                /* Padded (ceil) and cropped (floor) reduced sources at x2 and x4. */
                for (const int s : { 2, 4 })
                {
                    if (scale <= s) continue;
                    for (const int sh : { h / s, (h + s - 1) / s })
                    {
                        const int sw = w / s;
                        const PlaybackPrepReducedDecision d = playbackPrepDecideReduced(geometryInputs(scale, sw, sh, w, h));
                        if (d.factor > 1)
                        {
                            ++checkedReduced;
                            GpuPreviewProcessingConfig config;
                            config.enabled = true;
                            GpuPreviewProcessingConfig reduced;
                            PlaybackPrepCpuWorkspace workspace;
                            ASSERT_TRUE(playbackPrepReducedSourceConfig(workspace, config, 1, d, sw, sh, w, h,
                                                                        &reduced));
                        }
                    }
                }
            }
        }
    }
    std::printf("[prep-reduced-geometry] full admitted=%d refused=%d recon admitted=%d reduced checked=%d\n",
                admittedFull, refusedFull, admittedRecon, checkedReduced);
    ASSERT_TRUE(admittedFull > 0);
    ASSERT_TRUE(refusedFull > 0);
    ASSERT_TRUE(admittedRecon > 0);
    ASSERT_TRUE(checkedReduced > 0);
}

/* Sibling (r1c A4 outcome, last sentence): with a full-geometry config, an odd-height x2 frame is not box-reduced
 * before the config builder refuses it; the route develops it once, at full size, with one scratch allocation. */
TEST(PlaybackPrepReducedGeometry, R2A4OddFullSourceX2RouteDoesNotReduceBeforeTheConfigRefuses)
{
    const int w = 16;
    const int h = 17;
    PlaybackPrepReducedDecision forced;
    forced.factor = 2;
    forced.achievedScale = 1;
    forced.residual = 2;
    forced.refusal = PlaybackPrepReducedRefusal::None;
    GpuPreviewProcessingConfig config;   /* develop disabled: the scratch buffer is always needed */
    std::vector<uint16_t> source(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, 20000u);
    std::vector<uint8_t> out8;
    PlaybackPrepCpuWorkspace workspace;
    const PlaybackPrepCpuRouteResult route =
        playbackPrepCpuRouteRun(workspace, config, 1, source.data(), w, h, forced, &out8);
    ASSERT_EQ(w, route.processedWidth);
    ASSERT_EQ(h, route.processedHeight);
    ASSERT_EQ(static_cast<uint64_t>(1), workspace.scratch16Allocations());
    ASSERT_EQ(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u, workspace.scratch16Words());
}
