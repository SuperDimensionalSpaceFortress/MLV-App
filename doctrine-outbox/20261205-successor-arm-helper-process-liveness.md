---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process naming a round's run folder is not that round. Let the outcome line pick which listed processes hold; the list is read first, so a just-exited lane can hold one beat. Once final (the outcome line is not blank and does not start PARTIAL in-progress, any case), only the round's own lane process (dispatcher pid, children) holds its successor or card, never a name match. Name helpers (build, test) in the successor prompt with kind and pid. A hold is logged when its kind or outcome differs from the signature the beat read; logging is best effort.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran 19 min naming the folder. The beat counted any live process naming the folder as running before reading the outcome line, and logged nothing; a P1 successor waited 20 min. Adoption is partial: the beat filters its process list by the outcome, admits helpers and logs a changed hold, but finds the lane process by command-line pattern and the live owner check counts any namer (queued).
check: pwsh -NoProfile -File tests/coordination/Test-SuccessorArm.helpers.ps1 -LibDir <copy of the board hub-autopilot dir (state stays in the copy; board scripts in sibling dirs still load)> -WorkRoot <dir> -OutFile <new> -GuardScript <dispatch-fix-round copy> -AddScriptDir <Add-PendingAction copies>; -WorkRoot must be ASCII and match nothing in SaLaneProcRe (successor-arm-lib.ps1:524; fix owed, card=owed); exit = failures; without -GuardScript cases A, B, H1 fail on any library. H1 builds the eligible world itself (helpers fast-suites and build-guard; owner check stubbed free) and passes only if the successor is armed and its written prompt names both helpers; H3 and H5 cover lane holds. Not covered: a settle deferral and the live owner check.
supersedes: none
evidence: measured
