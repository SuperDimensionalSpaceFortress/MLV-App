---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: once a round's outcome line is final (not the start placeholder), only its own lane process (dispatcher, agent child, hook) counts as alive. A helper naming the round's run folder (detached build, test worker, slot waiter) never holds the successor: arm it on the next beat and name each helper (kind, pid) in its prompt so it waits on the helper's done marker. Log every liveness skip once per round with the holder's kind and pid. While line 1 is the placeholder, any namer still holds.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it had queued kept running about 19 min with the round's folder on its command line. The arming beat treated ANY live process naming the newest round's folder as "still running", skipped before reading the outcome line, and logged nothing. An owner P1 successor waited about 20 min; a second very likely hit the same gap (about 17 min). Family on the bus: MLV-App 2026-09-09 "a liveness probe matches itself" and the 2026-09-21 V02H entry. New here: a helper outliving its owner holds the successor, and the skip is silent. Three sibling sites in the same reconciler are queued as their own card. Price: a process-kind check per match, one log line per held round.
check: leave a round with a final PARTIAL line and only a helper naming its folder, then run one arming beat: it must arm the successor and name the helper in the prompt. A beat that arms and logs nothing falsifies adoption; with the lane process alive it must hold and log one line. No regression test yet; the guard is the fix card.
supersedes: none
evidence: measured
