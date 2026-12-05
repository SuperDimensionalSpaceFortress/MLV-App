---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process naming a round's run folder is not that round. Read the outcome line before any liveness test. Once final (not the start placeholder), only the round's own lane process (dispatcher pid, children) holds its successor or card, never a name match. Name helpers (build, test) in the successor prompt with kind and pid. A hold is logged when its kind or outcome differs from the signature the beat read (best effort: a failed log write can drop a line; an unreadable state, a failed save or an overlapping beat can repeat one).
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran 19 min naming the folder. The beat counted any live process naming the folder as running before reading the outcome line, and logged nothing; a P1 successor waited 20 min. Adoption is partial: the beat reads the outcome first, admits helpers and logs a changed hold, but finds the lane process by command-line pattern and the live owner check counts any namer (queued).
check: in the board's lane-SUCCESSOR-ARM-IGNORES-LANE-HELPERS-1-r2 folder (untracked): pwsh -NoProfile -File Test-SuccessorArm.helpers.ps1 -LibDir libs-post -WorkRoot <dir> -OutFile <new> -GuardScript <dispatch-fix-round copy> -AddScriptDir <Add-PendingAction copies>; -WorkRoot must be ASCII and match nothing in SaLaneProcRe (successor-arm-lib.ps1:524; a match holds both helpers; fix owed, card=owed); exit = failures; without -GuardScript cases A, B, H1 fail on any library. H1 builds the eligible world itself (Build-A, New-Wt; helpers fast-suites pid 5101 and build-guard pid 5102; owner check stubbed free) and passes only if the successor is armed and its written prompt names both helpers; H3 and H5 cover lane holds. Not covered: a settle deferral (under 3 min) and the live owner check.
supersedes: none
evidence: measured
