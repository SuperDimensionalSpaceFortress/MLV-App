/* THUMBNAIL-RAW-REUSE-1: may the frame the llrawproc run that just finished on this thread left be kept for a later
 * render with the same key (mlvAnalysisFrameReuseBeginForCurrentThread, video_mlv.h)? Included by video_mlv.c only. It
 * is not in that file because its one direct read of the run's dual-ISO outcome belongs to the stage-timing note. */
#ifndef MLV_ANALYSIS_FRAME_REUSE_RULE_H
#define MLV_ANALYSIS_FRAME_REUSE_RULE_H

#include <pthread.h>

#include "macros.h"
#include "llrawproc/llrawproc.h"

/* noted_levels: the run recorded its output levels, which a run with fix_raw on does unless it gave up. Not kept:
 * - the stripe correction and the pixel maps: state the key does not hold (a one-shot request, a map built from this
 *   frame);
 * - the dark frame, pattern noise and chroma smooth: a stage that could not load its file or get its memory leaves the
 *   pixels alone and says nothing, and the next run would try again (the thumbnail job turns the last two off);
 * - a dual-ISO recon that was not applied, for the same reason;
 * - a CinemaDNG folder: every decode opens the frame's file anew, so the key cannot vouch for the bytes. */
static inline int mlv_analysis_reuse_run_is_repeatable(mlvObject_t * video, int noted_levels)
{
    if (!video->llrawproc || isDngFolderLoaded(video)) return 0;
    pthread_mutex_lock(&video->llrawproc_mutex);
    const llrawprocObject_t * raw = video->llrawproc;
    const int fix_raw = raw->fix_raw;
    const int unkept_fixes = raw->vertical_stripes || raw->focus_pixels || raw->bad_pixels || raw->dark_frame
        || raw->pattern_noise || raw->chroma_smooth;
    pthread_mutex_unlock(&video->llrawproc_mutex);
    if (!fix_raw) return 1;
    return !unkept_fixes && noted_levels && llrpGetLastDualIsoOutcome() != LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED;
}

#endif
