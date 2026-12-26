#include "PlaybackPrepCpuRoute.h"

#include "../../src/processing/raw_processing.h"

#include <QElapsedTimer>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <omp.h>

namespace
{
double spanMs(const QElapsedTimer & clock, qint64 startNs)
{
    return static_cast<double>(clock.nsecsElapsed() - startNs) / 1000000.0;
}
}

const char * playbackPrepReducedRefusalName(PlaybackPrepReducedRefusal refusal)
{
    switch ( refusal )
    {
    case PlaybackPrepReducedRefusal::None:                      return "none";
    case PlaybackPrepReducedRefusal::KillSwitch:                return "kill_switch";
    case PlaybackPrepReducedRefusal::NotPlayback:               return "not_playback";
    case PlaybackPrepReducedRefusal::ScaleOne:                  return "scale_1";
    case PlaybackPrepReducedRefusal::SourceAlreadyReduced:      return "source_already_reduced";
    case PlaybackPrepReducedRefusal::ResidualUnsupported:       return "residual_unsupported";
    case PlaybackPrepReducedRefusal::ScopesVisible:             return "scopes_visible";
    case PlaybackPrepReducedRefusal::Zebras:                    return "zebras";
    case PlaybackPrepReducedRefusal::PipelineCapture:           return "pipeline_capture";
    case PlaybackPrepReducedRefusal::GpuImagePresentation:      return "gpu_image_presentation";
    case PlaybackPrepReducedRefusal::NotZoomFit:                return "not_zoom_fit";
    case PlaybackPrepReducedRefusal::SpatialPostPass:           return "spatial_post_pass";
    case PlaybackPrepReducedRefusal::HighlightReconExact:       return "highlight_recon_exact";
    case PlaybackPrepReducedRefusal::DimsNotDivisible:          return "dims_not_divisible";
    case PlaybackPrepReducedRefusal::ShQuarterDimsNotDivisible: return "sh_quarter_dims_not_divisible";
    case PlaybackPrepReducedRefusal::Count:                     break;
    }
    return "unknown";
}

const char * playbackPrepReducedKillSwitchName(void)
{
    return "MLVAPP_DISABLE_PLAYBACK_PREP_REDUCED";
}

namespace {
/* CPU-AUTO-RESOLUTION-CADENCE-1 r2 (r1c A4): the geometry playbackPrepBuildReducedConfig accepts for an output at
 * outputScale of an mlvWidth x mlvHeight frame whose source is sourceWidth x sourceHeight at achievedScale
 * (playbackPrepReducedSourceConfig's exactness check for a reduced source, the builder's validDims for the output). */
bool playbackPrepReducedConfigGeometryOk(int sourceWidth, int sourceHeight, int mlvWidth, int mlvHeight,
                                         int achievedScale, int outputScale)
{
    if ( achievedScale > 1
      && ( sourceWidth * achievedScale != mlvWidth || sourceHeight * achievedScale != mlvHeight ) )
        return false;   /* a padded or cropped reduced source has no exact config geometry */
    if ( outputScale == 8 )
        return mlvWidth >= 8 && mlvHeight >= 8 && mlvWidth % 4 == 0 && mlvHeight % 4 == 0;
    return ( outputScale == 2 || outputScale == 4 )
        && mlvWidth > 0 && mlvHeight > 0 && mlvWidth % outputScale == 0 && mlvHeight % outputScale == 0;
}
} // namespace

PlaybackPrepReducedDecision playbackPrepDecideReduced(const PlaybackPrepReducedInputs & in)
{
    PlaybackPrepReducedDecision d;
    auto refuse = [&d](PlaybackPrepReducedRefusal why) -> PlaybackPrepReducedDecision
    {
        d.factor = 1;
        d.refusal = why;
        return d;
    };
    const int mlvWidth = in.mlvWidth > 0 ? in.mlvWidth : in.sourceWidth;
    d.achievedScale = (in.sourceWidth > 0 && mlvWidth > in.sourceWidth)
        ? std::max(1, mlvWidth / in.sourceWidth)
        : 1;
    const int requested = std::max(1, in.requestedScale);
    d.residual = (requested % d.achievedScale == 0) ? requested / d.achievedScale : 0;

    if ( in.killSwitch ) return refuse(PlaybackPrepReducedRefusal::KillSwitch);
    if ( !in.playbackActive ) return refuse(PlaybackPrepReducedRefusal::NotPlayback);
    if ( requested <= 1 ) return refuse(PlaybackPrepReducedRefusal::ScaleOne);
    if ( d.achievedScale > 1 && d.residual <= 1 )
        return refuse(PlaybackPrepReducedRefusal::SourceAlreadyReduced);
    if ( d.residual != 2 && d.residual != 4 )
        return refuse(PlaybackPrepReducedRefusal::ResidualUnsupported);
    if ( in.scopesVisible ) return refuse(PlaybackPrepReducedRefusal::ScopesVisible);
    if ( in.zebrasEnabled ) return refuse(PlaybackPrepReducedRefusal::Zebras);
    if ( in.pipelineCaptureActive ) return refuse(PlaybackPrepReducedRefusal::PipelineCapture);
    if ( in.gpuImagePresentation ) return refuse(PlaybackPrepReducedRefusal::GpuImagePresentation);
    if ( !in.zoomFit ) return refuse(PlaybackPrepReducedRefusal::NotZoomFit);
    if ( in.spatialPostPass ) return refuse(PlaybackPrepReducedRefusal::SpatialPostPass);
    if ( in.highlightReconExact ) return refuse(PlaybackPrepReducedRefusal::HighlightReconExact);
    if ( in.sourceWidth <= 0 || in.sourceHeight <= 0
      || ( d.residual == 2 ? ( in.sourceWidth < 2 || in.sourceHeight < 2 )
                           : ( in.sourceWidth % d.residual != 0 || in.sourceHeight % d.residual != 0 ) ) )
        return refuse(PlaybackPrepReducedRefusal::DimsNotDivisible);
    /* CPU-AUTO-RESOLUTION-CADENCE-1 r2 (r1c A4): the residual-2 loosening (#1077) is only for an x8 frame from an
     * exact x4 source; every admitted factor must have a config at its output geometry, or the full-size masks
     * (gradient, vignette, Shadows/Highlights) are read with the reduced frame's stride. An odd-height x2 (full
     * source 1808x2269, or its padded 904x1134 reduced recon) is refused here. */
    {
        const int mlvHeight = in.mlvHeight > 0 ? in.mlvHeight : in.sourceHeight * d.achievedScale;
        if ( !playbackPrepReducedConfigGeometryOk(in.sourceWidth, in.sourceHeight, mlvWidth, mlvHeight,
                                                  d.achievedScale, d.achievedScale * d.residual) )
            return refuse(PlaybackPrepReducedRefusal::DimsNotDivisible);
    }
    if ( in.shQuarterBlur && ( in.sourceWidth % 4 != 0 || in.sourceHeight % 4 != 0 ) )
        return refuse(PlaybackPrepReducedRefusal::ShQuarterDimsNotDivisible);
    d.factor = d.residual;
    d.refusal = PlaybackPrepReducedRefusal::None;
    return d;
}

int playbackPrepHonourScaleOverallFactor(const PlaybackPrepReducedInputs & fullFrame, int reconScale)
{
    const int requested = fullFrame.requestedScale;
    const int mlvWidth = fullFrame.mlvWidth > 0 ? fullFrame.mlvWidth : fullFrame.sourceWidth;
    const int mlvHeight = fullFrame.mlvHeight > 0 ? fullFrame.mlvHeight : fullFrame.sourceHeight;
    if ( reconScale <= 1 || requested <= 1 || mlvWidth <= 0 || mlvHeight <= 0 ) return 1;
    PlaybackPrepReducedInputs in = fullFrame;
    in.mlvWidth = mlvWidth;
    in.mlvHeight = mlvHeight;
    if ( reconScale == requested )
    {
        in.sourceWidth = mlvWidth;
        in.sourceHeight = mlvHeight;
        return playbackPrepDecideReduced(in).factor;
    }
    const bool x8FromQuarterRecon = ( reconScale == 4 && requested == 8 );
    if ( reconScale > requested || requested % reconScale != 0
      || ( x8FromQuarterRecon ? ( mlvWidth % reconScale != 0 || mlvHeight % reconScale != 0 )
                              : ( mlvWidth % requested != 0 || mlvHeight % requested != 0 ) ) )
    {
        return 1;
    }
    in.sourceWidth = mlvWidth / reconScale;
    in.sourceHeight = mlvHeight / reconScale;
    const PlaybackPrepReducedDecision d = playbackPrepDecideReduced(in);
    return d.factor > 1 ? reconScale * d.factor : 1;
}

void PlaybackPrepCpuWorkspace::touch()
{
    const std::thread::id self = std::this_thread::get_id();
    if ( !m_ownerSet )
    {
        m_owner = self;
        m_ownerSet = true;
    }
    else if ( m_owner != self )
    {
        ++m_foreignThreadTouches;
    }
}

uint16_t * PlaybackPrepCpuWorkspace::scratch16(int width, int height)
{
    touch();
    if ( width <= 0 || height <= 0 ) return nullptr;
    if ( !m_scratch16 || width != m_scratch16Width || height != m_scratch16Height )
    {
        const size_t words = static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
        m_scratch16.reset(new uint16_t[words]);
        m_scratch16Words = words;
        m_scratch16Width = width;
        m_scratch16Height = height;
        ++m_scratch16Allocations;
    }
    return m_scratch16.get();
}

uint16_t * PlaybackPrepCpuWorkspace::reducedInput(size_t words)
{
    touch();
    if ( words == 0 ) return nullptr;
    if ( !m_reducedInput || words != m_reducedInputWords )
    {
        m_reducedInput.reset(new uint16_t[words]);
        m_reducedInputWords = words;
    }
    return m_reducedInput.get();
}

std::vector<uint8_t> PlaybackPrepRgb8Pool::take()
{
    std::lock_guard<std::mutex> lk(m_mutex);
    if ( m_held.empty() )
    {
        ++m_takeMisses;
        return std::vector<uint8_t>();
    }
    size_t best = 0;
    for ( size_t i = 1; i < m_held.size(); ++i )
        if ( m_held[i].capacity() > m_held[best].capacity() ) best = i;
    std::vector<uint8_t> buf = std::move(m_held[best]);
    m_held.erase(m_held.begin() + static_cast<std::ptrdiff_t>(best));
    ++m_takeHits;
    return buf;
}

void PlaybackPrepRgb8Pool::give(std::vector<uint8_t> && buf, uint64_t generation)
{
    std::vector<uint8_t> dropped(std::move(buf));
    if ( dropped.capacity() == 0 ) return;
    std::lock_guard<std::mutex> lk(m_mutex);
    /* r4: outside a playing span, or from a task admitted before the play-start, freed. */
    if ( !m_open || generation < m_minGeneration || m_held.size() >= kMaxHeld ) return;   /* freed by `dropped` after the unlock */
    m_held.push_back(std::move(dropped));
}

void PlaybackPrepRgb8Pool::open(uint64_t playGeneration)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    if ( playGeneration > m_minGeneration ) m_minGeneration = playGeneration;
    m_open = true;
}

void PlaybackPrepRgb8Pool::clear(uint64_t currentGeneration)
{
    std::vector<std::vector<uint8_t>> dropped;
    std::lock_guard<std::mutex> lk(m_mutex);
    dropped.swap(m_held);
    m_open = false;
    const uint64_t floor = currentGeneration == UINT64_MAX ? UINT64_MAX : currentGeneration + 1;
    if ( floor > m_minGeneration ) m_minGeneration = floor;
}

size_t PlaybackPrepRgb8Pool::held() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_held.size();
}

uint64_t PlaybackPrepRgb8Pool::takeHits() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_takeHits;
}

uint64_t PlaybackPrepRgb8Pool::takeMisses() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_takeMisses;
}

uint64_t PlaybackPrepCpuWorkspace::refusalCount(PlaybackPrepReducedRefusal refusal) const
{
    const size_t index = static_cast<size_t>(refusal);
    return index < m_refusals.size() ? m_refusals[index] : 0;
}

void PlaybackPrepCpuWorkspace::noteDecision(const PlaybackPrepReducedDecision & decision)
{
    touch();
    if ( decision.factor > 1 )
    {
        ++m_reducedFrames;
        return;
    }
    ++m_fullFrames;
    const size_t index = static_cast<size_t>(decision.refusal);
    if ( index < m_refusals.size() ) ++m_refusals[index];
}

bool PlaybackPrepCpuWorkspace::maskCacheMatches(uint64_t generation, int width, int height, int factor) const
{
    return m_maskValid
        && m_maskGeneration == generation
        && m_maskWidth == width
        && m_maskHeight == height
        && m_maskFactor == factor;
}

void PlaybackPrepCpuWorkspace::maskCacheStore(uint64_t generation, int width, int height, int factor)
{
    touch();
    m_maskValid = true;
    m_maskGeneration = generation;
    m_maskWidth = width;
    m_maskHeight = height;
    m_maskFactor = factor;
    ++m_maskCacheBuilds;
}

namespace
{
/* Pixel i of the full frame reads mask[i + 1] (the engine's vmpix pre-increment).
 * Reduced pixel r covers the block of full pixels j; it reads reduced[r + 1] =
 * the mean of the mask values those pixels read (the final pixel's vignette_end
 * skip is not reproduced: one pixel of a smooth mask). */
void reduceVignetteMask(const QByteArray & full, int width, int height, int factor, QByteArray * reduced)
{
    const int rw = width / factor;
    const int rh = height / factor;
    const int count = static_cast<int>(full.size() / static_cast<int>(sizeof(float)));
    const float * src = reinterpret_cast<const float *>(full.constData());
    *reduced = QByteArray(static_cast<int>((static_cast<size_t>(rw) * rh + 1u) * sizeof(float)),
                          Qt::Uninitialized);
    float * dst = reinterpret_cast<float *>(reduced->data());
    dst[0] = count > 0 ? src[0] : 0.0f;
    const float inv = 1.0f / static_cast<float>(factor * factor);
    #pragma omp parallel for schedule(static)
    for (int ry = 0; ry < rh; ++ry)
    {
        for (int rx = 0; rx < rw; ++rx)
        {
            float sum = 0.0f;
            for (int dy = 0; dy < factor; ++dy)
            {
                const int y = ry * factor + dy;
                for (int dx = 0; dx < factor; ++dx)
                {
                    const int x = rx * factor + dx;
                    int k = y * width + x + 1;
                    if ( k >= count ) k = count - 1;
                    sum += (k >= 0) ? src[k] : 0.0f;
                }
            }
            dst[static_cast<size_t>(ry) * rw + rx + 1] = sum * inv;
        }
    }
}

void reduceGradientMask(const uint16_t * full, int width, int height, int factor, std::vector<uint16_t> * reduced)
{
    const int rw = width / factor;
    const int rh = height / factor;
    reduced->resize(static_cast<size_t>(rw) * rh);
    uint16_t * dst = reduced->data();
    const uint32_t area = static_cast<uint32_t>(factor * factor);
    #pragma omp parallel for schedule(static)
    for (int ry = 0; ry < rh; ++ry)
    {
        for (int rx = 0; rx < rw; ++rx)
        {
            uint32_t sum = 0;
            for (int dy = 0; dy < factor; ++dy)
            {
                const uint16_t * row = full + static_cast<size_t>(ry * factor + dy) * width + rx * factor;
                for (int dx = 0; dx < factor; ++dx) sum += row[dx];
            }
            dst[static_cast<size_t>(ry) * rw + rx] = static_cast<uint16_t>(sum / area);
        }
    }
}
}

bool playbackPrepBuildReducedConfig(PlaybackPrepCpuWorkspace & workspace,
                                    const GpuPreviewProcessingConfig & config,
                                    uint64_t configGeneration,
                                    int width,
                                    int height,
                                    int factor,
                                    GpuPreviewProcessingConfig * reduced)
{
    /* Factor 8 (CPU-SCALE8-CONSUMER-SCOPE-1 adversary A2): the output geometry of an x8
     * frame the prep develops from an x4 source. Allow non-8-divisible heights (e.g. 1808x2268
     * -> 452x567 -> 226x283) as long as the x4 source dimensions are exact. */
    const bool validDims = factor == 8
        ? ( width >= 8 && height >= 8 && (width % 4) == 0 && (height % 4) == 0 )
        : ( width > 0 && height > 0 && (width % factor) == 0 && (height % factor) == 0 );
    if ( !reduced || (factor != 2 && factor != 4 && factor != 8) || !validDims )
    {
        return false;
    }
    const int rw = width / factor;
    const int rh = height / factor;
    *reduced = config;

    const bool vignette = config.applyVignette && !config.vignetteMask.isEmpty();
    const bool gradient = config.applyGradient && config.gradientMaskData != nullptr;
    if ( (vignette || gradient)
      && !workspace.maskCacheMatches(configGeneration, width, height, factor) )
    {
        if ( vignette )
            reduceVignetteMask(config.vignetteMask, width, height, factor, &workspace.maskCacheVignette());
        else
            workspace.maskCacheVignette().clear();
        if ( gradient )
            reduceGradientMask(config.gradientMaskData, width, height, factor, &workspace.maskCacheGradient());
        else
            workspace.maskCacheGradient().clear();
        workspace.maskCacheStore(configGeneration, width, height, factor);
    }
    if ( vignette ) reduced->vignetteMask = workspace.maskCacheVignette();
    if ( gradient )
    {
        reduced->gradientMaskData = workspace.maskCacheGradient().empty()
            ? nullptr : workspace.maskCacheGradient().data();
    }

    if ( gpuPreviewProcessingNeedsShadowsHighlightsFrameState(config) )
    {
        const int threads = omp_get_max_threads();
        reduced->shadowsHighlightsBlurQuarter = false;
        reduced->shadowsHighlightsFrameWidth = rw;
        reduced->shadowsHighlightsFrameHeight = rh;
        bool ok = gpuPreviewProcessingHasShadowsHighlightsFrameState(config, width, height);
        if ( ok && config.shadowsHighlightsBlurQuarter )
        {
            if ( factor == 4 )
            {
                /* The quarter blur IS the blur at the x4 dims: no expansion. */
                reduced->shadowsHighlightsBlur = config.shadowsHighlightsBlur;
            }
            else if ( factor == 8 )
            {
                /* x8: the quarter blur box-reduced by 2. */
                QByteArray eighth(static_cast<int>(static_cast<size_t>(rw) * rh * 3u * sizeof(uint16_t)),
                                  Qt::Uninitialized);
                ok = processingRgbU16BoxDownsample(
                         reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
                         reinterpret_cast<uint16_t *>(eighth.data()), width / 4, height / 4, 2, threads) != 0;
                reduced->shadowsHighlightsBlur = eighth;
            }
            else
            {
                QByteArray half(static_cast<int>(static_cast<size_t>(rw) * rh * 3u * sizeof(uint16_t)),
                                Qt::Uninitialized);
                ok = processingRgbU16Upsample2xBilinear(
                         reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
                         width / 4, height / 4,
                         reinterpret_cast<uint16_t *>(half.data()), rw, rh, threads) != 0;
                reduced->shadowsHighlightsBlur = half;
            }
        }
        else if ( ok && factor == 8 )
        {
            /* x8 from the full-size blur: box-reduce by 4, then by 2 (equal blocks, so the
             * same 8x8 box mean up to the intermediate rounding). */
            QByteArray quarter(static_cast<int>(static_cast<size_t>(width / 4) * (height / 4) * 3u * sizeof(uint16_t)),
                               Qt::Uninitialized);
            QByteArray blur(static_cast<int>(static_cast<size_t>(rw) * rh * 3u * sizeof(uint16_t)),
                            Qt::Uninitialized);
            ok = processingRgbU16BoxDownsample(
                     reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
                     reinterpret_cast<uint16_t *>(quarter.data()), width, height, 4, threads) != 0
              && processingRgbU16BoxDownsample(
                     reinterpret_cast<const uint16_t *>(quarter.constData()),
                     reinterpret_cast<uint16_t *>(blur.data()), width / 4, height / 4, 2, threads) != 0;
            reduced->shadowsHighlightsBlur = blur;
        }
        else if ( ok )
        {
            QByteArray blur(static_cast<int>(static_cast<size_t>(rw) * rh * 3u * sizeof(uint16_t)),
                            Qt::Uninitialized);
            ok = processingRgbU16BoxDownsample(
                     reinterpret_cast<const uint16_t *>(config.shadowsHighlightsBlur.constData()),
                     reinterpret_cast<uint16_t *>(blur.data()), width, height, factor, threads) != 0;
            reduced->shadowsHighlightsBlur = blur;
        }
        if ( !ok )
        {
            reduced->shadowsHighlightsFrameStateReady = false;
            reduced->shadowsHighlightsBlur.clear();
        }
    }
    return true;
}

bool playbackPrepReducedSourceConfig(PlaybackPrepCpuWorkspace & workspace,
                                     const GpuPreviewProcessingConfig & config,
                                     uint64_t configGeneration,
                                     const PlaybackPrepReducedDecision & decision,
                                     int sourceWidth,
                                     int sourceHeight,
                                     int mlvWidth,
                                     int mlvHeight,
                                     GpuPreviewProcessingConfig * reduced)
{
    const int scale = decision.achievedScale;
    if ( !reduced
      || (scale != 2 && scale != 4)
      || sourceWidth <= 0 || sourceHeight <= 0
      || sourceWidth * scale != mlvWidth || sourceHeight * scale != mlvHeight )
    {
        return false;
    }
    if ( decision.factor <= 1 )
    {
        /* The prep develops the reduced source as it is (SourceAlreadyReduced, or any
         * refusal: CPU-SCALE8-CONSUMER-SCOPE-1 adversary A2). */
        return playbackPrepBuildReducedConfig(workspace, config, configGeneration,
                                              mlvWidth, mlvHeight, scale, reduced);
    }
    /* A2: the prep reduces the reduced source by decision.factor more; the config
     * describes that output (the route takes it as it is). */
    const int outputScale = scale * decision.factor;
    if ( decision.refusal != PlaybackPrepReducedRefusal::None || (outputScale != 4 && outputScale != 8) )
    {
        return false;
    }
    return playbackPrepBuildReducedConfig(workspace, config, configGeneration,
                                          mlvWidth, mlvHeight, outputScale, reduced);
}

PlaybackPrepCpuRouteResult playbackPrepCpuRouteRun(PlaybackPrepCpuWorkspace & workspace,
                                                   const GpuPreviewProcessingConfig & config,
                                                   uint64_t configGeneration,
                                                   const uint16_t * input16,
                                                   int width,
                                                   int height,
                                                   const PlaybackPrepReducedDecision & decision,
                                                   std::vector<uint8_t> * out8,
                                                   bool configAtOutputGeometry)
{
    PlaybackPrepCpuRouteResult result;
    QElapsedTimer clock;
    clock.start();
    workspace.noteDecision(decision);
    result.refusal = decision.refusal;
    result.processedWidth = width;
    result.processedHeight = height;
    if ( !out8 || width <= 0 || height <= 0 ) return result;

    /* Tier 1 off (the default): the unfused 16-bit pass; tier 1 on: only when a
     * post-pass needs the 16-bit result. Either way the 16-bit buffer is the
     * workspace's persistent scratch (reallocated only when the dims change, never
     * zero-filled). CPU-S1-PACE-NEXT-LEVER-1 (Part B): tier 1 off used to zero a new
     * width*height*3 buffer every frame (avg_playback_prep_alloc_ms ~9-10 ms at
     * 1808x2268); the 16-bit pass writes every word before the conversion reads it
     * (PrepPointwiseFast.Tier1OffWorkspaceScratchIsByteIdenticalWhenPoisoned). */
    const bool tier1 = gpuPreviewProcessingTier1Enabled();
    const bool scratchNeeded =
        !tier1 || !config.enabled || gpuPreviewProcessingCpuHasSpatialPostPass(config);
    auto scratchFor = [&](int w, int h) -> uint16_t *
    {
        if ( !scratchNeeded ) return nullptr;
        return workspace.scratch16(w, h);
    };
    const int factor = decision.factor;
    /* r2 (r1c A4 sibling): the odd-dims x2 reduction is only for a config already at the output geometry (an x8
     * frame from an x4 source); a full-geometry config builds only for exact multiples, so an odd frame never
     * pays for a box reduction the config builder then refuses. */
    if ( factor > 1 && input16
      && ( ( factor == 2 && configAtOutputGeometry ) ? ( width >= 2 && height >= 2 )
                                                     : ( width % factor == 0 && height % factor == 0 ) ) )
    {
        const int rw = width / factor;
        const int rh = height / factor;
        qint64 startNs = clock.nsecsElapsed();
        result.out8Allocated = out8->capacity() < static_cast<size_t>(rw) * rh * 3u;
        out8->resize(static_cast<size_t>(rw) * rh * 3u);
        uint16_t * reducedInput = workspace.reducedInput(static_cast<size_t>(rw) * rh * 3u);
        uint16_t * scratch = scratchFor(rw, rh);
        result.allocMs = spanMs(clock, startNs);

        startNs = clock.nsecsElapsed();
        GpuPreviewProcessingConfig reducedConfig;
        const bool built =
            processingRgbU16BoxDownsample(input16, reducedInput, width, height, factor,
                                          omp_get_max_threads()) != 0
            && ( configAtOutputGeometry
                 || playbackPrepBuildReducedConfig(workspace, config, configGeneration,
                                                   width, height, factor, &reducedConfig) );
        result.reduceMs = spanMs(clock, startNs);
        if ( built )
        {
            gpuPreviewProcessingApplyCpuReferenceTo8(configAtOutputGeometry ? config : reducedConfig,
                                                     reducedInput, scratch,
                                                     out8->data(), rw, rh, &result.spans);
            result.processedWidth = rw;
            result.processedHeight = rh;
            result.reducedFactor = factor;
            return result;
        }
    }

    qint64 startNs = clock.nsecsElapsed();
    /* CPU-S1-PACE-NEXT-LEVER-1 r3: out8 is a PlaybackPrepRgb8Pool buffer on the
     * playing route, so this resize reuses its capacity (r2: 3.6 ms per frame of
     * alloc + zero-fill at 1808x2268 with a fresh vector). */
    result.out8Allocated = out8->capacity() < static_cast<size_t>(width) * height * 3u;
    out8->resize(static_cast<size_t>(width) * height * 3u);
    uint16_t * scratch = scratchFor(width, height);
    result.allocMs = spanMs(clock, startNs);
    if ( input16 )
    {
        gpuPreviewProcessingApplyCpuReferenceTo8(config, input16, scratch,
                                                 out8->data(), width, height, &result.spans);
    }
    else
    {
        /* r3 (adversary A3 on e7e5271e): no input develops nothing; a recycled out8
         * must read as the zeroed buffer a fresh one was, never as a stale frame. */
        std::fill(out8->begin(), out8->end(), static_cast<uint8_t>(0));
    }
    return result;
}
