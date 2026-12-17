---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-capacity-goes-to-the-users-features-first-3
rule: an autonomous factory allocates review keys and producer slots by what the user asked for, not by queue order or what is easiest to key. A user-requested feature change that is green and unreviewed outranks every factory, tooling or hygiene change: its keys, successor rounds and merge enqueue take the first free capacity, and no tooling card is dispatched while one sits green and unkeyed. The dispatcher enforces this with a typed refusal, not a ruling later ticks must remember. Alarm on unkeyed age of a user-feature PR, green or not.
mechanism: the owner's standing order put their feature PRs first, yet unattended ticks keyed 24+ tooling patch sets while their top feature PR (in-app batch export) went three days without a key round (CI red or pending for part of it, so unkeyed age is the signal). The order lived in the ledger as prose the ticks never re-read. Separately, a default-branch CI change (part count 3 -> 5) made three-seed PR heads fail "seeds=3 parts=5" (PRs 999, 1016), like many independent reds. Only heads the protected-check router sends down the product route run that step (product == 'true'); a three-seed head touching only tools/provider_control/ (product=False) skips it and is outside this population.
check: with a user-feature PR green + CLEAN + unkeyed and a tooling card queued, one dispatch tick must key the feature first and refuse the tooling dispatch with a typed reason. A product-route head whose only red is seeds=3 parts=5 gets a merge-default-branch round, not a fix round; a provider-control-only head has no such red. Report user-feature vs factory landings per day.
supersedes: mlv-app/review-capacity-goes-to-the-users-features-first-2
evidence: measured
