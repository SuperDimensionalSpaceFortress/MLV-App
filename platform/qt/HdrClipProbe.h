#ifndef HDRCLIPPROBE_H
#define HDRCLIPPROBE_H

// GUI-HDR-PROBE-RENDER-STATUS-1: the "is this an HDR clip" question of the pipe export (MainWindow::startExportPipe),
// header-only so the pipeline suite runs it on real clips (tests/pipeline/test_hdr_clip_probe.cpp).

#include "../../src/mlv_include.h"

#include <cstdint>
#include <cstdlib>

namespace hdr_clip_probe
{

/* Compares two neighbouring pictures from the middle of the clip; an HDR clip alternates light and dark frames.
 * RenderLock has lock() and unlock(): the render thread in the app, a counting lock in the tests. */
template <typename RenderLock>
bool clipIsHdr( mlvObject_t *video, RenderLock &renderLock, int threads )
{
    bool isHdrClip = false;
    if( getMlvFrames( video ) >= 2 )
    {
        //Buffer
        uint32_t frameSize = getMlvWidth( video ) * getMlvHeight( video ) * 3;
        uint16_t * imgBuffer;
        imgBuffer = ( uint16_t* )malloc( frameSize * sizeof( uint16_t ) );

        //Take 2 pics from the middle of the clip
        uint8_t frameNum = getMlvFrames( video ) / 2 - 1;

        //Get 1st picture, and lock render thread... there can only be one!
        renderLock.lock();
        getMlvProcessedFrame16( video, frameNum, imgBuffer, threads );
        renderLock.unlock();
        double average1 = 0;
        for( uint32_t i = 0; i < frameSize; i++ ) average1 += imgBuffer[i];

        //Get 2nd picture, and lock render thread... there can only be one!
        renderLock.lock();
        getMlvProcessedFrame16( video, frameNum+1, imgBuffer, threads );
        renderLock.unlock();
        double average2 = 0;
        for( uint32_t i = 0; i < frameSize; i++ ) average2 += imgBuffer[i];

        //Compare pictures
        if( average2 == 0 ) average2 = 1;
        double quot = average1 / average2;
        if( quot > 1.3 || quot < 0.7 ) isHdrClip = true;

        free( imgBuffer );
    }
    return isHdrClip;
}

} // namespace hdr_clip_probe

#endif // HDRCLIPPROBE_H
