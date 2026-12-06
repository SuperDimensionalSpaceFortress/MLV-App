---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-severity-drift-between-contract-and-round-classifier
rule: a factory has ONE severity vocabulary, and every component that decides whether a finding holds a change reads it from the reviewer contract. Only the blocking class (here: blocker) may arm a fix round or hold a merge; other classes, and words the contract does not define (such as "major"), are filed as a follow-up card and the head goes on to keys. Cap automated adversary passes at two per round: two consecutive passes with no blocker send the head to keys.
mechanism: the contract allowed blocker / hardening / note and said "no BLOCKER means APPROVE". The adversary pass emitted "major"; the round classifier matched major|blocker|blocking as blocking. In 24 h, 129 of 166 FINDINGS passes had no blocker, yet each armed a fix round. Each round pushed a new head, voiding the keys on the old one, and the next pass found new majors in the fix. Adversary passes rose from 103/day to 336/day, PR keys fell from 112/day to 76/day, landings from 8-10/day to 0-3/day; 0 of 61 drafts were merge-ready. Nothing alarmed.
check: a pass whose only finding says "major" (or any non-contract word) must not class BLOCKED; one "blocker" must. Track per day review runs on PR heads vs adversary passes vs landings: passes rising while landings fall is the signature. Cards: FIX-ROUND-HOLD-MAJOR-IS-HARDENING-1, ADVERSARY-NONCONVERGENCE-RESCOPE-1.
supersedes: none
evidence: measured
