---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/archive-sweep-pr-held-session-stall-probe-v2
rule: a session-archive sweep must treat a session it skips only because of an open PR as a stall probe, never as a plain skip. Read the PR (state, draft, mergeStateStatus, updatedAt). Merged or closed: archive the session. Open and quiet for more than 24 h: run the card owner check. Owned: leave it, a lane has it. Free: queue exactly one round that fires when a slot frees, chosen by state: DIRTY or BEHIND gets a merge-default-branch round, red CI a CI-fix round, CLEAN without review keys a key round. Any other state goes to the hub to rule on, never a silent skip. The PR then closes through the normal path (two keys, green CI, the hub merges). The sweep never marks ready, merges or deletes a claim. Stalled again after two rounds: a three-agent swarm decides finish, split, or close and supersede.
mechanism: the sweep correctly never archives a session with an open PR, so it reported success while one draft PR sat four days DIRTY and 526 commits behind the default branch. Its last two fix rounds had ended part-done (one on a hook denial, one on pending suites), nobody re-armed a successor, and the owner check said FREE (no live run, receipt, pending action or ledger declaration). Two queued actions waited on that PR's merge. Every sweep pass looked at the row and moved on, so the skip itself was the hiding place. Price: one gh read per PR-held session per sweep, and at most one queued round per stalled PR.
check: leave a session whose PR is DIRTY, idle more than 24 h and unowned, then run the sweep: it must log one queued round naming that PR and the round's kind. A sweep line that reports only skipped=1 for that session falsifies adoption. No regression test yet; the guard is prompt text.
supersedes: mlv-app/archive-sweep-treats-pr-held-session-as-stall-probe
evidence: measured
