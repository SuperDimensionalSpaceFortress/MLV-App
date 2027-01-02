#ifndef DISPLAYPREVIEWCACHEPOLICY_H
#define DISPLAYPREVIEWCACHEPOLICY_H

// PROCESSED8-RENDER-OVERLAP-BYTES-RACE-1 r4: may a presented frame take part in MainWindow's display cache, that is, be
// replaced by an entry and be kept as one? One answer for the lookup and the store.
//
// rawFixEditedDuringRender: one of the receipt's four raw-fix flags changed while the frame was rendered, so nobody can tell
// whether its picture has the edit, and the caches of video_mlv.c did not keep it. It then has no signature of its own, and
// the display key falls back to the frame number, which an older picture of the frame can have too. Such a frame is shown
// and forgotten. Other frames without a signature (aggressive preview, the GPU texture and debayered16 routes) go on as
// before.
inline bool displayPreviewCacheTakesFrame( bool displayPreviewCachingAllowed,
                                           bool framePresentedByViewport,
                                           bool rawFixEditedDuringRender )
{
    return displayPreviewCachingAllowed && !framePresentedByViewport && !rawFixEditedDuringRender;
}

#endif // DISPLAYPREVIEWCACHEPOLICY_H
