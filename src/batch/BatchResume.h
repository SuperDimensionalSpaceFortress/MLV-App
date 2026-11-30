#ifndef BATCHRESUME_H
#define BATCHRESUME_H

/* IN-APP-BATCH-PROCESSING-1 (sol A1): where `--resume` restarts a partly exported CDNG clip.
 *
 * A stopped run (the Batch panel's Pause kills the child) can leave the frames it was writing half-written
 * under their final names, so the highest existing frame is never trusted. Only frames still in flight can
 * be partial: the producer's one, the async writer's queue and its threads (src/dng/dng.c:
 * DNG_PAYLOAD_WRITER_MAX_QUEUE_DEPTH 8 + DNG_PAYLOAD_WRITER_MAX_THREAD_COUNT 4 + 1 = 13), all among the newest
 * frames dispatched. Resume therefore re-exports the last kResumeRedoFrames frames up to the highest one on
 * disk, and never reports a clip complete from file names alone. */

#include <cstdint>

namespace batch_resume {

constexpr uint32_t kResumeRedoFrames = 16;

/* All values 1-based. lastExisting: the frame the highest DNG on disk belongs to. Returns the cut-in to
 * export from: never below cutIn, never past cutOut (files beyond the range still redo its last frame). */
inline uint32_t resumeCutIn( uint32_t lastExisting, uint32_t cutIn, uint32_t cutOut )
{
    uint32_t from = lastExisting > kResumeRedoFrames ? lastExisting - kResumeRedoFrames + 1 : 1u;
    if( from > cutOut ) from = cutOut;
    if( from < cutIn ) from = cutIn;
    return from;
}

} // namespace batch_resume

#endif // BATCHRESUME_H
