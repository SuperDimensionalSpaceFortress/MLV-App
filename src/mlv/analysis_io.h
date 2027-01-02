#ifndef MLV_ANALYSIS_IO_H
#define MLV_ANALYSIS_IO_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Private Look Assist work is cancellable between synchronous I/O calls.
 * The callback is borrowed only by the calling thread, never by playback. */
typedef struct {
    int (*stop)(const void *);
    const void *context;
} mlvAnalysisBudget_t;

mlvAnalysisBudget_t mlvSwapAnalysisBudget(mlvAnalysisBudget_t next);
int mlvAnalysisStopped(void);
/* Raw decodes of the calling thread that ended in a C++ exception, counted since the thread began. */
unsigned long long mlvDecoderThrowsOfThisThread(void);

static inline size_t mlvAnalysisRead(void *dst, size_t size, size_t count, FILE *file)
{
    return mlvAnalysisStopped() ? 0 : fread(dst, size, count, file);
}

#ifdef __cplusplus
}
#endif
#endif
