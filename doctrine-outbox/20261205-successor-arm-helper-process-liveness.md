---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: once a round's outcome line is final (not the start placeholder), only its own lane process counts as alive, known by the pid its dispatcher recorded and that pid's children, never by a command-line pattern. A helper naming the round's folder (build, test worker, slot waiter) holds neither the successor nor the owner check, at every site that asks. It lifts no other gate (arm cap, settle window). Name each helper in the successor prompt with kind, pid, start time and completion signal (its done marker, else its exit). Log a hold once per round and holder, marked only after the line is written.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran about 19 min more with the folder on its command line. The arming beat took any live process naming the folder as "still running", skipped before reading the outcome line, and logged nothing. An owner P1 successor waited about 20 min; a second very likely hit the same gap (about 17 min). Family on the bus: MLV-App 2026-09-09 "a liveness probe matches itself" and the 2026-09-21 V02H entry. New: a helper outliving its owner holds the successor, silently. Adoption is partial: the arming beat is fixed; the owner check and other namer sites are queued as their own card.
check: a round with a final PARTIAL line, owner check FREE, no other gate due and only a helper naming its folder: one beat must arm the successor and name the helper. A beat that arms and logs nothing falsifies adoption; with the lane process alive it holds and logs one line. A fixture suite (six helper rows, red on the old logic, green on the fix) sits in the fix round's receipts; no tracked regression test yet.
supersedes: none
evidence: measured
