---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/successor-arm-helper-naming-finished-round-is-not-the-round
rule: a live process naming a round's run folder is not that round. Read the outcome line before any liveness test. Once final (not the start placeholder), only the round's own lane process (dispatcher pid and children) holds its successor or card, never a name match. Name helpers (build, test worker) in the successor prompt with kind and pid. Every liveness skip logs its holder.
mechanism: a round ended PARTIAL naming its successor, but a detached rebuild it queued ran about 19 min more with the folder on its command line. The arming beat counted any live process naming the folder as "still running", skipped before reading the outcome line, and logged nothing; an owner P1 successor waited about 20 min (a second very likely hit the same gap). Adoption is partial: the beat reads the outcome line first, admits helpers and logs holds, but finds the lane process by command-line pattern and the live owner check still counts any namer (queued), so this board fails the live check today.
check: in the board's lane-SUCCESSOR-ARM-IGNORES-LANE-HELPERS-1-r2 folder (untracked; reference run fails=0): pwsh -NoProfile -File Test-SuccessorArm.helpers.ps1 -LibDir libs-post -WorkRoot <dir> -OutFile <new> -GuardScript <dispatch-fix-round copy> -AddScriptDir <Add-PendingAction copies>; without both, cases A, B, H1 fail on any library. Eligible fixture (H1): product card, open PR, clean worktree, completed launch receipt, summary.md `PARTIAL x successor=<CARD>-r2` aged 10 min to 24 h, no pending action, usage ok, owner check stubbed free, one live fast-suites -Worker naming the folder. PASS = successor armed AND a log line names the helper (kind, pid). Manual controls, not in H1-H6: that fixture with a 1-min-old summary and no dispatcher defers for settle with no liveness line; a live dispatcher pid logs a hold naming it.
supersedes: none
evidence: measured
