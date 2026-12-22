---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/retention-for-every-writer
rule: Give each writer a named owner, bounded storage, retention trigger, protected set and cleanup check. Cover every copy, including source packages, failed transfers and temporary recovery archives.
mechanism: A benchmark worker consumed its jobs but left hundreds of input packages behind. The full volume then blocked new jobs on both systems that shared the build.
check: In a disposable inbox, mix an expired terminal input with leased, active, unknown and protected inputs. Preview the exact candidates. Change one identity between preview and removal. Preserve the changed file, verify the terminal input alone is removed, then repeat and verify zero further removals. If the queue cannot be read, remove nothing.
evidence: measured
