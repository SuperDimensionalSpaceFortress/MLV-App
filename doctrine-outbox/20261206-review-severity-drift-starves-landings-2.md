---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-severity-drift-between-contract-and-round-classifier-2
rule: a factory names the fields that decide whether a finding holds a change, and credits an outcome to the component that classified it, not to a neighbour. A word the key contract lacks ("major") needs a ruling that reaches the dispatch decision: a pass with no blocker-severity finding is hardening, so no fix round is armed, its majors are filed as one card and the head goes to keys. Cap automated adversary passes at two per round; two consecutive passes with no blocker send the head to keys. Passes, armed rounds, pushed heads: three counts.
mechanism: the key contract defines blocker / hardening / note; adversary passes also emit "major". Get-AdversaryVerdict parks minor, note, hardening and introduced=false findings; the rest stay on pass 1, and from pass 2 Split-AdversaryFindingsByRisk blocks introduced=true ones. Dot's readers (Read-DotLabelLine, Measure-FactoryQualityLift) are other components: a major|blocker|blocking line under a Dot record's Blockers heading marks that record BLOCKED, not an adversary pass. 24 h to 2026-12-06T06:46Z: 238 pass receipts = 167 FINDINGS (38 with a blocker, 129 major-only) + 32 CLEAN + 39 ERROR; the 129: 7 pass 1, 122 pass 2+. Passes are not rounds: PR 970 r13 had 3 passes, 1 armed continuation, 0 pushes.
check: the runner and the dispatch decision are separate outputs. A pass-2 finding severity=major introduced=false is CLEAN; with introduced=true the runner returns FINDINGS. Two consecutive such passes with zero blockers: file the majors as hardening, send the head to keys, arm no fix round, launch no third pass. One blocker still arms a round. A Dot line "A1 major" under Blockers marks only that Dot record BLOCKED. Cards: FIX-ROUND-HOLD-MAJOR-IS-HARDENING-1, ADVERSARY-NONCONVERGENCE-RESCOPE-1.
supersedes: mlv-app/review-severity-drift-between-contract-and-round-classifier
evidence: measured
