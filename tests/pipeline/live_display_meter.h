#ifndef MLV_APP_LIVE_DISPLAY_METER_H
#define MLV_APP_LIVE_DISPLAY_METER_H

/* BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1: the reference for ReceiptApplier::lookAssistDisplayMeter. The same frames,
 * levels, settings and aggregate, but rendered through the LIVE llrawproc entry instead of the isolated one. False when a
 * frame does not render, or when `mergedOnly` is set and its dual ISO reconstruction did not run. */

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/llrawproc.h"

#include <cstddef>
#include <cstring>
#include <vector>

inline bool liveDisplayMeter(mlvObject_t *video, int downscale, bool mergedOnly, lookassist::LookAssistStats *out)
{
    processingObject_t *clone = processingCloneForAnalysis(video->processing);
    if( !clone ) return false;
    mlv_processed_thumbnail_settings_t settings;
    std::memset(&settings, 0, sizeof settings);
    settings.flags = MLV_PROCESSED_THUMBNAIL_APPLY_EXPOSURE | MLV_PROCESSED_THUMBNAIL_APPLY_SIMPLE_CONTRAST
                   | MLV_PROCESSED_THUMBNAIL_APPLY_SHADOWS | MLV_PROCESSED_THUMBNAIL_APPLY_HIGHLIGHTS
                   | MLV_PROCESSED_THUMBNAIL_APPLY_VIBRANCE | MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS;
    const int width = video->RAWI.xRes / downscale;
    const int height = video->RAWI.yRes / downscale;
    const int last = static_cast<int>(getMlvFrames(video)) - 1;
    std::vector<unsigned char> thumb(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3u);
    lookassist::LookAssistStats rendered[3];
    int count = 0;
    bool ok = true;
    for( const double share : { 0.15, 0.5, 0.85 } )
    {
        llrpResetLastRunTimingForCurrentThread();
        ok = ok && get_area_average_downscale_thumnail_with_processing(video, static_cast<int>(share * last), downscale, 1,
                                                                       clone, &settings, thumb.data()) == 1
                && ( !mergedOnly || llrpGetLastDualIsoOutcome() == LLRP_DUAL_ISO_OUTCOME_APPLIED );
        rendered[count++] = lookassist::analyzeLookAssistThumbnail(thumb.data(), width, height);
    }
    processingFreeClone(clone);
    *out = lookassist::lookAssistDisplayMeterAggregate(rendered, count);
    return ok;
}

#endif
