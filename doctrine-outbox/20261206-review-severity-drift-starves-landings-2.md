---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/review-severity-drift-between-contract-and-round-classifier-2
rule: a factory names the fields that decide whether a finding holds a change (severity, introduced, pass ordinal), reads them in one place, and credits an outcome to the component that classified it, not to a neighbour reading other records. A word the key contract lacks ("major") needs a ruling saying what it does. Passes, armed fix rounds and pushed heads are three counts.
mechanism: the key contract defines blocker / hardening / note; adversary passes also emit "major". The pass's own classifier (Split-AdversaryFindingsByRisk) keeps every finding on pass 1 and, from pass 2, blocks one with introduced=true unless its severity is minor, note or hardening (ADVERSARY-INTRODUCED-MAJOR-BLOCKS-1). Dot's record reader (Read-DotLabelLine) is another component: its major|blocker|blocking match only delays a Dot-triggered fix round and never classed an adversary pass. Census, 24 h to 2026-12-06T06:46Z: 238 passes = 167 FINDINGS (38 with a blocker, 129 major-only) + 32 CLEAN + 39 ERROR; of the 129, 7 were pass 1 and 122 pass 2+ with every finding introduced=true. Passes are not rounds: PR 970 r13 ran 3 passes (12-14; 13 and 14 major-only), armed 1 continuation, pushed 0 heads. Fleet-wide armed rounds and pushes are not counted here. UTC days 11-30..12-05: passes 98 133 89 134 207 308, landings 8 15 9 4 3 2 (association only).
check: feed pass 2 one finding, severity=major introduced=false: it must class ADVISORY; introduced=true must block; a Dot line "A1 major" must only delay a Dot-triggered round. Chart per UTC day, separate columns: passes, armed fix rounds, pushed heads, landings. Cards: FIX-ROUND-HOLD-MAJOR-IS-HARDENING-1, ADVERSARY-NONCONVERGENCE-RESCOPE-1.
supersedes: mlv-app/review-severity-drift-between-contract-and-round-classifier
evidence: measured
