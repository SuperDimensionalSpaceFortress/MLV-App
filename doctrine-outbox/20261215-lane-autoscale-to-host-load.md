---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03, for every project and machine: producer lanes autoscale to measured host load, targeting about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The per-tick dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project keeps its own admission gates (memory preflight, build slots).
mechanism: MLV-App 2026-12-03, 32 logical cores; CPU is avg / max over an untimed short sample, RAM a point reading: at cap 8 (7 live, 00:28Z) CPU 37% avg / 42% max, RAM 51%. The cap went 8 to 16 by hand (hub-autopilot/producer-cap.json); quota min(F,2) held the 00:54:56Z tick to 2 fills (slots 10/16), so it became min(F,6) at 01:12Z (01:11Z, 7/16 live: CPU 55% avg / 63% max, RAM 50%). The automatic controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed: parked 2026-12-04T17:02:06Z, ten adversary findings open; cap 16 stayed.
check: Trend, not per-tick counts. Sample at least every 5 min and just after each dispatch tick; quote each with UTC: CPU avg over the prior minute, RAM used, producers live plus reserved, effective cap, ready producer cards (deps met, not parked), gate holds; plus cores and every cap receipt. A 30-min window is spare when every sample is under 85% CPU and RAM and has a ready card. Two spare windows in a row fail if live+reserved never hit the cap in them, or hit it in the first and no controller receipt raised the cap by the second's end (a hand raise does not count). Two windows with CPU or RAM over 95% at every sample fail unless a receipt lowered the cap or it sat at its floor. Exempt a pair only by a gate (usage hold, FleetQuiet, disk floor, memory preflight, build slot) holding producers at its last sample: open hold, or refusal logged within 5 min.
supersedes: none
evidence: measured
