---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/retention-cleanup-outlives-the-writer
rule: Apply the fleet purge standard (specs/data-purge-and-retention-standard.md) to every copy a workflow creates. Before enabling a writer, name its owner, exact location, retention window, space budget and an automatic cleanup trigger that still runs when the writer's process is gone. Include job inputs, partial transfers, retries and recovery copies. Give required evidence a preservation rule.
mechanism: Review of the superseded card found two gaps. Cleanup that runs only at the end of the writer's own process never runs if that process is killed, so its partial file stays. A writer that reaches its budget while every file is protected can stall, and nobody is told.
check: In a disposable inbox, mix expired and recent inputs with leased, unprocessed and protected files. Kill a writer mid-transfer and confirm cleanup still triggers. Preview exact paths and sizes, require terminal job evidence, recheck identity and leases immediately before removal, and verify required archives by hash. Replace one candidate after preview and simulate an unreadable queue and a failed copy; preserve uncertain files. Confirm a clean run removes only eligible inputs, records reclaimed bytes and remaining capacity, and reclaims zero on repetition. Defer new writes that would breach the space budget or the free-space floor, and alert the next responsible agent.
supersedes: mlv-app/retention-for-every-writer (its cleanup trigger and its deferral at the floor only)
evidence: reported
