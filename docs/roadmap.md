# MLV-App product roadmap

Rendered by `tools/coordination/render_roadmap.py` from the board's `card-queue.json`.
That file sits under `.claude-state/hub-autopilot/`,
gitignored, absent from hosted checkouts, so this is the only place a reviewer
without local state sees the open backlog. If they differ, `card-queue.json`
wins: re-render, do not edit by hand. The hub renders a copy to
`.claude-state/heartbeat/roadmap-live.md` every hour. When this file is
7 or more days old and its open cards, priorities or pre-table note words differ from the queue,
a drift detector may file a refresh card, or none if a row will not parse. `--check` is manual; no CI runs it.

Only rows with `kind` of `product` or `playback` are shown, plus owner asks
(`origin` = `owner`) of any kind. Hub-tooling, factory, hygiene and ci-flake cards are
tooling churn, not counted. Unclassified rows are not counted, even if
the card name says PLAYBACK, unless the owner asked.

generated_from: 2026-12-16T15:09:35Z

## Open product and playback cards

**macOS scope (owner ruling 2026-10-25T00:44:41Z).** Deferred: macOS feature, performance and GPU work (MAC-MINI-BUILD-HOST-1, CPU-SIMD-CLANG-X86-ENABLE-1, CPU-NEON-HOT-KERNELS-1, GPU-PORTABLE-BACKEND-RHI-1, GPU-METAL-BACKEND-1) until Windows CUDA and the portable GL/RHI path are solid. Not deferred: macOS compilation stays green (MAC-LINUX-BUILD-RESTORE-1, the compile canary, PR #671).

**CPU playback goal (provisional; the owner may change it).** M16-1457 s1, CPU backend, windowed, presents at the clip's native 59.940 fps on Bachelor, Look Assist ON. Milestone 1 (BACHELOR-1457-CPU-HEADROOM-BASELINE-1, 2026-11-27): windowed 24.9 fps = 0.42 of native, fullscreen 22.7 fps = 0.38; top stage debayer (two legs each; windowed 21.1-28.8). Each later CPU lever reports windowed and fullscreen presented fps, the ratio to native and the top stage, on counted quiet Bachelor legs against milestone 1. The baseline summary first gave 1.04 and 0.95 against 23.976; that divisor is wrong for this clip and is not used here.

| P | card | kind | state | queued since | order_chain |
|---|---|---|---|---|---|
| 1 | CPU-S1-FS-IDEA-SWEEP-1 | product | declared | 2026-11-15 | - |
| 1 | PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1 | product | pr-open | 2026-11-21 | - |
| 1 | CUDA-PROOF-PACKAGER-PATH-ALIAS-1 | product | pr-open | 2026-11-27 | - |
| 1 | LOOK-ASSIST-DYNAMIC-1 | product | declared | 2026-11-30 | - |
| 1 | APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 | product | pr-open | 2026-12-01 | - |
| 1 | HUB-HOSTS-ADD-PC-MINI3-1 | product | pr-open | 2026-12-02 | - |
| 1 | BUILD-SLOT-SCALE-TO-HOST-1 | product | running | 2026-12-03 | - |
| 1 | IN-APP-BATCH-GPU-EXPORT-GATE-1 | product | pr-open | 2026-12-03 | - |
| 1 | BENCH-GPU-CLOCKS-FLUSH-1 | product | pr-open | 2026-12-04 | - |
| 1 | CUDA-RECON-AMAZE-KERNEL-OVERLAP-1 | product | queued | 2026-12-04 | - |
| 1 | VENUE-ARTIFACT-STALL-CALLERS-1 | product | queued | 2026-12-05 | - |
| 1 | VENUE-PLAN-CHECK-ADVISORIES-1 | product | queued | 2026-12-05 | - |
| 1 | VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 | product | queued | 2026-12-05 | - |
| 1 | INAPP-BATCH-GUI-HARDENING-1 | product | pr-open | 2026-12-06 | - |
| 1 | LANE-MODEL-CURRENCY-ADVISORIES-1 | product | queued | 2026-12-06 | - |
| 1 | PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 | product | pr-open | 2026-12-12 | - |
| 1 | VENUE-CHAIN-LOG-ENCODING-PRESERVE-1 | product | queued | 2026-12-12 | - |
| 1 | VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 | product | queued | 2026-12-12 | - |
| 1 | VENUE-PLAN-CHECK-HASH-TIMEOUT-HARDENING-1 | product | queued | 2026-12-12 | - |
| 1 | CPU-MASTER-BASELINE-FREEZE-1 | product | pr-open | 2026-12-12 | - |
| 1 | VENUE-LEASE-BATCH-DEADLINE-PARSE-1 | product | pr-open | 2026-12-13 | - |
| 1 | CPU-AUTO-RESOLUTION-CADENCE-1 | product | pr-open | 2026-12-13 | - |
| 1 | PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1 | product | pr-open | 2026-12-13 | - |
| 1 | PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 | product | pr-open | 2026-12-13 | - |
| 1 | VENUE-CHAIN-CHILD-WRITE-IDENTITY-1 | product | pr-open | 2026-12-14 | - |
| 1 | VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1 | product | queued | 2026-12-14 | - |
| 1 | VENUE-LEGSET-PLANNER-BOUNDED-READ-1 | product | pr-open | 2026-12-14 | - |
| 1 | VENUE-PREFLIGHT-GENERATOR-VALIDATION-PARITY-1 | product | pr-open | 2026-12-14 | - |
| 1 | CPU-SCALE8-X8-LEG-SPEC-1 | product | pr-open | 2026-12-14 | - |
| 1 | GPU-PLAYBACK-INTEGRATION-1099-1 | product | declared | 2026-12-15 | - |
| 1 | GPU-PREVIEW-PRESENTATION-RUNTIME-1 | product | pr-open | 2026-12-15 | - |
| 1 | VENUE-CHAIN-SHEET-STRIP-ELIGIBILITY-1 | product | queued | 2026-12-15 | - |
| 1 | VENUE-CHAIN-SUPP-BACKEND-CASE-1 | product | pr-open | 2026-12-16 | - |
| 1 | VENUE-LEASE-BATCH-DEADLINE-SLICED-WAIT-1 | product | queued | 2026-12-16 | - |
| 1 | VENUE-LEASE-BATCH-VANISHED-NAME-ZONE-1 | product | queued | 2026-12-16 | - |
| 2 | PLAYBACK-GL-PRESENT-BACKLOG-1 | product | declared | 2026-10-09 | ORDER-20261008T151800Z #2 after PLAYBACK-GL-PRESENT-SETUP-STALL-1 |
| 2 | EVERY-FRAME-PHASE3-OFF-LOOKAHEAD-IDLE-STALL-1 | product | pr-open | 2026-11-28 | - |
| 2 | EVERY-FRAME-PREP-PENDING-OVERWRITE-1 | product | pr-open | 2026-11-28 | - |
| 2 | DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 | product | pr-open | 2026-12-01 | - |
| 2 | BACHELOR-CPU-S1-COUNTED-PAIR-1 | product | running | 2026-12-01 | - |
| 2 | UM-SSH-FLEET-KEY-FALLBACK-HARDEN-1 | product | pr-open | 2026-12-01 | - |
| 2 | PLAYBACK-INFO-DF-DROPPED-COUNT-VENUE-1 | playback | declared | 2026-12-06 | - |
| 2 | GUI-CLIP-LOAD-IO-OFF-THREAD-1 | product | pr-open | 2026-12-12 | - |
| 2 | CI-FLAKE-BATCH-WORKER-POOL-STOP-ENCODER-WAIT-1 | product | pr-open | 2026-12-14 | - |
| 2 | CPU-S1-FS-PLAY-FREEZE-940MS-1 | product | pr-open | 2026-12-16 | - |
| 3 | DVE-PRESENTMON-STUB-FIXED-LIFETIME-LOAD-1 | product | pr-open | 2026-12-07 | - |
| 6 | PREP-WORKER-HL-RECON-REFUSAL-FIXTURE-1 | product | queued | 2026-10-07 | - |
| 6 | C1-PARITY-TESTS-SKIP-WHEN-UNSET-1 | product | queued | 2026-10-09 | - |
| 6 | PREP-TIER1-FROZEN-ORACLE-1 | product | queued | 2026-10-09 | - |
| 6 | NEUTRAL-PROBE-EMPTY-SELECTION-1 | product | queued | 2026-10-09 | - |
| 6 | LJ92-CONTENDED-PAIR-1 | product | queued | 2026-10-10 | - |
| 6 | RECEIPT-TYPED-STOP-REASON-1 | product | queued | 2026-10-10 | - |
| 6 | VENUE-QUIET-PROBE-PATIENCE-1 | product | queued | 2026-10-10 | - |
| 6 | LOOK-ASSIST-CHROMA-SLACK-QUANTIZATION-1 | product | queued | 2026-10-11 | - |
| 6 | PLAYBACK-HFR-CONFORM-DEFAULT-1 | product | queued | 2026-10-15 | - |
| 6 | RAW-UINT16-INFLIGHT-WAIT-MONOTONIC-CLOCK-1 | product | queued | 2026-10-19 | - |
| 6 | GITIGNORE-QMAKE-GENERATED-ONLY-HARDENING-1 | product | queued | 2026-10-21 | - |
| 6 | PROCESSED8-FALLBACK-CLOCK-STEP-BOUND-1 | product | queued | 2026-10-21 | - |
| 6 | PROCESSED8-MEASURED-COUNT-IN-JSON-SUMMARY-1 | product | queued | 2026-10-21 | - |

## Drain

product+playback open: 59

Window: the 7 UTC days ending 2026-12-16 (the last day is partial).
Landed = merged rows by `merged_utc` when the row has one, else by the newest stamp (approximate: a lower bound on the merge time, not a measurement); queued = rows of any state by `source_ledger_stamp`.

| day (UTC) | landed | queued |
|---|---|---|
| 2026-12-10 | 0 | 0 |
| 2026-12-11 | 0 | 0 |
| 2026-12-12 | 0 | 6 |
| 2026-12-13 | 0 | 4 |
| 2026-12-14 | 0 | 7 |
| 2026-12-15 | 0 | 3 |
| 2026-12-16 | 0 | 4 |
| total | 0 | 24 |

does not drain (queued >= landed)

## Parked owner asks

- (see card-queue.json)

## Parked with reason

Listed in [roadmap-parked.md](roadmap-parked.md), rendered from the same `card-queue.json` snapshot in the same run (sha256 56e27cdbf0e53838755927ec7a48ee143df4de1c0d3e16969c8effd59564b98a).
