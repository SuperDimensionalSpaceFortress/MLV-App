#ifndef MLV_ANALYSIS_IO_H
#define MLV_ANALYSIS_IO_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Private Look Assist work is cancellable between synchronous I/O calls, and
 * inside one large mlvAnalysisReadEnd: a thread with a budget reads in pieces
 * of at most 1 MiB and asks the budget between two pieces. After a stop at most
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
/* Whether this thread has a budget. Does not call it. */
int mlvAnalysisBudgeted(void);

/* How a read ended, or several steps that share one variable. The first end
 * that is not WHOLE is kept: a caller looks here to tell a stop from a short
 * read, and never asks the budget again for that. Start with WHOLE. */
typedef enum {
    MLV_IO_WHOLE = 0,
    MLV_IO_SHORT,   /* the file gave less than was asked for */
    MLV_IO_STOPPED  /* the budget ended it: says nothing about the file */
} mlvIoEnd_t;

/* Asks the budget once and keeps a stop in *end. After a kept end of either kind
 * it answers 1 without asking: no later step with the same *end is started, and
 * no stop is taken from the budget that the first end would hide. */
static inline int mlvAnalysisStop(mlvIoEnd_t *end)
{
    if (*end != MLV_IO_WHOLE) return 1;
    if (!mlvAnalysisStopped()) return 0;
    *end = MLV_IO_STOPPED;
    return 1;
}

/* fread under the budget; *end says how it ended. A stop before or between two
 * pieces returns 0. The budget is not asked after the last piece: a caller that
 * wants a stop to be seen before it uses the bytes asks by itself, and not every
 * caller does. */
static inline size_t mlvAnalysisReadEnd(void *dst, size_t size, size_t count, FILE *file, mlvIoEnd_t *end)
{
    const size_t piece = (size_t)1 << 20;
    if (mlvAnalysisStop(end)) return 0;
    size_t items;
    if (!mlvAnalysisBudgeted() || !size || count > (size_t)-1 / size || size * count <= piece)
        items = fread(dst, size, count, file);
    else
    {
        const size_t total = size * count;
        size_t done = 0;
        for (;;)
        {
            const size_t want = total - done < piece ? total - done : piece;
            const size_t got = fread((unsigned char *)dst + done, 1, want, file);
            done += got;
            if (got < want || done == total) break;
            if (mlvAnalysisStop(end)) return 0;
        }
        items = done / size;
    }
    if (items != count && *end == MLV_IO_WHOLE) *end = MLV_IO_SHORT;
    return items;
}

/* The same for a caller that treats every failed read alike. */
static inline size_t mlvAnalysisRead(void *dst, size_t size, size_t count, FILE *file)
{
    mlvIoEnd_t end = MLV_IO_WHOLE;
    return mlvAnalysisReadEnd(dst, size, count, file, &end);
}

#ifdef __cplusplus
}
#endif
#endif
