#ifndef BATCHRESUME_H
#define BATCHRESUME_H

/* IN-APP-BATCH-PROCESSING-1 (sol A1, r3 A1): where `--resume` restarts a partly exported CDNG clip.
 *
 * Every DNG is written as <name>.partial and renamed when whole (src/dng/dng.c, dng_commit_partial), so a
 * frame file under its final name is complete. A stopped run can leave ANY frame missing, not only the
 * newest: the async writer's threads finish out of order and one can stall on an old frame while the others
 * write far past it. Resume therefore restarts at the first frame of the range whose file is missing. */

#include <cstdint>
#include <string>

namespace batch_resume {

/* All values 1-based. firstMissing: the first frame in cutIn..cutOut without a file, or 0 when every frame
 * has one. INAPP-BATCH-SPLIT-B-RUNNER-1 F4: 0 means the clip is complete; the runner then writes nothing, as
 * master did (RESUME already_complete), and 0 is returned here: there is no frame to restart at. */
inline uint32_t resumeCutIn( uint32_t firstMissing, uint32_t cutIn, uint32_t cutOut )
{
    if( firstMissing == 0 ) return 0;
    uint32_t from = firstMissing;
    if( from > cutOut ) from = cutOut;
    if( from < cutIn ) from = cutIn;
    return from;
}

/* RAW-LEVELS-AUTO-DETECT-1 r4 (Grok G4 / adversary 877fb79e A4): the RAW levels a CDNG attempt writes into every DNG
 * of its sequence (the in-effect black / white after the receipt, the RAW levels resolver and Look Assist), with their
 * provenance and the Raw Fix switch. The runner keeps it beside the frames (<clip>.rawlevels) for the next --resume. */
inline std::string rawLevelsRecord( int black, int white, int source, bool rawFixesEnabled )
{
    return "raw-levels v1 black=" + std::to_string( black ) + " white=" + std::to_string( white )
         + " source=" + std::to_string( source ) + " rawfix=" + ( rawFixesEnabled ? "1" : "0" );
}

/* The cut-in a resumed attempt exports from. Frames before advancedCutIn are credited only when the attempt that wrote
 * them recorded EXACTLY the levels this attempt resolved; a different pair or provenance, or no record at all (an older
 * build, a lost file), restarts from the receipt's cut-in, so one DNG sequence never mixes two RAW level pairs. */
inline uint32_t resumeCutInForLevels( uint32_t advancedCutIn, uint32_t cutIn, const std::string &priorRecord,
                                      const std::string &currentRecord )
{
    if( advancedCutIn <= cutIn ) return advancedCutIn;
    if( priorRecord.empty() || priorRecord != currentRecord ) return cutIn;
    return advancedCutIn;
}

} // namespace batch_resume

#endif // BATCHRESUME_H
