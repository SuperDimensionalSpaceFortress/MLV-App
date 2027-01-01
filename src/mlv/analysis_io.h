#ifndef MLV_ANALYSIS_IO_H
#define MLV_ANALYSIS_IO_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Private Look Assist work is cancellable between synchronous I/O calls, and
 * inside one large mlvAnalysisRead: a thread with a budget reads in pieces of
 * at most 1 MiB and asks the budget between two pieces. After a stop at most
 * one piece is still waited for: the one under way, or the one whose ask came
 * just before the stop.
 * The callback is borrowed only by the calling thread, never by playback:
 * a thread without a budget reads with one fread. */
typedef struct {
    int (*stop)(const void *);
    const void *context;
} mlvAnalysisBudget_t;

mlvAnalysisBudget_t mlvSwapAnalysisBudget(mlvAnalysisBudget_t next);
int mlvAnalysisStopped(void);
/* What this thread's last mlvAnalysisStopped() returned. Does not call the
 * budget: after a failed read it tells a stop from a read error. */
int mlvAnalysisStopSeen(void);
/* Whether this thread has a budget. Does not call it. */
int mlvAnalysisBudgeted(void);

/* fread under the budget. A stop before or between two pieces returns 0; after
 * the last piece the budget is not asked, the caller does that. */
static inline size_t mlvAnalysisRead(void *dst, size_t size, size_t count, FILE *file)
{
    const size_t piece = (size_t)1 << 20;
    if (mlvAnalysisStopped()) return 0;
    if (!mlvAnalysisBudgeted() || !size || count > (size_t)-1 / size || size * count <= piece)
        return fread(dst, size, count, file);

    const size_t total = size * count;
    size_t done = 0;
    for (;;)
    {
        const size_t want = total - done < piece ? total - done : piece;
        const size_t got = fread((unsigned char *)dst + done, 1, want, file);
        done += got;
        if (got < want || done == total) return done / size;
        if (mlvAnalysisStopped()) return 0;
    }
}

#ifdef __cplusplus
}
#endif
#endif
