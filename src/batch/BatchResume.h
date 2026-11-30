#ifndef BATCHRESUME_H
#define BATCHRESUME_H

/* IN-APP-BATCH-PROCESSING-1 (sol A1, r3 A1): where `--resume` restarts a partly exported CDNG clip.
 *
 * Every DNG is written as <name>.partial and renamed when whole (src/dng/dng.c, dng_commit_partial), so a
 * frame file under its final name is complete. A stopped run can leave ANY frame missing, not only the
 * newest: the async writer's threads finish out of order and one can stall on an old frame while the others
 * write far past it. Resume therefore restarts at the first frame of the range whose file is missing. */

#include <cstdint>

namespace batch_resume {

/* All values 1-based. firstMissing: the first frame in cutIn..cutOut without a file, or 0 when every frame
 * has one (then the range's last frame is exported again, so the run still proves it can write). */
inline uint32_t resumeCutIn( uint32_t firstMissing, uint32_t cutIn, uint32_t cutOut )
{
    uint32_t from = firstMissing == 0 ? cutOut : firstMissing;
    if( from > cutOut ) from = cutOut;
    if( from < cutIn ) from = cutIn;
    return from;
}

} // namespace batch_resume

#endif // BATCHRESUME_H