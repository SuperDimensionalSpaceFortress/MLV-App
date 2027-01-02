---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03, every project and machine: producer lanes autoscale to measured host load, about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project keeps its admission gates.
mechanism: MLV-App 2026-12-03, 32 logical cores; CPU avg / max over an untimed short sample, RAM a point reading. At cap 8, 7 live (00:28Z): CPU 37% avg / 42% max, RAM 51%. The cap went 8 to 16 by hand (hub-autopilot/producer-cap.json); quota min(F,2) held the 00:54:56Z tick to 2 fills, so it became min(F,6) at 01:12Z (01:11Z, 7/16 live: CPU 55% avg / 63% max, RAM 50%). The controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed (parked 2026-12-04T17:02:06Z, ten findings open: A3,A4,A5,A7,A8,A9,A14,A15,A16,A17); cap 16 stayed.
check: The reference is the controller order (summarized, not specified here), LANE-AUTOSCALE-TO-HOST-LOAD-1 as queued 2026-12-03T01:31:01Z (each beat, raise the cap by 1-2 while CPU and RAM are under 85% and work is queued; cut it when either is over 95% for 2 beats; floor 2, hard ceiling). A project's controller conforms when its own receipts show, beat by beat, that it follows that rule. That is not all of the rule; its quota, tooling-pool, review-key and gate clauses have no check here. A hand-set cap is an override, not conformance; MLV-App does not conform yet. Out of scope, open follow-ups (this card's r2 review ids): A1,A7 cap held at its ceiling; A2 demand that fits the free slots; A3,A5 window average vs per-beat reading; A4 quota-shape underfill; A6 shared-host attribution.
supersedes: none
evidence: measured
