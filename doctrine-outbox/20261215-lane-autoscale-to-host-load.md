---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03, for every project and machine: producer lanes autoscale to measured host load, targeting about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The per-tick dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project keeps its own admission gates (memory preflight, build slots).
mechanism: MLV-App 2026-12-03, 32 logical cores; CPU is avg / max over an untimed short sample, RAM a point reading: at cap 8 (7 live, 00:28Z) CPU 37% avg / 42% max, RAM 51%. The cap went 8 to 16 by hand (hub-autopilot/producer-cap.json); quota min(F,2) held the 00:54:56Z tick to 2 fills (slots 10/16), so it became min(F,6) at 01:12Z (01:11Z, 7/16 live: CPU 55% avg / 63% max, RAM 50%). The automatic controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed: parked 2026-12-04T17:02:06Z, ten adversary findings open; cap 16 stayed.
check: Trend, not per-tick counts. Sample CPU (avg over 1+ min) and RAM used at least every 5 min. Per 30-minute window quote with UTC: cores, CPU avg and max and RAM max over its samples, producers live (start, peak), effective cap (start, end) and any raise receipt. A window is spare when every sample is under 80% CPU and 80% RAM and a ready producer card (deps met, not parked) is queued at each. Two spare windows in a row fail when, by the second's end, the cap has not risen above its value at the first's start (if live reached the cap in the first) or live has not exceeded its count at the first's start (if not). Exempt a pair in which a gate logged a producer-dispatch hold: usage hold, disk floor, memory preflight, build slot, or a reservation held by another dispatcher.
supersedes: none
evidence: measured
