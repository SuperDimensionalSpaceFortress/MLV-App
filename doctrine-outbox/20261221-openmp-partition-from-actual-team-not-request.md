---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/openmp-partition-from-actual-team-not-request
rule: A hand-partitioned OpenMP loop must compute its chunk size inside the parallel region from omp_get_num_threads(), never outside it from the thread count that was requested.
mechanism: A num_threads request and an if() clause are only requests: the runtime serializes the region under the if() threshold, OMP_THREAD_LIMIT caps it, and a nested region with max-active-levels 1 runs on one thread. A chunk computed from the request then covers only the first slice and silently leaves the suffix of the output unwritten, while every full-team run still passes.
check: Test the production code with a destination pre-filled by the complement of the expected bytes, an independent scalar oracle and guard bands, and read the actual team through a test-only seam. Cover a size just under the threshold, an odd vector tail, an OMP_THREAD_LIMIT child process (the limit is read once at startup) and a nested omp single child.
supersedes: none
evidence: measured
