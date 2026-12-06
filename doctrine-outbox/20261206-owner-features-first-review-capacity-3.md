---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-capacity-goes-to-the-users-features-first-3
rule: an autonomous factory allocates review keys and producer slots by what the user asked for, not by queue order or what is easiest to key. A user-requested feature change that is green and unreviewed outranks every factory, tooling or hygiene change: its keys, successor rounds and merge enqueue take the first free capacity, and no tooling card is dispatched while one sits green and unkeyed. The dispatcher enforces this with a typed refusal; a ruling later ticks must remember is not enough. Alarm on unkeyed age of a user-feature PR, green or not.
mechanism: the owner approved a standing order putting their feature PRs first. Within a day unattended ticks keyed 24+ tooling patch sets while the owner's top feature PR (in-app batch export) went three days without a key round (its CI was red or pending for part of that time, so a green-and-unkeyed clock would have missed part of the wait; unkeyed age of a user-feature PR is the signal). The order lived in the ledger as prose the ticks never re-read when choosing what to key. Separately, a default-branch CI change (part count 3 -> 5) made PR heads with a three-seed weights file fail with "seeds=3 parts=5" (PRs 999 and 1016 are named instances), which looked like many independent reds; a head whose only red is that needs a merge-default-branch round, not a fix round. The user saw no requested features while the factory looked busy.
check: with a user-feature PR green + CLEAN + unkeyed and a tooling card queued, one dispatch tick must key the feature first and refuse the tooling dispatch with a typed reason. Report user-feature vs factory landings per day.
supersedes: mlv-app/review-capacity-goes-to-the-users-features-first-2
evidence: measured
