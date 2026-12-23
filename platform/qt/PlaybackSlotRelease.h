#ifndef PLAYBACKSLOTRELEASE_H
#define PLAYBACKSLOTRELEASE_H

#include <algorithm>
#include <cstdint>

// CPU-SCOPE-LIVE-HEAP-CORRUPTION-1 F1: which slots a playback generation cancel may
// release. A Ready slot has no borrower, so cancelling it is safe. A Presenting slot is
// pinned (MainWindow.h PlaybackPrepTask): its borrower -- the prep worker's in-flight
// task, a queued prep result, or the present in progress -- still reads it, and the
// borrower releases it by serial on its own drop path. Releasing it here let the
// render thread recycle a buffer the borrower was still using.
enum class PlaybackSlotHold
{
    Ready,
    Presenting,
    Other
};

inline bool playbackCancelReleasesSlot( PlaybackSlotHold hold,
                                        bool playbackActive,
                                        uint64_t slotGeneration,
                                        uint64_t cancelGeneration )
{
    return playbackActive
        && slotGeneration == cancelGeneration
        && hold == PlaybackSlotHold::Ready;
}

// PLAYER-FULLSCREEN-KEEPS-PLAYING-1 r1 fix 2 (adversary A1 on 4bbdcd9a): a display-change invalidation mid-Play cancels the
// old generation's queued requests and Ready slots, but a slot still RENDERING then is published Ready later, carrying the
// old generation. A lookahead slot is acquired only for the active generation and the forward-window prune looks only at
// the active generation, so that slot was never freed: with one frame slot the next request waited for it forever. A
// Ready lookahead slot of an OLDER generation can never be presented, so it is released; a Presenting one stays pinned
// (its borrower releases it by serial), and a slot of the active (or a newer) generation is never touched.
inline bool playbackRetiredLookaheadSlotReleases( PlaybackSlotHold hold,
                                                  bool lookaheadRequest,
                                                  uint64_t slotGeneration,
                                                  uint64_t activeGeneration )
{
    return hold == PlaybackSlotHold::Ready
        && lookaheadRequest
        && slotGeneration < activeGeneration;
}

// EVERY-FRAME-PHASE3-OFF-LOOKAHEAD-IDLE-STALL-1: "published" is slot.ready alone (r28 ruling); Phase3Mode::Disabled publishes
// with the state left Idle, and acquireReadySlotLocked clears ready, so the state is never part of the test. Requiring
// SlotState::Ready here hid a published lookahead frame with Phase 3 off: drawFrame(N) left m_frameStillDrawing set, no
// drawFrameReady was posted, and every playback tick returned until stop or seek.
inline bool playbackLookaheadSlotPublishedFor( bool ready,
                                               bool lookaheadRequest,
                                               uint64_t slotGeneration,
                                               uint64_t activeGeneration,
                                               uint32_t slotFrame,
                                               uint32_t frame )
{
    return ready
        && lookaheadRequest
        && slotGeneration == activeGeneration
        && slotFrame == frame;
}

// The forward lookahead window the prune keeps: the target, up to lookaheadDepth frames after it, bounded by the cut and
// wrapped only under Loop; a negative target or depth disables rejection. EVERY-FRAME-PHASE3-OFF-LOOKAHEAD-IDLE-STALL-1 r2
// (adversary A1 on fd68982e): moved here from RenderFrameThread.cpp so a console test can drive it, and every sum is 64-bit:
// the int forms of target + depth and cutOut - cutIn + 1 overflowed for a target or cut near INT_MAX (a published Idle
// lookahead slot now reaches this test from the prune), and a wrapped sum rejected an in-window frame.
inline bool playbackFrameWithinLookaheadWindow( uint32_t frameNumber,
                                                int activePlaybackTarget,
                                                int cutInFrame,
                                                int cutOutFrame,
                                                int lookaheadDepth,
                                                bool loopEnabled )
{
    if( activePlaybackTarget < 0 || lookaheadDepth < 0 ) return true;

    const int64_t frame = static_cast<int64_t>( frameNumber );
    const int64_t target = static_cast<int64_t>( activePlaybackTarget );
    const int64_t depth = static_cast<int64_t>( lookaheadDepth );
    if( frame == target ) return true;

    if( cutOutFrame < cutInFrame )
    {
        return frame >= target
            && frame <= target + depth;
    }

    const int64_t cutIn = std::max<int64_t>( 0, cutInFrame );
    const int64_t cutOut = std::max<int64_t>( cutIn, cutOutFrame );
    if( target < cutIn || target > cutOut )
    {
        return frame >= target
            && frame <= target + depth;
    }
    // r2 (adversary pass 2 A1 on 25e5a576): with the target inside the cut, the lookahead enqueue (MainWindow.cpp
    // queuePlaybackLookaheadRequests) never queues a frame outside it -- it stops at the cut-out without Loop and wraps to the
    // cut-in with Loop -- so a frame outside the cut is stale (the cut was edited mid-play). It used to read as in-window
    // through the uncapped forward range, and a published Idle slot there was never released: with one frame slot the next
    // target could not render.
    if( frame < cutIn || frame > cutOut ) return false;

    if( !loopEnabled )
    {
        return frame >= target
            && frame <= std::min<int64_t>( cutOut, target + depth );
    }

    const int64_t loopSpan = cutOut - cutIn + 1;
    int64_t distance = frame - target;
    if( distance < 0 ) distance += loopSpan;
    return distance <= depth;
}

#endif
