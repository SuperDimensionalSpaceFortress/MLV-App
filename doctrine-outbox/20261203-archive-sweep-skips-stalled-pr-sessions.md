---
target: TRAPS.md
kind: trap
source_commit: PENDING
law4: attested
---
### mlv-app, 2026-12-03 — a session-archive sweep that only skips a session holding an open PR hides a stalled PR for good: one draft sat four days DIRTY and 526 commits behind with no owner

**Prior art:** none found on the bus for a sweep that treats an open PR as a skip reason. TRAPS.md:77 records that session-archive calls need explicit approval; this entry is about what the sweep does with the rows it cannot archive.

**Trap:** an hourly sweep archives idle chat sessions and, correctly, never archives one with an open PR. After an account rotation the sweep found exactly one session left, skipped it for its open PR, and reported success. The PR behind it was a draft, mergeStateStatus DIRTY, 526 commits behind the default branch, quiet for four days. Its last two fix rounds had ended part-done on hook denials and nobody re-armed a successor; the owner check said FREE (no live run, receipt, pending action or ledger declaration). Two queued actions waited on that PR's merge. Every pass of the sweep looked at it and moved on.

**Rule:** a session skipped only because of its open PR is a stall probe, never a skip. The sweep reads the PR (state, draft, mergeStateStatus, updatedAt). Merged or closed: archive the session. Open and quiet for more than 24 h: run the card owner check. Owned: leave it, a lane has it. Free: queue exactly one round that fires when a slot frees, chosen by the state: DIRTY gets a merge-default-branch round, red CI a CI-fix round, CLEAN without review keys a key round. The PR then closes through the normal path (two keys, green CI, the hub merges). The sweep never marks ready, never merges, never deletes a claim. A PR that stalls again after two queued rounds goes to a three-agent swarm: finish, split, or close and supersede.

**Falsifier:** leave a session whose PR is DIRTY, idle more than 24 h and unowned, then run the sweep. It must log one queued round naming that PR and the round's kind. A sweep line that reports only "skipped=1" for it means this trap still applies.

**Guard:** board-local, untracked: the sweep prompt now ends with "apply the STALLED-PR RULE to every row skipped only for its open PR"; the rule text lives in the hub's resume pointer note. First instance acted on 2026-12-03 (a merge-default-branch round, fired 18 minutes after it was queued). The pending-action tool refused to queue the round until its prompt file existed (REFUSED_FIXROUND_NO_PROMPT), which is the intended order: write the brief first. No regression test yet.
