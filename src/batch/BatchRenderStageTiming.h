#ifndef MLVAPP_BATCH_RENDER_STAGE_TIMING_H
#define MLVAPP_BATCH_RENDER_STAGE_TIMING_H

/* EXPORT-RENDER-PIPE-TIMING-1: the rendered (ProRes) batch export's stage notes, under the EXISTING
 * MLVAPP_STAGE_TIMING sink (src/debug/StageTiming.h). mlv_stage_timing_note() writes the thread-local
 * snapshot before it checks the enabled flag, so this helper reads the flag ONCE (BatchRunner declares
 * one before the frame loop) and, when timing is off, reads no clock and notes nothing: an untimed export
 * pays one cached flag test per stage. Header-only so tests/pipeline/test_batch_render_stage_timing.cpp
 * exercises the same code BatchRunner.cpp runs. */

#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#endif

#include "../debug/StageTiming.h"

struct BatchRenderStageTiming
{
    const bool on;

    BatchRenderStageTiming() : on( mlv_stage_timing_enabled() != 0 ) {}

    /* The clock, read only when timing is on (0.0 otherwise, never passed to a note). */
    double start() const
    {
        return on ? mlv_stage_timing_now() : 0.0;
    }

    void note( const char *stage, uint64_t frameIndex, double startTime ) const
    {
        if( !on ) return;
        mlv_stage_timing_note( stage, frameIndex, startTime );
    }

    /* EXPORT-PIPELINE-OVERLAP-PROFILE-1: what the encoder queue limit did, one line per published clip. `counters` is an
     * export_process::QueueCounters (a template, so this header needs no Qt). The line does not carry the stage tag:
     * the evidence reader reads every line that does as a stage record, and this is not a stage. Only a log that is a file
     * gets it: a pipe that nobody reads would hold the finished export for ever. */
    template<class Counters>
    void pipeSummary( const Counters &counters ) const
    {
        if( !on ) return;
        FILE *stream = mlv_stage_timing_stream();
        if( !isFile( stream ) ) return;
        fprintf( stream,
                 "[mlv-export-pipe] frames=%llu frames_waited=%llu waited_ms=%.3f pipe_empty_frames=%llu"
                 " peak_queued_bytes=%lld limit_bytes=%lld\n",
                 static_cast<unsigned long long>( counters.frames ),
                 static_cast<unsigned long long>( counters.framesWaited ),
                 counters.waitedMs,
                 static_cast<unsigned long long>( counters.pipeEmptyFrames ),
                 static_cast<long long>( counters.peakQueuedBytes ),
                 static_cast<long long>( counters.limitBytes ) );
        fflush( stream );
    }

private:
    static bool isFile( FILE *stream )
    {
#ifdef _WIN32
        const int fd = _fileno( stream ); /* below 0 for the stderr of a program without a console */
        struct __stat64 info;
        return fd >= 0 && _fstat64( fd, &info ) == 0 && ( info.st_mode & _S_IFMT ) == _S_IFREG;
#else
        struct stat info;
        return fstat( fileno( stream ), &info ) == 0 && S_ISREG( info.st_mode );
#endif
    }
};

#endif
