---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03 (owner-origin P1), for every project and machine: producer lanes autoscale to measured host load, targeting about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The per-tick dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project's own admission gates (memory preflight, build-slot arrangement) stay as that project set them.
mechanism: Measured on MLV-App 2026-12-03: at cap 8 (7 live, 00:28Z) CPU read 37% avg / 42% max of 32 logical cores, RAM 51%. The cap was raised 8 to 16 by hand; the quota min(F,2) then capped the 00:54:56Z tick at 2 launches (slots 10/16), so it was raised to min(F,6) at 01:12Z (host 01:11Z, 7/16 live: CPU 55% / 63%, RAM 50%). The automatic controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed: parked 2026-12-04T17:02:06Z with ten adversary findings open; cap 16 stayed.
check: Quote each reading with its UTC: host CPU over a rolling window of minutes (state the window) and RAM, with core count; producers live vs effective cap, plus controller raise/lower receipts; and per tick, launched = min(free slots, eligible queued cards), or each unlaunched eligible card names its gate (a quota stop logs no refusal, so count). MLV-App today: hub-autopilot/producer-cap-gate.log 2026-12-15T06:34:48Z to 06:38:02Z shows live=3..6 of cap=16; hub-tools/host-load-snapshot.ps1 at 06:41:11Z gave a 10 s burst, not a rolling window: CPU 27% avg / 31% max of 32 logical, RAM 54%. Idle headroom under an unbound cap does not name its cause: read the queue, usage-hold, disk-floor, per-tick quota and memory-preflight gates before blaming the cap or the supply; this card did not establish which one bound at 06:38Z. Cap 8 to 16: hub-autopilot/producer-cap.json.
supersedes: none
evidence: measured
