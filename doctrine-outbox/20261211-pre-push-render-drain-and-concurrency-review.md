---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/pre-push-render-drain-and-concurrency-review
rule: Any fast-path or cache hit that mutates live rendering or processing state must execute strictly after render/prep idle drain and timeout-abort checks; non-trivial UI or threading diffs require a pre-push concurrency/invariant review plus state-interleaving tests and full affected test suites before git push.
mechanism: Placing a Look Assist cache fast-path before drainRenderAndPrepBoundedNoPump allowed an in-flight render or prep worker to read or race with m_pProcessingObject while live settings were applied, passing isolated data-structure unit tests yet failing concurrency invariants under code review.
check: Inspect every cache or fast-path branch in UI/controller code to confirm live-state mutation occurs only after render-drain idle confirmation and timeout-abort gating, run an interleaving test simulating an in-flight render alongside the cache hit, and run all affected test targets before pushing.
supersedes: none
evidence: measured
