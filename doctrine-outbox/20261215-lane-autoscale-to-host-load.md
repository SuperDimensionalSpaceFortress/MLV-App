---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/lane-autoscale-to-host-load
rule: OWNER ORDER 2026-12-03, every project and machine: producer lanes autoscale to measured host load, about 90% CPU and 90% RAM, CPU first. No fixed producer number is design; a hand-set cap is a dated, sourced override. The dispatch quota never throttles below the autoscaled cap. Tooling lanes get their own pool and keep their review keys. Each project keeps its admission gates.
mechanism: MLV-App 2026-12-03, 32 logical cores; CPU avg / max over an untimed short sample, RAM a point reading. At cap 8, 7 live (00:28Z): CPU 37% avg / 42% max, RAM 51%. The cap went 8 to 16 by hand (hub-autopilot/producer-cap.json); quota min(F,2) held the 00:54:56Z tick to 2 fills, so it became min(F,6) at 01:12Z (01:11Z, 7/16 live: CPU 55% avg / 63% max, RAM 50%). The controller, LANE-AUTOSCALE-TO-HOST-LOAD-1, has NOT landed (parked 2026-12-04T17:02:06Z, ten findings open); cap 16 stayed.
check: Trend over samples, not launch counts. Sample every 5 min and after each dispatch tick; quote each with UTC: CPU and RAM as 5-min averages, producers live plus reserved, the cap, ready producer cards (deps met, not parked, no gate refusing them: usage hold, FleetQuiet, disk floor, memory preflight, build slot). Fail when (a) two post-tick samples in a row show live+reserved under the cap and a ready card; (b) every sample for 15 min shows CPU and RAM under 85% and a ready card, and none a raise; (c) every sample for 15 min shows CPU or RAM over 95% and none a cut, the cap above its floor. A raise or cut counts only as a receipt of this host's controller that the next sample's cap shows; a hand change does not. Tooling lanes are not in live: quote their own cap, the review keys on each tooling merge, and each launch's gate receipt.
supersedes: none
evidence: measured
