#ifndef HDRCLIPPROBE_H
#define HDRCLIPPROBE_H

// GUI-HDR-PROBE-RENDER-STATUS-1: the "is this an HDR clip" question of the pipe export (MainWindow::startExportPipe),
// header-only so the pipeline suite runs it on real clips (tests/pipeline/test_hdr_clip_probe.cpp).

#include "../../src/mlv_include.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>

namespace hdr_clip_probe
{

/* The probe runs on the GUI thread, so its work is bounded: pairs with a render, and renders spent on pairs that were given
 * up. A render that only finds its frame unreadable counts for the first bound, not for the second. */
const int kMaxRenderedPairs = 32;
const int kMaxWastedRenders = 4;

enum class FrameResult
{
    Picture,
    Unreadable,  /* mlvFrameIsKnownBad(): the frame's own data */
    RenderFailed /* no memory or a failed read: this render only */
};

/* Renders one frame under the lock and sums its picture outside it. */
template <typename RenderLock>
FrameResult renderedSum( mlvObject_t *video, RenderLock &renderLock, int threads, uint64_t frame, uint16_t *buffer,
                         size_t words, double *sum )
{
    //Lock render thread... there can only be one!
    renderLock.lock();
    getMlvProcessedFrame16( video, frame, buffer, threads );
    /* Once per render, on this thread, before the registry is asked (video_mlv.h). It is 0 for an unreadable frame, whose
     * picture is black all the same. */
    const bool renderFailed = mlvLastFrameRenderFailed() != 0;
    renderLock.unlock();
    if( mlvFrameIsKnownBad( video, frame ) ) return FrameResult::Unreadable;
    if( renderFailed ) return FrameResult::RenderFailed;
    *sum = 0;
    for( size_t i = 0; i < words; i++ ) *sum += buffer[i];
    return FrameResult::Picture;
}

/* Compares two neighbouring pictures from the middle of the clip; an HDR clip alternates light and dark frames. Only two
 * real pictures decide: a pair with an unreadable frame or a failed render is passed over for the next one outwards. The
 * pairs lie two frames apart, so each has the light and dark order of the middle pair (1.3 and 0.7 are not mirror images).
 * No answer within the bounds is "not HDR".
 * RenderLock has lock() and unlock(): the render thread in the app, a counting lock in the tests. */
template <typename RenderLock>
bool clipIsHdr( mlvObject_t *video, RenderLock &renderLock, int threads )
{
    const uint64_t frames = getMlvFrames( video );
    if( frames < 2 ) return false;

    const size_t words = static_cast<size_t>( getMlvWidth( video ) ) * static_cast<size_t>( getMlvHeight( video ) ) * 3u;
    const std::unique_ptr<uint16_t[]> buffer( new ( std::nothrow ) uint16_t[words] );
    if( !buffer ) return false;

    const uint64_t middle = frames / 2 - 1;
    int renderedPairs = 0;
    int wastedRenders = 0;
    for( uint64_t distance = 0; distance <= middle || middle + distance + 1 < frames; distance += 2 )
    {
        for( const bool after : { false, true } )
        {
            if( after ? ( distance == 0 || middle + distance + 1 >= frames ) : distance > middle ) continue;
            const uint64_t first = after ? middle + distance : middle - distance;
            if( mlvFrameIsKnownBad( video, first ) || mlvFrameIsKnownBad( video, first + 1 ) ) continue;

            /* A pair can waste both of its renders. */
            if( renderedPairs >= kMaxRenderedPairs || wastedRenders + 2 > kMaxWastedRenders ) return false;
            ++renderedPairs;

            double average1 = 0;
            const FrameResult one = renderedSum( video, renderLock, threads, first, buffer.get(), words, &average1 );
            if( one != FrameResult::Picture )
            {
                if( one == FrameResult::RenderFailed ) ++wastedRenders;
                continue;
            }
            double average2 = 0;
            const FrameResult two = renderedSum( video, renderLock, threads, first + 1, buffer.get(), words, &average2 );
            if( two != FrameResult::Picture )
            {
                wastedRenders += two == FrameResult::RenderFailed ? 2 : 1;
                continue;
            }

            //Compare pictures
            if( average2 == 0 ) average2 = 1;
            const double quot = average1 / average2;
            return quot > 1.3 || quot < 0.7;
        }
    }
    return false;
}

} // namespace hdr_clip_probe

#endif // HDRCLIPPROBE_H
