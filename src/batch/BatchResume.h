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
    return rawLevelsRecord( black, white, source, rawFixesEnabled, dualIsoMode, codecProfile, dngProperties )
         + " la=" + ( lookAssistApplied ? "1" : "0" );
}

/* AUTO-DISO-PIXEL-RESCUE-1: the record of a forced clip that the writer merges: the whole record of any other clip, and after it what its frames
 * are merged with, so frames of another merge are not continued. mergedMode is the Dual ISO mode of such a clip, and 0 for every other clip,
 * whose record stays as it is. An earlier build wrote no match, or no reconstruction, so an export of a merged forced clip starts again once.
 * Preview (2) uses only the row pattern (diso_get_preview): 1 to 4 is used as it is, anything else is found in the first frame and then kept,
 * whatever MLVAPP_DISO_PER_FRAME_PHASE says. On (1) uses EV, black delta and pattern (dualisopixels::forcedMatchOf) and the four settings of
 * the reconstruction (diso_get_full20bit); chromaSmooth is the one the writer leaves on, 0 in an ordinary export. With an automatic pattern (0)
 * the rows are found in each frame, or held from the first one (rowsFoundPerFrame false, MLVAPP_DISO_PER_FRAME_PHASE=0); both have a word of
 * their own.
 * A record that was cut short is no record: this one alone begins with "merged" and ends with "end", and "end" stands nowhere else in it. So a
 * shorter piece of it is neither the record of another merge nor the record of a clip that is not merged. */
inline std::string recordOfMergedClip( const std::string &record, int mergedMode, int evSlider, int blackDelta, int pattern,
                                       bool rowsFoundPerFrame, int interpolation, int aliasMap, int fullResBlending,
                                       int chromaSmooth )
{
    std::string match;
    if( mergedMode == 2 ) match = "preview/" + std::to_string( pattern >= 1 && pattern <= 4 ? pattern : 0 );
    else if( mergedMode == 1 )
    {
        match = std::to_string( evSlider ) + "/" + std::to_string( blackDelta ) + "/" + std::to_string( pattern );
        if( pattern == 0 ) match += rowsFoundPerFrame ? "/each" : "/held";
        match += " interpolation=" + std::to_string( interpolation ) + " aliasmap=" + ( aliasMap ? "1" : "0" )
               + " fullres=" + ( fullResBlending ? "1" : "0" )
               + " chroma=" + std::to_string( chromaSmooth >= 1 && chromaSmooth <= 3 ? chromaSmooth : 0 );
    }
    else return record;
    return "merged " + record + " match=" + match + " end";
}

/* AUTO-DISO-PIXEL-RESCUE-1: whether a resume may leave the finished frames of a clip as they are. foundByThisExport: the receipt did not hold
 * the forced mode, this export found the clip by its pixels. merged: the writer merges the frames. automaticPattern: no row pattern was picked.
 * recordMatches: the record beside the frames names exactly what this attempt writes.
 * With an automatic pattern a frame too weak to show its row phase takes the phase of the frame merged before it (dualiso.c). A resume skips the
 * finished frames and the record does not hold their phase, so such a clip is written again from its first frame, also when every frame is
 * there: a complete set can come from exports of two ranges. A picked pattern and "Auto Detect Every Frame" need no other frame. A receipt that
 * already holds the forced mode keeps its credit, as on master. */
enum class FinishedFrames { Continue, OtherRecord, RowPhaseUnknown };
inline FinishedFrames finishedFrames( bool foundByThisExport, bool merged, bool automaticPattern, bool recordMatches )
{
    if( !recordMatches ) return FinishedFrames::OtherRecord;
    if( foundByThisExport && merged && automaticPattern ) return FinishedFrames::RowPhaseUnknown;
    return FinishedFrames::Continue;
}

/* AUTO-DISO-PIXEL-RESCUE-1: whether an export writes <clip>.wav. The sound is written before the first frame, so finished frames have theirs, and
 * it is cut to the range of the attempt: a resume that writes finished frames again (RowPhaseUnknown) leaves the sound alone, as a resume that
 * continues them does. Without this a --resume --max-frames 1 cut the sound of a finished export to one frame. */
inline bool writesAudio( bool fromTheFirstFrame, bool finishedFramesWrittenAgain )
{
    return fromTheFirstFrame && !finishedFramesWrittenAgain;
}

/* r17 (adversary 25011b28 A1): whether a levels record may vouch for frames written while the DNG properties file had the
 * digest dngPropertiesAtPublish ("" when absent). The writer re-reads that file for EVERY frame (dng_fill_header), so no
 * digest taken around the export proves which levels each frame got: a change restored before the endpoint digest, or a
 * stop before it, left a record over mixed frames. Only a folder written with no properties file present is vouched for;
 * with one present (or unreadable) no record is published, and a --resume rewrites the range. */
inline bool levelsRecordMayVouch( const std::string &dngPropertiesAtPublish )
{
    return dngPropertiesAtPublish.empty();
}

/* r17 (adversary 25011b28 A2): what withdrawing the levels record achieved. recordGone: the record no longer exists after
 * the removal; firstFrameGone: the first frame of the requested range no longer exists after its removal (tried only when
 * the record stayed: a later --resume then finds the cut-in frame missing, credits nothing and rewrites every frame of the
 * range). A record that stayed with its first frame is Held, and the caller says so instead of claiming a withdrawal. */
enum class RecordWithdrawal { Withdrawn, FirstFrameRemoved, Held };
inline RecordWithdrawal levelsRecordWithdrawal( bool recordGone, bool firstFrameGone )
{
    if( recordGone ) return RecordWithdrawal::Withdrawn;
    return firstFrameGone ? RecordWithdrawal::FirstFrameRemoved : RecordWithdrawal::Held;
}

/* r17 (adversary 25011b28 A6): the leaf of the clip folder lock beside the folder whose leaf is folderLeafUtf8. A leaf that
 * would pass 255 bytes (NAME_MAX on POSIX; NTFS counts UTF-16 units, never more than UTF-8 bytes) keeps a prefix cut at a
 * UTF-8 character boundary plus "~" and a 128-bit digest of the WHOLE leaf, so every path to one folder takes one lock
 * and two long leaves that share the prefix take two.
 * r17b (adversary 9d33bd0c A3): any leaf containing "~" or ending with ".rawlevels.lock" is also hashed so a short stem
 * cannot collide with a shortened long stem's "<prefix>~<digest>.rawlevels.lock". */
inline std::string clipFolderLockLeaf( const std::string &folderLeafUtf8 )
{
    static const std::string suffix = ".rawlevels.lock";
    const bool plain = folderLeafUtf8.size() + suffix.size() <= 255
                    && folderLeafUtf8.find( '~' ) == std::string::npos
                    && ( folderLeafUtf8.size() < suffix.size()
                         || folderLeafUtf8.compare( folderLeafUtf8.size() - suffix.size(), suffix.size(), suffix ) != 0 );
    if( plain ) return folderLeafUtf8 + suffix;
    uint64_t h1 = 14695981039346656037ull;
    uint64_t h2 = 0x9e3779b97f4a7c15ull;
    for( const char c : folderLeafUtf8 )
    {
        const unsigned char b = static_cast<unsigned char>( c );
        h1 ^= b;
        h1 *= 1099511628211ull;
        h2 ^= static_cast<uint64_t>( b ) + 0x9e3779b97f4a7c15ull + ( h2 << 6 ) + ( h2 >> 2 );
        h2 *= 0xbf58476d1ce4e5b9ull;
    }
    h1 ^= static_cast<uint64_t>( folderLeafUtf8.size() );
    h2 ^= static_cast<uint64_t>( folderLeafUtf8.size() ) * 0x94d049bb133111ebull;
    static const char hex[] = "0123456789abcdef";
    std::string digest( 32, '0' );
    for( int i = 15; i >= 0; --i, h1 >>= 4 ) digest[static_cast<size_t>( i )] = hex[h1 & 0xF];
    for( int i = 31; i >= 16; --i, h2 >>= 4 ) digest[static_cast<size_t>( i )] = hex[h2 & 0xF];
    size_t keep = 255 - suffix.size() - 1 - digest.size();
    if( keep >= folderLeafUtf8.size() ) keep = folderLeafUtf8.size();
    else while( keep > 0 && ( static_cast<unsigned char>( folderLeafUtf8[keep] ) & 0xC0 ) == 0x80 ) --keep;
    return folderLeafUtf8.substr( 0, keep ) + "~" + digest + suffix;
}

} // namespace batch_resume

#endif // BATCHRESUME_H
