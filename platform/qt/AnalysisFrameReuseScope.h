/*!
 * \file AnalysisFrameReuseScope.h
 * \brief THUMBNAIL-RAW-REUSE-1: for as long as this guard lives, the calling thread's renders of one private clip share
 *        one finished RAW-stage frame (mlvAnalysisFrameReuseBeginForCurrentThread, src/mlv/video_mlv.h).
 */

#ifndef ANALYSISFRAMEREUSESCOPE_H
#define ANALYSISFRAMEREUSESCOPE_H

#include <cstdint>

#include "../src/mlv/video_mlv.h"

class AnalysisFrameReuseScope
{
public:
    /*! One 16-bit RAW frame of 32 megapixels; a larger frame is simply not kept. */
    static constexpr uint64_t kDefaultMaxBytes = 64ull * 1024ull * 1024ull;

    explicit AnalysisFrameReuseScope(mlvObject_t *video, uint64_t maxBytes = kDefaultMaxBytes)
    {
        mlvAnalysisFrameReuseBeginForCurrentThread(video, maxBytes);
    }

    ~AnalysisFrameReuseScope()
    {
        mlvAnalysisFrameReuseEndForCurrentThread();
    }

    AnalysisFrameReuseScope(const AnalysisFrameReuseScope &) = delete;
    AnalysisFrameReuseScope &operator=(const AnalysisFrameReuseScope &) = delete;
};

#endif // ANALYSISFRAMEREUSESCOPE_H
