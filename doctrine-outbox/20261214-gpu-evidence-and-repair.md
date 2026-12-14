---
target: specs/mlv-app/cards.md
kind: trap
source_commit: 5860a75a684fcdc59c5ec5f1968b7155c999be4f
published_as: 6e322f5b9f87f12e4a8978e2dc69425142e59b51
law4: attested
---
## mlv-app/gpu-evidence-and-repair
rule: For changes to image arithmetic, routing, caches or frame scheduling, the hub should automatically schedule the affected hardware tests. Keep absent measurements open, retry skipped or busy work, and give reproduced failures an owner for regression, repair and independent retest before closure.
mechanism: A successful build can omit the test vector that selects the changed branch. Serial CPU and GPU replays can agree on order-dependent arithmetic. A trusted export can fall back to CPU, and fixed metadata can hide an ignored saved curve. Whole-job timing can conceal a faster kernel.
check: Require matching source and binary identities, actual mode and backend per frame, all expected cases and nonzero measurements. Exercise textured 1x full resolution with alias off and 2x2 smoothing for 20 identical repeats on real hardware. Check a clipped exposure ramp against an independent reference. For export, alternate CPU and accelerator runs, require zero CPU-arm attempts and every accelerator frame replaced, compare files and saved curve tags, then change a keyframe and compare resume with a clean export. Report analysis, reconstruction, compression and total time separately. Reject a deliberately missing case, ignored curve, changed output or fallback. Retain failing evidence and rerun the original checks on the repair.
supersedes: none
evidence: measured
