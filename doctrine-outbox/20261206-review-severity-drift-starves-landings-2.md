---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-severity-drift-between-contract-and-round-classifier-2
rule: a factory names the fields that decide whether a finding holds a change, and credits an outcome to the component that classified it, not to a neighbour reading other records. A word the key contract lacks ("major") needs a ruling saying what it does. Passes, armed rounds, pushed heads: three counts.
mechanism: the key contract defines blocker / hardening / note; adversary passes also emit "major". The pass parser (Get-AdversaryVerdict) first parks a finding that is minor, note, hardening or introduced=false as an advisory. The rest all stay on pass 1; from pass 2 Split-AdversaryFindingsByRisk blocks one with introduced=true (ADVERSARY-INTRODUCED-MAJOR-BLOCKS-1). Dot's record readers (Read-DotLabelLine and a copy in Measure-FactoryQualityLift) are other components: their major|blocker|blocking match on an open lettered line under a record's Blockers heading marks that Dot record BLOCKED (delaying a Dot-triggered fix round, feeding the quality-lift report) and never classed an adversary pass. 24 h to 2026-12-06T06:46Z: 238 pass receipts = 167 FINDINGS (38 with a blocker, 129 major-only) + 32 CLEAN + 39 ERROR; of the 129, 7 were pass 1 and 122 pass 2+ with introduced=true. Passes are not rounds: PR 970 r13 ran 3 passes (12-14; 13 and 14 major-only), armed 1 continuation, pushed 0 heads (fleet-wide arms, pushes: not counted).
check: feed pass 2 one finding, severity=major introduced=false: the pass is CLEAN; introduced=true must block; an open Dot line "A1 major" under its Blockers heading must mark only that Dot record BLOCKED. Chart per UTC day: passes, armed rounds, pushed heads, landings. Cards: FIX-ROUND-HOLD-MAJOR-IS-HARDENING-1, ADVERSARY-NONCONVERGENCE-RESCOPE-1.
supersedes: mlv-app/review-severity-drift-between-contract-and-round-classifier
evidence: measured
