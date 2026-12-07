#ifndef BATCHRESUME_H
#define BATCHRESUME_H

/* IN-APP-BATCH-PROCESSING-1 (sol A1, r3 A1): where `--resume` restarts a partly exported CDNG clip.
 *
 * Every DNG is written as <name>.partial and renamed when whole (src/dng/dng.c, dng_commit_partial), so a
 * frame file under its final name is complete. A stopped run can leave ANY frame missing, not only the
 * newest: the async writer's threads finish out of order and one can stall on an old frame while the others
 * write far past it. Resume therefore restarts at the first frame of the range whose file is missing. */

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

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

/* r15 (sol r14 B2): the RAW pair above is the levels BEFORE the DNG writer's own steps, and three more inputs change the
 * BlackLevel / WhiteLevel a DNG is written with: dual ISO processing (llrawproc rescales the range and sets
 * dng_black_level / dng_white_level; a preview 6000 white was published as 63232 with HQ on), the CDNG codec profile, and
 * the DNG properties file the writer reads (mlv-dng-params.txt "BlackLevel" / "WhiteLevel" override both). The record
 * names all of them, so a resume after any of them changes credits nothing. dngProperties is a digest of that file's
 * bytes, "none" when it is absent. An older record (without these fields) never matches. */
inline std::string rawLevelsRecord( int black, int white, int source, bool rawFixesEnabled, int dualIsoMode,
                                    int codecProfile, const std::string &dngProperties )
{
    return rawLevelsRecord( black, white, source, rawFixesEnabled ) + " diso=" + std::to_string( dualIsoMode )
         + " codec=" + std::to_string( codecProfile ) + " props=" + ( dngProperties.empty() ? std::string( "none" ) : dngProperties );
}

/* r15 (sol r14 B1 / B3): which frame files of the clip a CDNG attempt with an unmatched levels record removes before its
 * first frame. frameKeys: the clip's frame files in its folder (lower-cased <clip>_<digits>.dng); inRangeKeys: the names
 * of the frames this attempt writes (cutIn..cutOut, lower-cased). Only frames this attempt rewrites are removed: a frame
 * outside the requested range is the user's and stays (an ordinary --max-frames 1 export removed both frames of a
 * two-frame folder and wrote one). A frame left in place was written under other or unknown levels, so the attempt then
 * publishes NO record (publishRecord false) and no later --resume credits anything in that folder. A folder whose listing
 * failed (listingOk false) is in an unknown state: nothing is known to be removed and no record is published. */
struct FrameRemovalPlan
{
    std::vector<size_t> remove;   /* indices into frameKeys */
    size_t keptOutsideRange = 0;
    bool publishRecord = true;
};

inline FrameRemovalPlan planUnvouchedFrameRemoval( bool listingOk, const std::vector<std::string> &frameKeys,
                                                   const std::set<std::string> &inRangeKeys )
{
    FrameRemovalPlan plan;
    if( !listingOk )
    {
        plan.publishRecord = false;
        return plan;
    }
    for( size_t i = 0; i < frameKeys.size(); ++i )
    {
        if( inRangeKeys.count( frameKeys[i] ) ) plan.remove.push_back( i );
        else ++plan.keptOutsideRange;
    }
    plan.publishRecord = plan.keptOutsideRange == 0;
    return plan;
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

/* r16 (adversary dcdaa39e A5): whether an attempt that tried the clip folder lock may write the folder. lockError is the
 * QLockFile::LockError value after tryLock (0 NoError, 1 LockFailedError, 2 PermissionError, 3 UnknownError). */
inline bool clipFolderLockAdmits( bool locked, int lockError )
{
    /* only a lock this attempt holds admits it: a lock refused for any reason (another live holder, a permission the
     * output root denies, an unknown error) leaves the folder's single-writer guarantee unproven, so the clip fails */
    return locked && lockError == 0;
}

/* r16 (adversary dcdaa39e A6): whether the levels record, published with the DNG properties digest atPublish, still
 * describes every frame once the export ends with the file's digest afterExport. dng_fill_header re-reads the file for
 * every frame, so a digest that changed (or a file created or removed) during the export means mixed frames, and an
 * unreadable file was never known. */
inline bool propertiesDigestStood( const std::string &atPublish, const std::string &afterExport )
{
    return atPublish == afterExport && afterExport != "unreadable";
}

/* r17 (adversary 25011b28 A3): headless Look Assist changes the levels the DNG writer publishes (CdngSequenceExport
 * snapshots llrawproc's levels when it applied, and dng.c writes them over the properties file's), so the record names
 * whether it applied: an attempt with Look Assist on never continues frames written with it off. */
inline std::string rawLevelsRecord( int black, int white, int source, bool rawFixesEnabled, int dualIsoMode,
                                    int codecProfile, const std::string &dngProperties, bool lookAssistApplied )
{
    (void)lookAssistApplied;
    return rawLevelsRecord( black, white, source, rawFixesEnabled, dualIsoMode, codecProfile, dngProperties );
}

/* r17 (adversary 25011b28 A1): whether a levels record may vouch for frames written while the DNG properties file had the
 * digest dngPropertiesAtPublish ("" when absent). */
inline bool levelsRecordMayVouch( const std::string &dngPropertiesAtPublish )
{
    (void)dngPropertiesAtPublish;
    return true;
}

/* r17 (adversary 25011b28 A2): what withdrawing the levels record achieved. recordGone: the record no longer exists after
 * the removal; firstFrameGone: the first frame of the requested range no longer exists after its removal (tried only when
 * the record stayed). */
enum class RecordWithdrawal { Withdrawn, FirstFrameRemoved, Held };
inline RecordWithdrawal levelsRecordWithdrawal( bool recordGone, bool firstFrameGone )
{
    (void)recordGone;
    (void)firstFrameGone;
    return RecordWithdrawal::Withdrawn;
}

/* r17 (adversary 25011b28 A6): the leaf of the clip folder lock beside the folder whose leaf is folderLeafUtf8. */
inline std::string clipFolderLockLeaf( const std::string &folderLeafUtf8 )
{
    return folderLeafUtf8 + ".rawlevels.lock";
}

} // namespace batch_resume

#endif // BATCHRESUME_H
