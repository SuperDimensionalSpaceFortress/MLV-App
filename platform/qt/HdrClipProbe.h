#ifndef HDRCLIPPROBE_H
#define HDRCLIPPROBE_H

// GUI-HDR-PROBE-RENDER-STATUS-1: the "is this an HDR clip" question of the pipe export (MainWindow::startExportPipe),
// header-only so the pipeline suite runs it on real clips (tests/pipeline/test_hdr_clip_probe.cpp).

#include "../../src/mlv_include.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <new>

namespace hdr_clip_probe
{

/* The probe runs on the GUI thread, so its work is bounded: pairs with a render, and renders spent on pairs that were given
 * up. A render that only finds its frame known bad counts for the first bound, not for the second. A damaged file of a DNG
 * folder is not known bad, only a failed render, so it counts for both. */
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

/* May the pair at `first` vote in place of the sampled pair? Its two recorded numbers must follow each other, and the first of them
 * must be odd or even like the first number of the sampled pair. That stands for two frames recorded one after the other, in the
 * light and dark order of the sampled pair (1.3 and 0.7 are not mirror images), but only as far as the numbers are right. They can
 * show a frame that the recording lacks; the place in the clip cannot. A DNG folder and an MCRAW clip are numbered by place when
 * they are opened, so a gap in them stays unseen here and is left to the vote. */
inline bool pairReplacesSampled( mlvObject_t *video, uint64_t sampled, uint64_t first )
{
    const uint32_t number = video->video_index[first].frame_number;
    return video->video_index[first + 1].frame_number == number + 1u
        && ( ( number ^ video->video_index[sampled].frame_number ) & 1u ) == 0;
}

/* Does the clip alternate light and dark frames? One pair of neighbouring pictures is sampled. If both are real pictures, their
 * ratio decides alone, with two renders, as it always did.
 * The first of them is ( frames / 2 - 1 ) & 0xFF, because the number was kept in a uint8_t. From 514 frames on that is not the
 * middle of the clip: an older fault with a card of its own, HDR-PROBE-SAMPLE-WRAPS-AT-256-1, and not repaired here.
 * If a picture of the sampled pair is unreadable or its render failed, the pairs around it vote, outwards, and the first answer
 * with two votes wins: in a single pair one change of the light can look like HDR, and one gap that the numbers do not show can look
 * like no HDR. A copy of a recorded pair does not vote again. No answer within the bounds is "not HDR".
 * Accepted limits: the vote can miss an HDR clip. The answer is then "not HDR", and the probe adds no HDR filter. (The other filters
 * of the export, and what it does about a failed render, do not depend on the probe.) The vote can miss an HDR clip when
 * - no answer gets two votes: the clip is too short or too damaged, its numbers allow too few pairs, or a bound is reached. This
 *   includes a short clip with readable pictures, if a render of the sampled pair fails only once.
 * - a clip that is numbered by place lacks a picture near the sampled pair. Behind the gap light and dark have changed places, so if
 *   they differ by little (about 1.35), two pairs can look alike to the limits. Two equal HDR votes can still win as well.
 * - a number is used again after a restart of the counter. It counts once, so a second good pair can be passed over.
 * RenderLock has lock() and unlock(): the render thread in the app, a counting lock in the tests. */
template <typename RenderLock>
bool clipIsHdr( mlvObject_t *video, RenderLock &renderLock, int threads )
{
    const uint64_t frames = getMlvFrames( video );
    if( frames < 2 ) return false;

    const size_t words = static_cast<size_t>( getMlvWidth( video ) ) * static_cast<size_t>( getMlvHeight( video ) ) * 3u;
    const std::unique_ptr<uint16_t[]> buffer( new ( std::nothrow ) uint16_t[words] );
    if( !buffer ) return false;

    const uint64_t sampled = ( frames / 2 - 1 ) & 0xFF;
    int renderedPairs = 0;
    int wastedRenders = 0;
    int votes[3] = { 0, 0, 0 }; /* of the replacement pairs: alike, light first, dark first */
    uint32_t voted[3] = { 0, 0, 0 }; /* their recorded numbers: a fourth vote always decides */
    int voters = 0;
    for( uint64_t distance = 0; distance <= sampled || sampled + distance + 1 < frames; distance++ )
    {
        for( const bool after : { false, true } )
        {
            if( after ? ( distance == 0 || sampled + distance + 1 >= frames ) : distance > sampled ) continue;
            const uint64_t first = after ? sampled + distance : sampled - distance;
            if( distance != 0 && !pairReplacesSampled( video, sampled, first ) ) continue;
            const uint32_t number = video->video_index[first].frame_number;
            if( std::find( voted, voted + voters, number ) != voted + voters ) continue;
            if( mlvFrameIsKnownBad( video, first ) || mlvFrameIsKnownBad( video, first + 1 ) ) continue;

            /* No pair starts that could pass a bound. A pair can waste two renders: a good first one and a failed second one. */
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
            const double quot = average1 / ( average2 == 0 ? 1 : average2 );
            const int answer = quot > 1.3 ? 1 : ( quot < 0.7 ? 2 : 0 );
            if( distance == 0 || ++votes[answer] == 2 ) return answer != 0;
            voted[voters++] = number;
        }
    }
    return false;
}

} // namespace hdr_clip_probe

#endif // HDRCLIPPROBE_H
