---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03, for every project and machine: producer lanes autoscale to measured host load, targeting about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The per-tick dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project keeps its own admission gates (memory preflight, build slots).
mechanism: Measured on MLV-App 2026-12-03 (32 logical cores; short snapshots, not rolling windows, the 01:11Z window unlogged): at cap 8 (7 live, 00:28Z) CPU 37% avg / 42% max, RAM 51%. The cap went 8 to 16 by hand (hub-autopilot/producer-cap.json); the quota min(F,2) capped the 00:54:56Z tick at 2 fills (slots 10/16), so it became min(F,6) at 01:12Z (01:11Z, 7/16 live: CPU 55% / 63%, RAM 50%). The automatic controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed: parked 2026-12-04T17:02:06Z with ten adversary findings open; cap 16 stayed.
check: Quote each reading with its UTC: host CPU over a rolling window of minutes (state the window) and RAM, with core count; producers live vs effective cap, plus controller raise/lower receipts; and per tick, producer launches = min(free producer slots, eligible producer cards): design-only dispatches are not launches, and an eligible card left over while live is under the cap fails even when its label reads quota (a quota stop logs no refusal). MLV-App today: hub-autopilot/producer-cap-gate.log 2026-12-15T06:34:48Z to 06:38:02Z shows live=3..6 of cap=16; hub-tools/host-load-snapshot.ps1 at 06:41:11Z (10 s burst): CPU 27% avg / 31% max of 32 logical, RAM 54%. Idle headroom under an unbound cap does not name its cause: read the queue, usage-hold, disk-floor, quota and memory-preflight gates before blaming the cap; the 06:38Z cause is not established.
supersedes: none
evidence: measured
