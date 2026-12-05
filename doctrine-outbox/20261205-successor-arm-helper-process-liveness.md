---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process naming a round's run folder is not that round. Read the outcome line before any liveness test. Once final (not the start placeholder), only the round's own lane process (dispatcher pid and children) holds its successor or card, never a name match. Name helpers (build, test worker) in the successor prompt with kind and pid. Every liveness skip logs its holder.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran about 19 min more with the folder on its command line. The arming beat counted any live process naming the folder as "still running", skipped before reading the outcome line, and logged nothing; an owner P1 successor waited about 20 min (a second very likely hit the same gap). Adoption is partial: the beat reads the outcome line first, admits helpers and logs holds, but finds the lane process by command-line pattern and the live owner check still counts any namer (queued), so this board fails the live check today.
check: in the board's lane-SUCCESSOR-ARM-IGNORES-LANE-HELPERS-1-r2 folder (untracked; reference run fails=0): pwsh -NoProfile -File Test-SuccessorArm.helpers.ps1 -LibDir libs-post -WorkRoot <dir> -OutFile <new> -GuardScript <dispatch-fix-round copy> -AddScriptDir <Add-PendingAction copies>; exit = failures; without -GuardScript cases A, B, H1 fail on any library. H1 builds the eligible world itself (Build-A, New-Wt: product PR, worktree, launch row, 10-min-old final PARTIAL, helpers fast-suites pid 5101 and build-guard pid 5102, owner check stubbed free) and passes only if the successor is armed and its written prompt names both helpers (kind, pid); H3 and H5 cover lane holds, one log line each. Not covered: a settle deferral (summary under 3 min) and the live owner check.
supersedes: none
evidence: measured
