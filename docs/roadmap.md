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

generated_from: 2027-01-02T10:44:38Z

## Open product and playback cards

**macOS scope (owner ruling 2026-10-25T00:44:41Z).** Deferred: macOS feature, performance and GPU work (MAC-MINI-BUILD-HOST-1, CPU-SIMD-CLANG-X86-ENABLE-1, CPU-NEON-HOT-KERNELS-1, GPU-PORTABLE-BACKEND-RHI-1, GPU-METAL-BACKEND-1) until Windows CUDA and the portable GL/RHI path are solid. Not deferred: macOS compilation stays green (MAC-LINUX-BUILD-RESTORE-1, the compile canary, PR #671).

**CPU playback goal (provisional; the owner may change it).** M16-1457 s1, CPU backend, windowed, presents at the clip's native 59.940 fps on Bachelor, Look Assist ON. Milestone 1 (BACHELOR-1457-CPU-HEADROOM-BASELINE-1, 2026-11-27): windowed 24.9 fps = 0.42 of native, fullscreen 22.7 fps = 0.38; top stage debayer (two legs each; windowed 21.1-28.8). Each later CPU lever reports windowed and fullscreen presented fps, the ratio to native and the top stage, on counted quiet Bachelor legs against milestone 1. The baseline summary first gave 1.04 and 0.95 against 23.976; that divisor is wrong for this clip and is not used here.

| P | card | kind | state | queued since | order_chain |
|---|---|---|---|---|---|
| 1 | DISK-STEADY-STATE-1 | hygiene (owner) | running | 2026-10-08 | - |
| 1 | ORPHAN-CLAUDE-PROCESS-REAPER-1 | factory (owner) | declared | 2026-10-14 | - |
| 1 | CPU-S1-FS-IDEA-SWEEP-1 | product | declared | 2026-11-15 | - |
| 1 | HOOK-NA7-RELATIVE-DEST-AFTER-CD-1 | hub-tooling (owner) | declared | 2026-11-17 | - |
| 1 | PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1 | product | pr-open | 2026-11-21 | - |
| 1 | CUDA-PROOF-PACKAGER-PATH-ALIAS-1 | product | pr-open | 2026-11-27 | - |
| 1 | LOOK-ASSIST-DYNAMIC-1 | product | declared | 2026-11-30 | - |
| 1 | APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 | product | pr-open | 2026-12-01 | - |
| 1 | HUB-HOSTS-ADD-PC-MINI3-1 | product | pr-open | 2026-12-02 | - |
| 1 | BUILD-SLOT-SCALE-TO-HOST-1 | product | running | 2026-12-03 | - |
| 1 | DOCTRINE-EXPORT-LANE-AUTOSCALE-ALL-PROJECTS-1 | hub-tooling (owner) | pr-open | 2026-12-03 | - |
| 1 | IN-APP-BATCH-GPU-EXPORT-GATE-1 | product | pr-open | 2026-12-03 | - |
| 1 | BENCH-GPU-CLOCKS-FLUSH-1 | product | pr-open | 2026-12-04 | - |
| 1 | CUDA-RECON-AMAZE-KERNEL-OVERLAP-1 | product | queued | 2026-12-04 | - |
| 1 | VENUE-ARTIFACT-STALL-CALLERS-1 | product | queued | 2026-12-05 | - |
| 1 | INAPP-BATCH-GUI-HARDENING-1 | product | pr-open | 2026-12-06 | - |
| 1 | LANE-MODEL-CURRENCY-ADVISORIES-1 | product | queued | 2026-12-06 | - |
| 1 | DOCTRINE-OUTBOX-SUCCESSOR-ARM-HELPER-LIVENESS-1 | hub-tooling (owner) | pr-open | 2026-12-12 | - |
| 1 | VENUE-CHAIN-LOG-ENCODING-PRESERVE-1 | product | pr-open | 2026-12-12 | - |
| 1 | CPU-MASTER-BASELINE-FREEZE-1 | product | pr-open | 2026-12-12 | - |
| 1 | VENUE-LEASE-BATCH-DEADLINE-PARSE-1 | product | pr-open | 2026-12-13 | - |
| 1 | CPU-AUTO-RESOLUTION-CADENCE-1 | product | pr-open | 2026-12-13 | - |
| 1 | PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1 | product | pr-open | 2026-12-13 | - |
| 1 | PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 | product | pr-open | 2026-12-13 | - |
| 1 | VENUE-CHAIN-CHILD-WRITE-IDENTITY-1 | product | pr-open | 2026-12-14 | - |
| 1 | VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1 | product | pr-open | 2026-12-14 | - |
| 1 | CPU-SCALE8-X8-LEG-SPEC-1 | product | pr-open | 2026-12-14 | - |
| 1 | GPU-PLAYBACK-INTEGRATION-1099-1 | product | declared | 2026-12-15 | - |
| 1 | GPU-PREVIEW-PRESENTATION-RUNTIME-1 | product | pr-open | 2026-12-15 | - |
| 1 | VENUE-LEASE-BATCH-VANISHED-NAME-ZONE-1 | product | pr-open | 2026-12-16 | - |
| 1 | CPU-S1-FS-PLAY-FREEZE-940MS-2 | product | declared | 2026-12-17 | - |
| 1 | VENUE-CHAIN-SUPP-REREAD-TIMEOUT-CLASS-1 | product | pr-open | 2026-12-18 | - |
| 1 | THUMBNAIL-RAW-REUSE-1 | product | pr-open | 2026-12-23 | - |
| 1 | SCRUB-SEEK-RECON-REUSE-1 | product | declared | 2026-12-23 | - |
| 1 | PLAYBACK-FRAME-HANDOFF-LAND-1 | product | pr-open | 2026-12-24 | - |
| 1 | EXPORT-PIPELINE-OVERLAP-PROFILE-1 | product | pr-open | 2026-12-25 | - |
| 1 | PROCESSED8-RENDER-OVERLAP-BYTES-RACE-1 | product | pr-open | 2026-12-25 | - |
| 1 | PROCESSING-GAMMA-TABLE-REBUILD-COUNT-1 | product | pr-open | 2026-12-25 | - |
| 1 | DUALISO-SUB14-FIX-ROUTE-DOUBLE-LIFT-1 | product | declared | 2026-12-25 | - |
| 1 | CI-CHECKOUT-STALL-BOUND-1 | product | pr-open | 2026-12-25 | - |
| 1 | GUI-SMOKE-EARLY-PLAY-SWITCH-1 | product | declared | 2026-12-26 | - |
| 1 | LOOK-ASSIST-SAMPLER-FINISH-TIME-1 | product | pr-open | 2026-12-26 | ORDER-20261227T002410Z #1 first |
| 1 | CLIP-RECOVERY-ZERO-BYTE-AND-DUALISO-1 | product | pr-open | 2026-12-27 | - |
| 1 | CPU-AUTO-SCALE-RECOVERY-ON-MASTER-1 | product | pr-open | 2026-12-27 | - |
| 1 | LOOK-ASSIST-APPLY-79S-ON-MASTER-1 | product | pr-open | 2026-12-29 | - |
| 1 | MLV-OPEN-INFO-TEXT-OVERRUN-1 | product | pr-open | 2026-12-29 | - |
| 1 | BATCH-DIRECT-RUN-READS-MAPS-FROM-START-FOLDER-1 | product | declared | 2026-12-31 | - |
| 1 | EXPORT-SCRIPT-MARKER-PER-LAUNCH-1 | product | declared | 2026-12-31 | - |
| 1 | CI-FLAKE-AMAZE-SCRATCH-GROWS-AFTER-SCALE-1 | product | pr-open | 2027-01-01 | - |
| 1 | LOOK-ASSIST-SAMPLER-PRIORITY-LINE-COUNT-ROW-FLAKE-1 | product | declared | 2027-01-02 | - |
| 2 | PLAYBACK-GL-PRESENT-BACKLOG-1 | product | declared | 2026-10-09 | ORDER-20261008T151800Z #2 after PLAYBACK-GL-PRESENT-SETUP-STALL-1 |
| 2 | ARCHIVE-UM-RETENTION-1 | unclassified (owner) | declared | 2026-10-15 | - |
| 2 | HFR-CLIP-CENSUS-DISO-FIELD-1 | unclassified (owner) | declared | 2026-10-31 | - |
| 2 | LANE-NONPS1-DOTSOURCE-SHELLEXECUTE-1 | hub-tooling (owner) | running | 2026-11-17 | - |
| 2 | EVERY-FRAME-PREP-PENDING-OVERWRITE-1 | product | pr-open | 2026-11-28 | - |
| 2 | LANE-MODEL-CURRENCY-SOL-6-2-1 | factory (owner) | pr-open | 2026-11-28 | - |
| 2 | DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 | product | pr-open | 2026-12-01 | - |
| 2 | BACHELOR-CPU-S1-COUNTED-PAIR-1 | product | running | 2026-12-01 | - |
| 2 | MLVAPP-HUB-LAUNCH-GUARD-ALL-SESSIONS-1 | unclassified (owner) | pr-open | 2026-12-02 | - |
| 2 | GUI-CLIP-LOAD-IO-OFF-THREAD-1 | product | pr-open | 2026-12-12 | - |
| 2 | GL-COMPUTE-AMAZE-PHASE1-1 | unclassified (owner) | declared | 2026-12-13 | - |
| 2 | GPU-EVIDENCE-PREVIEW-HOLD-WITHOUT-REFERENCE-1 | product | pr-open | 2026-12-15 | - |
| 2 | DARKFRAME-RENDER-REOPEN-LOSES-CORRECTION-1 | product | pr-open | 2026-12-23 | - |
| 2 | ASYNC-TRANSCODE-OUTPUT-IDENTITY-1 | product | declared | 2026-12-24 | - |
| 2 | GUI-FORCED-DUAL-ISO-MANUAL-VALUES-1 | product | declared | 2026-12-26 | - |
| 2 | EXPORT-SCRIPT-TIFF-MARKER-LIFETIME-1 | product | declared | 2026-12-26 | - |
| 2 | LOOK-ASSIST-GUI-BATCH-ANCHOR-FRAME-1 | product | pr-open | 2026-12-26 | - |
| 2 | MCRAW-PACKET-RESIZE-OVERFLOW-1 | product | pr-open | 2026-12-27 | - |
| 2 | DUALISO-FAILED-MERGE-BELOW-14BIT-BLACK-1 | product | declared | 2026-12-27 | - |
| 2 | LOOK-ASSIST-REOPEN-KEEPS-MANUAL-EDIT-1 | product | pr-open | 2026-12-27 | - |
| 2 | MCRAW-OPEN-OLDER-FAULTS-1 | product | declared | 2026-12-27 | - |
| 2 | MCRAW-DECODER-DAMAGED-FRAME-BOUNDS-1 | product | declared | 2026-12-27 | - |
| 2 | DUALISO-PREVIEW-PATTERN-NEVER-RECHECKED-1 | product | pr-open | 2026-12-29 | - |
| 2 | LJ92-PREFETCH-SHARED-VIDF-HEADER-RACE-1 | product | pr-open | 2026-12-29 | - |
| 2 | DNG-EXPORT-SHARED-FILE-NO-LOCK-1 | product | declared | 2026-12-29 | - |
| 2 | AUTO-DISO-PIXEL-RESCUE-1 | product | running | 2026-12-29 | - |
| 2 | FORCED-DISO-SKIPS-STRIPE-FIX-1 | product | declared | 2026-12-29 | - |
| 2 | MLV-EXPORT-VERS-BLOCK-STACK-OVERFLOW-1 | product | declared | 2026-12-29 | - |
| 2 | DNG-EXPORT-LOST-DECODE-FAILURE-1 | product | declared | 2026-12-29 | - |
| 2 | MLV-EXPORT-SHARED-FILE-NO-LOCK-2 | product | declared | 2026-12-29 | - |
| 2 | GPU-ROUTES-ALL-FAIL-SHOWS-UNWRITTEN-BUFFER-1 | product | declared | 2026-12-29 | - |
| 2 | BATCH-LOOK-ASSIST-AS-SHOT-BALANCE-1 | product | pr-open | 2026-12-29 | - |
| 2 | BATCH-CANCEL-SKIP-ERRORS-STARTS-NEXT-CLIP-1 | product | declared | 2026-12-31 | - |
| 2 | BADPIXEL-MAP-LINE-MATCH-1 | product | pr-open | 2026-12-31 | - |
| 2 | CURVE-DEFAULT-POST-MERGE-FAULTS-1 | product | pr-open | 2027-01-01 | - |
| 3 | DISK-PAGEFILE-AWARENESS-1 | hygiene (owner) | declared | 2026-10-05 | - |
| 3 | BACHELOR-WPR-ELEVATED-SIDECAR-1 | unclassified (owner) | queued | 2026-10-11 | - |
| 3 | ESCAPED-INCIDENT-LEDGER-1 | unclassified (owner) | queued | 2026-10-11 | - |
| 3 | BACHELOR-MLV-BACKGROUND-ECOQOS-1 | unclassified (owner) | declared | 2026-10-24 | - |
| 3 | RAM-DERIVED-1 | unclassified (owner) | queued | 2026-10-27 | - |
| 3 | COS-SCAN-EVIDENCE-PACKET-NOT-ASK-1 | unclassified (owner) | queued | 2026-10-29 | - |
| 3 | KEY-CONTEXT-ANCHORING-PROBE-1 | factory (owner) | queued | 2026-11-05 | - |
| 3 | KEY-SEVERITY-DOWNGRADE-REPLAY-1 | factory (owner) | queued | 2026-11-05 | - |
| 3 | MINI3-QUALITY-LIFT-FIXTURES-MISSING-1 | hub-tooling (owner) | queued | 2026-11-17 | - |
| 3 | MLV-HEAVY-SLOT-LABELS-BY-TARGET-1 | factory (owner) | queued | 2026-11-18 | - |
| 3 | BACHELOR-LEASE-MONOTONIC-CLOCK-1 | factory (owner) | pr-open | 2026-11-21 | - |
| 3 | LEASE-BATCH-ROOM-FLOOR-1 | factory (owner) | queued | 2026-11-21 | - |
| 3 | PR1140-FPM-DIALOG-CANCEL-CLEANUP-2 | product | declared | 2026-12-21 | - |
| 3 | HOST-COMMIT-TOP-PROCESS-ATTRIBUTION-1 | product | declared | 2026-12-21 | - |
| 3 | BATCH-FORCED-DUAL-ISO-METER-CALIBRATION-1 | product | pr-open | 2026-12-24 | - |
| 3 | BATCH-PARTIAL-REMOVE-RETRY-OTHER-EXITS-1 | product | pr-open | 2026-12-26 | - |
| 3 | RAW-CACHE-ENTRY-BETWEEN-EDIT-AND-CLEAR-1 | product | declared | 2026-12-26 | - |
| 3 | LOOK-ASSIST-THUMBNAIL-SHUTDOWN-BOUNDED-WAIT-1 | product | pr-open | 2026-12-27 | - |
| 3 | LOOK-ASSIST-WORKER-THROW-GUARDS-1 | product | pr-open | 2026-12-27 | - |
| 3 | COMPANION-DARK-FRAME-FILE-NUMBER-1 | product | declared | 2026-12-27 | - |
| 3 | FRAME-PROBING-WAIT-UNBOUNDED-1 | product | declared | 2026-12-27 | - |
| 3 | PREVIEW-STOPS-AT-NON-PICTURE-FRAME-1 | product | declared | 2026-12-27 | - |
| 3 | DNG-READER-UNCOMPRESSED-16BIT-SWAP-1 | product | declared | 2026-12-27 | - |
| 3 | VIDEO-OPEN-ERROR-EXITS-LOWER-FILENUM-1 | product | declared | 2026-12-27 | - |
| 3 | AUDIO-WAV-HEADER-8BIT-LEAD-TAIL-1 | product | declared | 2026-12-27 | - |
| 3 | OPENJPH-ENCODER-EXCEPTIONS-INTO-C-1 | product | pr-open | 2026-12-27 | - |
| 3 | SHORT-OPEN-SHORTENS-SAVED-CUT-1 | product | pr-open | 2026-12-28 | - |
| 3 | FOCUS-MAP-CATALOG-FOLDER-MISMATCH-1 | product | pr-open | 2026-12-29 | - |
| 3 | LOOK-ASSIST-REFUSED-OPEN-STORES-NEW-DIGEST-1 | product | pr-open | 2026-12-29 | - |
| 3 | PLAYBACK-TIMELINE-SIGNED-TRAVEL-SIBLINGS-1 | product | declared | 2026-12-30 | - |
| 3 | EXPORT-PIPELINE-CANCEL-KILL-FIRST-1 | product | pr-open | 2026-12-30 | - |
| 3 | DUALISO-EXPORT-FRAME-ANNOUNCE-AND-SWITCH-ATOMICS-1 | product | pr-open | 2026-12-31 | - |
| 3 | BATCH-QUEUE-IGNORES-WARNING-EVENTS-1 | product | pr-open | 2026-12-31 | - |
| 3 | PIXEL-MAP-OUTSIDE-PIXEL-WRAPS-ROW-1 | product | pr-open | 2026-12-31 | - |
| 3 | BATCH-LOGGER-STDERR-READER-GONE-1 | product | pr-open | 2026-12-31 | - |
| 3 | BATCH-RESUME-RECORD-NAMES-CLIP-1 | product | declared | 2026-12-31 | - |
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
| - | ... and 16 more open owner asks of another kind (card-queue.json) | - | - | - | - |

## Drain

product+playback open: 150 (incl. 39 owner asks of another kind)

Window: the 7 UTC days ending 2027-01-02 (the last day is partial).
Landed = merged rows by `merged_utc` when the row has one, else by the newest stamp (approximate: a lower bound on the merge time, not a measurement); queued = rows of any state by `source_ledger_stamp`.

| day (UTC) | landed | queued |
|---|---|---|
| 2026-12-27 | 2 | 23 |
| 2026-12-28 | 2 | 3 |
| 2026-12-29 | 3 | 16 |
| 2026-12-30 | 1 | 5 |
| 2026-12-31 | 0 | 11 |
| 2027-01-01 | 0 | 3 |
| 2027-01-02 | 0 | 1 |
| total | 8 | 62 |

does not drain (queued >= landed)

## Parked owner asks

- KERNEL-HUB-AUTOPILOT-TRACKED-1 (P6, hub-tooling): parked 88 d (since 2026-10-06): PARKED throughput swarm 3 ruling 2026-10-29T19:13:33Z (non-product, P>=5 or unclassified, >72h, n...
- SESSION-AUTO-PRUNE-1 (P1, unclassified): parked 78 d (since 2026-10-16): HUB-TICK 20261016T0712Z: hub-chat-owned (design para 1: interactive hourly cron only, never a lan...
- PLAY-COUNTERS-GPU (P3, unclassified): parked 70 d (since 2026-10-23): not new work: legacy roadmap row, hosted-leg-landed per HUB NOTE 2026-10-23T15:43:20Z
- PLAY-C2-SUBMIT-2-ACCEPT (P3, unclassified): parked 70 d (since 2026-10-23): not new work: legacy roadmap row, parked-with-reason per HUB NOTE 2026-10-23T15:43:20Z
- MAC-MINI-BUILD-HOST-1 (P4, product): parked 69 d (since 2026-10-25): OWNER RULING 2026-10-25T00:44:41Z - deferred until Windows CUDA + portable GL/RHI solid; ssh mac-...
- CPU-SIMD-CLANG-X86-ENABLE-1 (P5, product): parked 69 d (since 2026-10-25): OWNER RULING 2026-10-25T00:44:41Z - Mac perf work deferred until Windows CUDA + portable GL/RHI s...
- CPU-NEON-HOT-KERNELS-1 (P5, product): parked 69 d (since 2026-10-25): OWNER RULING 2026-10-25T00:44:41Z - deferred; when unparked, port upstream ilia3101 cb5c8eb8b (Ap...
- GPU-PORTABLE-BACKEND-RHI-1 (P5, product): parked 69 d (since 2026-10-25): OWNER - after the CUDA speedup work is complete (CUDA speedup itself owner-deferred 2026-10-21); ...
- GPU-METAL-BACKEND-1 (P6, product): parked 69 d (since 2026-10-25): after GPU-PORTABLE-BACKEND-RHI-1 is measured on the Mac mini
- BENCH-GATE-CALIBRATION-1 (P1, unclassified): parked 68 d (since 2026-10-25): HUB-TICK 20261025T1756Z: r1 record-only measurement complete (RESULT 16:45:32Z); successors LEASE...
- LEASE-MINUTES-SIZE-TO-JOB-1 (P1, unclassified): parked 67 d (since 2026-10-26): conditional 'If requested' card, never requested; HUB-TICK 20261026T1101Z
- PR493-CONTROL-ARM-QUIET-AB-1 (P1, bench): parked 64 d (since 2026-10-30): r2 ended DONE; successor PR493-POSTMERGE-CELL18-REGRESSION-1 r1 live (HUB-TICK 20261030T0351Z rul...
- KERNEL-INDEPENDENT-READER-HOLDOUT-1 (P2, factory): parked 58 d (since 2026-11-05): successor R2 r1 declared 2026-11-04T22:35:10Z and armed; false round-ended-no-successor row
- PAGEFILE-SIZE-METER-1 (P3, unclassified): parked 51 d (since 2026-11-12): HUB-TICK 20261112T0838Z A0b backlog-growing: P3 queued >600 h with no run/PR evidence (p6-prune-c...
- MINI3-CUDA-DLLPAIR-LOCAL-BUILD-1 (P3, factory): parked 48 d (since 2026-11-15): NO_GO by swarm 00:2xZ: build-backend-dll.ps1 ends by running dll_test.exe (needs a GPU; PC-MINI3 ...
- GPU-EXPORT-BITEXACT-1 (P1, product): parked 46 d (since 2026-11-17): held per HUB RULING [tool stamp 2026-11-17T08:15:45Z]: design NO_GO; waits for UPSTREAM-SYNC-2026...
- LANE-ROUND-TAIL-CAP-1 (P1, hub-tooling): parked 44 d (since 2026-11-18): HUB RULING 2026-11-18T15:02:46Z (HUB-TICK 20261118T1452Z item 9): CLOSED, patch applied to board,...
- QUEUE-PRODUCT-FIRST-TOOLING-PARK-1 (P1, hub-tooling): parked 44 d (since 2026-11-18): HUB RULING 2026-11-18T15:02:46Z (HUB-TICK 20261118T1452Z item 9): CLOSED, patch applied to board,...
- PLAYER-ARROW-HOME-END-SEEK-1 (P2, product): parked 44 d (since 2026-11-19): HUB RULING 2026-11-19T05:01:17Z (5): shipped under #850 f0e2f47c
- PLAYER-UX-OVERHAUL-1 (P1, product): parked 44 d (since 2026-11-19): HUB RULING 2026-11-19T05:01:17Z (6): umbrella; re-open as the Bachelor GUI smoke when the last ch...
- QUALITY-LIFT-THRESHOLD-CONSUMER-1 (P2, factory): parked 43 d (since 2026-11-19): CLOSED done (board-local install, no PR): HUB RULING hub chat c8429ad2 2026-11-19T22:17:18Z; inst...
- CPU-DUALISO-RECON-SPEEDUP-1 (P2, product): parked 43 d (since 2026-11-20): HELD by HUB RULING ledger 2026-11-20T02:33:42Z (owner directive item 7) until trace, cache, LJ92 ...
- ASYNC-H2D-ENGAGE-BENCH-1 (P3, product): parked 43 d (since 2026-11-20): HELD by HUB RULING ledger 2026-11-20T02:33:42Z (owner directive item 7) until trace, cache, LJ92 ...
- ... and 25 more owner asks parked (card-queue.json)

## Parked with reason

**macOS scope (owner ruling 2026-10-25T00:44:41Z).** Deferred: macOS feature, performance and GPU work (MAC-MINI-BUILD-HOST-1, CPU-SIMD-CLANG-X86-ENABLE-1, CPU-NEON-HOT-KERNELS-1, GPU-PORTABLE-BACKEND-RHI-1, GPU-METAL-BACKEND-1) until Windows CUDA and the portable GL/RHI path are solid. Not deferred: macOS compilation stays green (MAC-LINUX-BUILD-RESTORE-1, the compile canary, PR #671).

**CPU playback goal (provisional; the owner may change it).** M16-1457 s1, CPU backend, windowed, presents at the clip's native 59.940 fps on Bachelor, Look Assist ON. Milestone 1 (BACHELOR-1457-CPU-HEADROOM-BASELINE-1, 2026-11-27): windowed 24.9 fps = 0.42 of native, fullscreen 22.7 fps = 0.38; top stage debayer (two legs each; windowed 21.1-28.8). Each later CPU lever reports windowed and fullscreen presented fps, the ratio to native and the top stage, on counted quiet Bachelor legs against milestone 1. The baseline summary first gave 1.04 and 0.95 against 23.976; that divisor is wrong for this clip and is not used here.

- FOOTAGE-ADMIT-HFR-3 (P1, owner ask, superseded): SUPERSEDED by HUB RULING 2026-11-17T05:30:39Z (owner correction): the outdoor 60 fps clip is the already-admitted M16-1457; M16-1534 was ...
- PLAYER-CURSOR-AUTOHIDE-PREDECESSOR-RED-PROOF-1 (P1, owner ask, done): HUB RULING 2026-11-30T17:26:49Z: r3 DONE BOUND=11 UNBOUND=1; successor PLAYER-CURSOR-AUTOHIDE-ROW-BINDING-1 queued P3
- HFR-CLIP-DIVERSITY-1 (P2, owner ask, done): CLOSED by HUB RULING 2026-11-17T05:30:39Z (owner correction): the owner's outdoor Moody Gardens 59.94 clip is M16-1457, admitted 2026-10-...
- 32 owner asks of another kind are closed with a resolution (done 25, superseded 5, no_go 2; card-queue.json)
- ... and 128 more parked cards left out (card-queue.json)
