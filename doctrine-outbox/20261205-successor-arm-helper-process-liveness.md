---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process whose command line names a round's run folder is not that round. Read the outcome line before any liveness test. Once it is final (not the start placeholder), only the round's own lane process holds its successor or its card, decided by process identity (the dispatcher's recorded pid and its children), never by a name match. Helpers (build, test worker, slot waiter) are named in the successor prompt with kind and pid so it waits for them. Every liveness skip leaves a log line naming its holder.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran about 19 min more with the folder on its command line. The arming beat took any live process naming the folder as "still running", skipped before reading the outcome line, and logged nothing. An owner P1 successor waited about 20 min; a second very likely hit the same gap (about 17 min). Family on the bus: MLV-App 2026-09-09 "a liveness probe matches itself" and the 2026-09-21 V02H entry. New: a helper outliving its owner holds the successor, silently. Adoption here is partial: the arming beat now reads the outcome line first, admits helpers and logs holds, but still finds the lane process by a command-line pattern, and the owner check still counts any namer; both are queued as their own card.
check: leave a round with a final PARTIAL line and only a helper naming its folder, then run one arming beat: it must arm the successor and name the helper (kind, pid). A beat that arms and logs nothing falsifies adoption. This board fails it today at the owner check (queued). The fix round's fixture suite is board-local and untracked, so the bus has no runnable test yet.
supersedes: none
evidence: measured
