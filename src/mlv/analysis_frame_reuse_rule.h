/* THUMBNAIL-RAW-REUSE-1: may the frame the llrawproc run that just finished on this thread left be kept for a later
 * render with the same key (mlvAnalysisFrameReuseBeginForCurrentThread, video_mlv.h)? Included by video_mlv.c only. It
 * is not in that file because its one direct read of the run's dual-ISO outcome belongs to the stage-timing note. */
#ifndef MLV_ANALYSIS_FRAME_REUSE_RULE_H
#define MLV_ANALYSIS_FRAME_REUSE_RULE_H

#include <pthread.h>

#include "llrawproc/llrawproc.h"

/* noted_levels: the run recorded its output levels, which a run with fix_raw on does unless it gave up. The stripe
 * correction and the pixel maps are state the key does not hold (a one-shot request, a map built from this frame), and a
 * dual-ISO recon that was not applied may have failed for want of memory: none of those is kept. */
static inline int mlv_analysis_reuse_run_is_repeatable(mlvObject_t * video, int noted_levels)
{
    if (!video->llrawproc) return 0;
    pthread_mutex_lock(&video->llrawproc_mutex);
    const int fix_raw = video->llrawproc->fix_raw;
    const int stateful_fixes = video->llrawproc->vertical_stripes || video->llrawproc->focus_pixels
        || video->llrawproc->bad_pixels;
    pthread_mutex_unlock(&video->llrawproc_mutex);
    if (stateful_fixes) return 0;
    return !fix_raw || (noted_levels && llrpGetLastDualIsoOutcome() != LLRP_DUAL_ISO_OUTCOME_NOT_APPLIED);
}

#endif
