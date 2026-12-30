#ifndef BADFRAMEPLAYBACKPOLICY_H
#define BADFRAMEPLAYBACKPOLICY_H

// PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: the GUI side of bad-frame playback, header-only so the console suite tests it
// (tests/console/test_corrupt_frame_resilience.cpp, row R10). The core decides which frames are bad
// (mlvFrameIsKnownBad / mlvResolveDisplayFrame, src/mlv); this header decides what the viewer shows and says about it.
//
// Policy: hold the previous good frame. The requested frame keeps the clock, the slider, audio and telemetry; the
// SOURCE frame (what is decoded and shown) is the core's resolution of it. A leading bad run falls forward to the first
// good frame. With no good frame at all the requested frame is rendered and fails like any other bad frame.

#include <QString>

#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace BadFramePlaybackPolicy
{

// resolvedByCore is mlvResolveDisplayFrame(video, requested): the frame to show, or -1 when every frame is bad.
inline int64_t sourceFrameFor( int64_t requested, int64_t resolvedByCore )
{
    return resolvedByCore >= 0 ? resolvedByCore : requested;
}

inline bool isSubstituted( int64_t requested, int64_t source )
{
    return requested != source;
}

// r1 pass-2 A1 (r2: one copy, run by RenderFrameThread's decode worker and by the pipeline row): decode the source of
// `requested`; when that decode fails (the core has just marked the frame bad) re-resolve and decode the new substitute,
// stepping back through a damaged SPAN until an intact frame decodes. Bounded by maxSteps, and it stops as soon as the
// resolution no longer moves. resolve(requested) is sourceFrameFor(requested, mlvResolveDisplayFrame(...)); decode(f) is
// true when frame f decoded. *sourceOut is the last frame tried; false = nothing decoded (the caller shows no stale data).
// r3: maxSteps has no default; every caller names it through heldFrameStepBound below.
template <typename Resolve, typename Decode>
inline bool acquireHeldFrame( int64_t requested, Resolve resolve, Decode decode, int64_t *sourceOut, int64_t maxSteps )
{
    int64_t source = resolve( requested );
    bool ok = decode( source );
    for( int64_t step = 0; step < maxSteps && !ok; ++step )
    {
        const int64_t substitute = resolve( requested );
        if( substitute == source ) break;
        source = substitute;
        ok = decode( source );
    }
    if( sourceOut ) *sourceOut = source;
    return ok;
}

// r3 (r2b adversary A1): the step bound of acquireHeldFrame and of RenderFrameThread's draw-path bad-frame redraw, for
// a clip of `frames` frames. Both sites take it from here so they cannot drift apart.
// The bound is the frame count, never a fixed number. mlvResolveDisplayFrame depends only on the set of BAD frames, and
// BAD is terminal; a step continues only when the resolution moved, which needs at least one frame newly marked BAD
// since the last resolve. So a clip of N frames never takes more than N steps, and this bound never cuts a real
// damaged span short (r2's fixed 64 stopped a 65-frame span one frame before its intact frame and the slot was zeroed).
inline int64_t heldFrameStepBound( uint64_t frames )
{
    return frames > static_cast<uint64_t>( INT64_MAX ) ? INT64_MAX : static_cast<int64_t>( frames );
}

// r4 (CoS G7): one step of RenderFrameThread::drawFrame's bad-frame redraw. drawFrame rendered `rendered`, the source it
// resolved for the slot's request; when that render found the frame bad, the slot is re-resolved and rendered again.
// A redraw is taken only while *redraws stays under heldFrameStepBound(frames) (the bound acquireHeldFrame takes, so
// the two sites cannot drift apart), the rendered frame is known bad, and the re-resolution moved. True = render
// *substituteOut next; *redraws has been counted. isKnownBad(f) is mlvFrameIsKnownBad; resolve() re-resolves the request.
template <typename IsKnownBad, typename Resolve>
inline bool nextBadFrameRedraw( int64_t *redraws, uint64_t frames, int64_t rendered, IsKnownBad isKnownBad,
                                Resolve resolve, int64_t *substituteOut )
{
    if( !redraws || *redraws >= heldFrameStepBound( frames ) ) return false;
    if( !isKnownBad( rendered ) ) return false;
    const int64_t substitute = resolve();
    if( substitute == rendered ) return false;
    ++*redraws;
    if( substituteOut ) *substituteOut = substitute;
    return true;
}

// PLAYBACK-FRAME-HANDOFF-LAND-1 r30: drawFrame is about to render another source than the one the slot's texture was made from,
// by the decode worker or by an earlier attempt. The window would show that texture instead of the new picture, so the slot
// forgets it, together with what the earlier attempt said about its debayer. The retained device picture and the offload slot
// stay: enqueueSlotRetainedBayerReleaseLocked still has to release them, and without a candidate nothing shows them.
template <typename Slot>
inline void dropTextureOfOtherSource( Slot &slot )
{
    slot.usedGpuBilinearDebayer = false;
    slot.gpuBilinearFallbackReason.clear();
    slot.gpuBilinearRendererDescription.clear();
    slot.usedGpuAmazeDebayer = false;
    slot.gpuAmazeFallbackReason.clear();
    slot.gpuAmazeRendererDescription.clear();
    slot.gpuAmazeTexturePresentCandidate = false;
    slot.gpuAmazeTextureRawFrame.clear();
    slot.gpuAmazeTextureWidth = 0;
    slot.gpuAmazeTextureHeight = 0;
    slot.gpuAmazeTextureBlackLevel = 0;
    slot.gpuAmazeTextureWbMultipliers = {{1.0, 1.0, 1.0}};
    slot.gpuPlaybackReconTexturePresentCandidate = false;
    slot.gpuPlaybackReconTextureNoReadbackCandidate = false;
    slot.gpuPlaybackReconTextureInputBayerFrame.clear();
    slot.gpuPlaybackReconTextureInputBorrowedFromRawImage16 = false;
    slot.gpuPlaybackReconTextureBayerFrame.clear();
    slot.gpuPlaybackReconTextureState = {};
    slot.gpuPlaybackReconTextureWidth = 0;
    slot.gpuPlaybackReconTextureHeight = 0;
    slot.gpuPlaybackReconTextureBlackLevel = 0;
    slot.gpuPlaybackReconTextureWbMultipliers = {{1.0, 1.0, 1.0}};
    // Keys that an attempt sets only when it applies. The next attempt would not take them back.
    for( const QString &key : { QStringLiteral("gpu_amaze_debayer_active"), QStringLiteral("gpu_amaze_texture_present_candidate"),
                                QStringLiteral("gpu_playback_recon_amaze_texture_present_candidate"),
                                QStringLiteral("render_thread_cpu_amaze_debayer_skipped_for_gpu_tex_nr"),
                                QStringLiteral("render_thread_processed8_skipped_for_gpu_tex_nr"),
                                QStringLiteral("cpu_dualiso_reduced_recon_consumed") } )
        slot.stageTimingTelemetry.remove( key );
}

// Status-bar text for the bad-frame count; empty when the clip has none.
inline QString skippedStatusText( uint64_t badCount )
{
    if( badCount == 0 ) return QString();
    if( badCount == 1 ) return QStringLiteral( "Skipped 1 bad frame" );
    return QStringLiteral( "Skipped %1 bad frames" ).arg( static_cast<qulonglong>( badCount ) );
}

// HUB ADDENDUM: a stored cut narrower than the clip reads "Cut <in>-<out> of <total>" (1-based, inclusive, as the cut
// controls show them), so a cut is never mistaken for a damaged-frame wall. Empty when the cut spans the whole clip.
inline bool cutIsNarrowerThanClip( uint64_t cutIn1, uint64_t cutOut1, uint64_t totalFrames )
{
    return totalFrames > 0 && ( cutIn1 > 1 || cutOut1 < totalFrames );
}

inline QString cutStatusText( uint64_t cutIn1, uint64_t cutOut1, uint64_t totalFrames )
{
    if( !cutIsNarrowerThanClip( cutIn1, cutOut1, totalFrames ) ) return QString();
    return QStringLiteral( "Cut %1-%2 of %3" )
        .arg( static_cast<qulonglong>( cutIn1 ) )
        .arg( static_cast<qulonglong>( cutOut1 ) )
        .arg( static_cast<qulonglong>( totalFrames ) );
}

// Both texts in one status line ("" when neither applies).
inline QString combinedStatusText( uint64_t badCount, uint64_t cutIn1, uint64_t cutOut1, uint64_t totalFrames )
{
    const QString bad = skippedStatusText( badCount );
    const QString cut = cutStatusText( cutIn1, cutOut1, totalFrames );
    if( bad.isEmpty() ) return cut;
    if( cut.isEmpty() ) return bad;
    return bad + QStringLiteral( " | " ) + cut;
}

// What the bad-frame indicator does to the status bar. The bar shows `current`; the indicator last put `ownText` there
// (empty: it owns nothing) and now wants `newText` (empty: nothing to say). One decision for all three
// refreshBadFrameIndicators sites: the clip-closed clear, the unchanged-state reshow and the changed-text update.
enum class StatusBarAction
{
    Leave,
    Show,
    Clear
};

// r5 (luna A1): the indicator writes only a bar that is empty or shows its own text. Another notice on screen (the
// 4000 ms conform audio-muted notice, the GPU device-loss notice) is left alone; the unchanged-state reshow puts the
// indicator's text back on the first refresh after that notice expires.
inline StatusBarAction statusBarAction( const QString &current, const QString &ownText, const QString &newText )
{
    const bool barShowsOwn = !ownText.isEmpty() && current == ownText;
    if( newText.isEmpty() ) return barShowsOwn ? StatusBarAction::Clear : StatusBarAction::Leave;
    if( !( current.isEmpty() || barShowsOwn ) || current == newText ) return StatusBarAction::Leave;
    return StatusBarAction::Show;
}

// Slider x (0..widthPx-1) of a 0-based frame; the slider's range is 0..totalFrames-1: round(frame * (widthPx - 1) /
// last), half up. r6 (CoS G11, luna advisory A1 on 0295479e): exact at every clip length. When frame * (widthPx - 1)
// could wrap uint64, the product is built as a quotient and remainder of `last` one bit of the width at a time.
inline int tickX( uint64_t frame, uint64_t totalFrames, int widthPx )
{
    if( widthPx <= 1 || totalFrames <= 1 ) return 0;
    const uint64_t last = totalFrames - 1;
    const uint64_t clamped = frame > last ? last : frame;
    const uint64_t w = static_cast<uint64_t>( widthPx - 1 );
    const uint64_t half = last / 2;
    if( last <= ( UINT64_MAX - half ) / w ) return static_cast<int>( ( clamped * w + half ) / last );
    // q * last + r == clamped * (the bits of w read so far), r < last throughout. Doubling r and adding clamped
    // (<= last) each carry at most one `last` into q, and neither step wraps: each compares against last - r first.
    uint64_t q = 0;
    uint64_t r = 0;
    for( int bit = 30; bit >= 0; --bit )   // w < 2^31
    {
        q <<= 1;
        if( r >= last - r ) { r -= last - r; ++q; } else { r <<= 1; }
        if( ( w >> bit ) & 1u )
        {
            if( r >= last - clamped ) { r -= last - clamped; ++q; } else { r += clamped; }
        }
    }
    if( r >= last - half ) ++q;
    return static_cast<int>( q );
}

// Distinct, ascending tick positions for a set of bad frames (several frames can share a pixel).
inline std::vector<int> tickPositions( const std::vector<uint64_t> &badFrames, uint64_t totalFrames, int widthPx )
{
    std::vector<int> out;
    if( widthPx <= 0 || totalFrames == 0 ) return out;
    std::vector<uint64_t> sorted( badFrames );
    std::sort( sorted.begin(), sorted.end() );
    for( uint64_t f : sorted )
    {
        if( f >= totalFrames ) continue;
        const int x = tickX( f, totalFrames, widthPx );
        if( out.empty() || out.back() != x ) out.push_back( x );
    }
    return out;
}

// Shaded spans [x0, x1) of the slider outside an active cut (1-based inclusive cut); empty spans are dropped.
struct ShadeSpan
{
    int x0;
    int x1;
};

inline std::vector<ShadeSpan> cutShadeSpans( uint64_t cutIn1, uint64_t cutOut1, uint64_t totalFrames, int widthPx )
{
    std::vector<ShadeSpan> out;
    if( !cutIsNarrowerThanClip( cutIn1, cutOut1, totalFrames ) || widthPx <= 0 ) return out;
    const int inX = tickX( cutIn1 - 1, totalFrames, widthPx );
    const int outX = tickX( cutOut1 - 1, totalFrames, widthPx );
    if( inX > 0 ) out.push_back( ShadeSpan{ 0, inX } );
    if( outX + 1 < widthPx ) out.push_back( ShadeSpan{ outX + 1, widthPx } );
    return out;
}

// One "playback.bad_frame" log line per newly bad frame of a clip; reset on clip change.
class LogDedup
{
public:
    bool shouldLog( uint64_t frame ) { return m_logged.insert( frame ).second; }
    void reset() { m_logged.clear(); }
    size_t loggedCount() const { return m_logged.size(); }

private:
    std::unordered_set<uint64_t> m_logged;
};

inline QString badFrameLogFields( uint64_t frame, const char *reason, int64_t substitute )
{
    return QStringLiteral( "frame=%1 reason=%2 substitute=%3" )
        .arg( static_cast<qulonglong>( frame ) )
        .arg( QString::fromLatin1( reason ? reason : "decode_failed" ) )
        .arg( static_cast<qlonglong>( substitute ) );
}

} // namespace BadFramePlaybackPolicy

#endif // BADFRAMEPLAYBACKPOLICY_H
