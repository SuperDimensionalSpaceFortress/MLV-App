---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process whose command line names a round's run folder is not that round. Read the outcome line before any liveness test. Once it is final (not the start placeholder), only the round's own lane process holds its successor or card, by process identity (dispatcher pid and children), never a name match. Helpers (build, test worker) are named in the successor prompt with kind and pid. Every liveness skip logs its holder.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran about 19 min more with the folder on its command line. The arming beat took any live process naming the folder as "still running", skipped before reading the outcome line, and logged nothing; an owner P1 successor waited about 20 min (a second very likely hit the same gap, about 17 min). Bus family: 2026-09-09 "a liveness probe matches itself", 2026-09-21 V02H. New: a helper outliving its owner holds the successor, silently. Adoption is partial: the beat reads the outcome line first, admits helpers and logs holds, but finds the lane process by command-line pattern and the owner check still counts any namer (queued), so this board fails the check below today.
check: fixture = run folder, summary.md line 1 `PARTIAL x successor=<CARD>-r2` written 10+ min ago (past the 3-min settle), no pending action, owner check clean, usage not hold, one live helper (fast-suites -Worker) naming the folder. Run one arming beat. PASS = successor armed AND one log line naming the helper (kind, pid). Controls: add a live dispatcher pid, expect a hold line naming it; write summary.md 1 min ago, expect a settle deferral and no liveness line. Board run: pwsh -NoProfile -File Test-SuccessorArm.helpers.ps1 -LibDir <libs> -WorkRoot <dir> -OutFile <new file>, exit = failures (H1-H6; untracked, not on the bus).
supersedes: none
evidence: measured
