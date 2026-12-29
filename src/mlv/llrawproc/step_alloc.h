#ifndef _step_alloc_h
#define _step_alloc_h

#include <stddef.h>

/* LOOK-ASSIST-SAMPLER-FINISH-TIME-1: memory that a raw correction or the Dual ISO reconstruction can fail to get without telling
 * its caller: the step is then left out, or takes another way. These calls note such a failure for the calling thread, so that
 * the picture of that run is not kept for another reader (llrpGetLastRunResultForCurrentThread). Call them on the thread of the
 * run, never inside a parallel region. Defined in dualiso.c, which every program with one of the callers has. */
void * llrp_step_malloc(size_t bytes);
void * llrp_step_calloc(size_t count, size_t size);
void * llrp_step_realloc(void * memory, size_t bytes);

/* The same note for a pixel map file that is there and could not be opened or read to its end. */
void llrp_step_note_failure(void);

/* 1 when a call above failed, or noted a failure, on this thread since the last clear. Each run clears it when it starts. */
int llrp_step_allocation_failed(void);
void llrp_step_allocation_clear(void);

/* Test only, for this thread: the nth call from now fails (0: none does). Returns how many calls there were since the last use. */
int llrp_step_allocation_fail_nth_for_testing(int nth);

#endif
