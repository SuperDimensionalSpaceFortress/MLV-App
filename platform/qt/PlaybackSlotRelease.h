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
// (adversary A1 on fd68982e): moved here verbatim from RenderFrameThread.cpp so a console test can drive it.
inline bool playbackFrameWithinLookaheadWindow( uint32_t frameNumber,
                                                int activePlaybackTarget,
                                                int cutInFrame,
                                                int cutOutFrame,
                                                int lookaheadDepth,
                                                bool loopEnabled )
{
    if( activePlaybackTarget < 0 || lookaheadDepth < 0 ) return true;

    const int frame = static_cast<int>( frameNumber );
    const int depth = std::max( 0, lookaheadDepth );
    if( frame == activePlaybackTarget ) return true;

    if( cutOutFrame < cutInFrame )
    {
        return frame >= activePlaybackTarget
            && frame <= activePlaybackTarget + depth;
    }

    const int cutIn = std::max( 0, cutInFrame );
    const int cutOut = std::max( cutIn, cutOutFrame );
    if( activePlaybackTarget < cutIn || activePlaybackTarget > cutOut
     || frame < cutIn || frame > cutOut )
    {
        return frame >= activePlaybackTarget
            && frame <= activePlaybackTarget + depth;
    }

    if( !loopEnabled )
    {
        return frame >= activePlaybackTarget
            && frame <= std::min( cutOut, activePlaybackTarget + depth );
    }

    const int loopSpan = cutOut - cutIn + 1;
    if( loopSpan <= 0 ) return frame == activePlaybackTarget;

    int distance = frame - activePlaybackTarget;
    if( distance < 0 ) distance += loopSpan;
    return distance >= 0 && distance <= depth;
}

#endif
