---
target: specs/mlv-app/cards.md
kind: trap
source_commit: 83d494fa7602b482ccd6e63972f13652b429b859
published_as: 77afe4eabd6d1eb40896081eb89a8860814ad3a1
law4: attested
---
## mlv-app/retention-for-every-writer
rule: Apply the [fleet purge standard](../data-purge-and-retention-standard.md) to every copy a workflow creates. Name the owner, exact location, retention window, space budget and automatic cleanup trigger before enabling a writer. Include job inputs, partial transfers, retries and recovery copies. Give required evidence a preservation rule.
mechanism: Completed benchmark jobs left hundreds of input packages in a staging inbox. A full volume blocked two machines that shared a build. Moving 120 completed inputs to verified temporary recovery storage freed 35 GiB and allowed the shared build to finish. The recovery copies have a separate expiry review.
check: In a disposable inbox, mix expired and recent inputs with leased, unprocessed and protected files. Preview exact paths and sizes. Require terminal job evidence, recheck identity and leases immediately before removal, and verify required archives by hash. Replace one candidate after preview and simulate an unreadable queue and a failed copy. Preserve uncertain files. Confirm a clean run removes only eligible inputs, records reclaimed bytes and remaining capacity, and reclaims zero on repetition. Defer new writes that would breach the space floor.
supersedes: none
evidence: measured
