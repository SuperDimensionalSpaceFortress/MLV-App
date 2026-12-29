#ifndef HDRCLIPPROBE_H
#define HDRCLIPPROBE_H

// GUI-HDR-PROBE-RENDER-STATUS-1: the "is this an HDR clip" question of the pipe export (MainWindow::startExportPipe),
// header-only so the pipeline suite runs it on real clips (tests/pipeline/test_hdr_clip_probe.cpp).

#include "../../src/mlv_include.h"

#include <algorithm>
#include <cmath>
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

/* Do the recorded numbers let `first` and first + 1 be neighbours? Not after a lost picture and not for a copy. A number that goes
 * back is a restart of the counter and no gap. */
inline bool noGapAfter( mlvObject_t *video, uint64_t first )
{
    const uint32_t number = video->video_index[first].frame_number;
    const uint32_t next = video->video_index[first + 1].frame_number;
    return next == number + 1u || next < number;
}

/* May the pair at `first` decide, as the middle pair or in its place? A pair in its place must be two frames recorded one after
 * the other, in the light and dark order of the middle pair (1.3 and 0.7 are not mirror images). The recorded number tells both:
 * after a frame that the recording lacks, the place in the clip does not. A DNG folder and an MCRAW clip are numbered by place
 * when they are opened, so a gap in them stays unseen here and is left to the vote. */
inline bool pairReplacesMiddle( mlvObject_t *video, uint64_t middle, uint64_t first )
{
    if( first == middle ) return noGapAfter( video, first );
    const uint32_t number = video->video_index[first].frame_number;
    return video->video_index[first + 1].frame_number == number + 1u
        && ( ( number ^ video->video_index[middle].frame_number ) & 1u ) == 0;
}

/* The middle pair (sums sum1 and sum2) says HDR: does a third picture say so too? One change of the light inside the pair of a
 * normal clip looks the same. In an HDR clip the picture beside the pair is like the far one of the pair, after a change of the
 * light it is like the near one. The picture after the pair is asked first. When it cannot be used or says no, the one before the
 * pair is asked too: in an HDR clip that lacks the picture behind its pair the next one is like the near one as well. One yes is
 * enough. If neither can be used, the yes stands. Each render counts as a pair of its own in the bounds of clipIsHdr. */
template <typename RenderLock>
bool thirdPictureConfirms( mlvObject_t *video, RenderLock &renderLock, int threads, uint64_t middle, uint16_t *buffer,
                           size_t words, double sum1, double sum2, int renderedPairs, int wastedRenders )
{
    bool confirmed = true;
    for( const bool after : { true, false } )
    {
        if( after ? middle + 2 >= getMlvFrames( video ) : middle == 0 ) continue;
        const uint64_t third = after ? middle + 2 : middle - 1;
        if( !noGapAfter( video, after ? middle + 1 : third ) || mlvFrameIsKnownBad( video, third ) ) continue;
        if( renderedPairs++ >= kMaxRenderedPairs || wastedRenders >= kMaxWastedRenders ) break;
        double sum3 = 0;
        const FrameResult result = renderedSum( video, renderLock, threads, third, buffer, words, &sum3 );
        if( result == FrameResult::RenderFailed ) ++wastedRenders;
        if( result != FrameResult::Picture ) continue;
        const double toFirst = std::fabs( sum3 - sum1 );
        const double toSecond = std::fabs( sum3 - sum2 );
        if( after ? toFirst < toSecond : toSecond < toFirst ) return true;
        confirmed = false;
    }
    return confirmed;
}

/* Compares two neighbouring pictures from the middle of the clip; an HDR clip alternates light and dark frames. Only real
 * pictures decide: a pair with an unreadable frame or a failed render is passed over for the next one outwards. The middle
 * pair decides alone, unless the numbers show a gap inside it; its yes needs a third picture. Without it the replacement pairs
 * vote, and the first answer with two votes wins: in a single pair one change of the light in a normal clip looks like HDR, and
 * one gap that the numbers do not show looks like no HDR. A copy of a recorded pair does not vote again. A clip in which the
 * numbers allow no pair at all keeps the answer of its middle pair.
 * No answer within the bounds is "not HDR", also for an HDR clip too short or too damaged for two good pairs.
 * Accepted limits, each with the answer "not HDR" for an HDR clip, which is then exported unblended:
 * - A clip that is numbered by place lacks a picture shortly before its middle, and its middle picture is unreadable too. Behind
 *   the gap light and dark have changed places, so two pairs before it can both look alike to the limits when light and dark
 *   differ by little (about 1.35).
 * - Light and dark differ so little at the middle of the clip that their ratio stays within the limits 0.7 and 1.3.
 * - Every pair has a gap in its numbers, and the middle pair lacks one picture more than the others: its two pictures are then
 *   both light or both dark.
 * - In the vote a number that is used again after a restart of the counter counts once, so a second good pair can be passed over.
 * - The light changes so much between the two middle pictures that no picture beside them confirms the pair.
 * The other way round, a flash on one middle picture alone of a normal clip is HDR: the same four pictures can be an HDR clip.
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
    int votes[3] = { 0, 0, 0 }; /* of the replacement pairs: alike, light first, dark first */
    uint32_t voted[3] = { 0, 0, 0 }; /* their recorded numbers: a fourth vote always decides */
    int voters = 0;
    bool numbered = false; /* false: no pair has usable numbers, so only the middle pair is asked */
    for( uint64_t first = 0; !numbered && first + 1 < frames; first++ ) numbered = pairReplacesMiddle( video, middle, first );
    for( uint64_t distance = 0; distance <= middle || middle + distance + 1 < frames; distance++ )
    {
        for( const bool after : { false, true } )
        {
            if( after ? ( distance == 0 || middle + distance + 1 >= frames ) : distance > middle ) continue;
            const uint64_t first = after ? middle + distance : middle - distance;
            if( numbered ? !pairReplacesMiddle( video, middle, first ) : distance != 0 ) continue;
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
            if( distance == 0 && answer != 0 )
                return thirdPictureConfirms( video, renderLock, threads, middle, buffer.get(), words, average1, average2,
                                             renderedPairs, wastedRenders );
            if( distance == 0 || ++votes[answer] == 2 ) return answer != 0;
            voted[voters++] = number;
        }
    }
    return false;
}

} // namespace hdr_clip_probe

#endif // HDRCLIPPROBE_H
