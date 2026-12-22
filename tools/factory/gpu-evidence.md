# GPU evidence for MLV-App

The hub scans the local fork/master tracking ref. Its regular fetch owns freshness.
The first scan establishes a cursor. Subsequent scans compare the last observed
commit to the current tip. A burst of integrations is tested as one resulting
tree. An unrelated change does not request hardware. The source of the deployed
scanner stays pinned outside the checkout. Never run a watcher from a PR tree.

Use PowerShell 7 on the hub. For installation, export this directory from the
reviewed tools commit into a new version directory under the private GPU evidence
state. Invoke its Invoke-GpuEvidence.ps1 with -Repo set to the absolute primary
checkout and -Watch -Dispatch. Keep a single watcher for that checkout. The
existing Add-PendingAction helper schedules the next scan after 15 minutes.
A file named paused in the state directory stops rearming. Existing queued
work retains its normal cancellation and admission rules. For a one-shot
inspection use -Base and -Head with full commit hashes, -Preview and a disposable
-StateDir. Preview writes requests into that directory only.

## From a change to work

- One job per affected host and source revision. The hub records a P1 card
  through Update-CardQueue. Dispatch uses Test-DispatchPreflight and a
  when-slot-free action. Invoke-GpuBenchDispatch checks the pinned request,
  all prior attempts and their raw venue history before calling dispatch-perf-lane.
  Immediately before venue admission, repeat the same check with the installed
  scanner and the arguments recorded by the scheduler. Use
  `py -3 -B gpu_evidence.py --admit-bench REQUEST SHA256 CARD`.
  A nonzero exit requires reconciliation before booking. The acknowledgment follows readback
  of both the card and the exact action. A replay reconciles the same identities.
  Without -Dispatch the card stays eligible and no sent marker is written.
  A scheduler usage hold can delay both scans and worker launches. Inspect
  pending-actions.json and the latest autopilot beat before diagnosing a stall.
  If the dispatch checkout has advanced, use a private exact-revision build.
- The worker reads request.json. Its parent directory is the evidence directory.
  Follow the board's existing venue claims, quiet and thermal gates, exact
  revision stage cache, space floor and owner-footage admission. Verify the
  source revision and exe/DLL SHA-256 against the build manifest. Refuse a
  mismatched build even if the job launcher exits zero. No production change,
  shared deploy, release or new end-user accelerator gate is implied.
- Select a compatible GPU with the normal scheduler and honor the other host's
  separate assignment. Never claim both devices from one result. For a failure
  keep the original log, first differing pixel or tag, inputs and command.
  Reproduce on the old build, add a regression, route the exact repair for
  independent review and repeat the failed checks with unchanged controls.
  Use a new revision request and retain the previous one. No golden edits.

## What workers run

1. Build a clean checkout of request.source with tools/build-release.ps1.
   Before running any measurement, copy its build-manifest.json into the
   request directory. The Ultra-Magnus worker coordinates the shared DLL pair
   using tools/profiling/ultramagnus/playback-attr-3-cuda-dll-job.ps1 with the
   parity vectors below. Both workers use Get-DllPairReuse in VenueStageReuse.psm1.
   Reconcile a missing or running build with the host before submission. Never
   submit twice. Get the archive digest from the generator on the hub.
   Retain the original dll-pair-manifest.json as recon-manifest.json in each
   request directory. Use the pinned scanner tools and the staged files.

       py -3 -B gpu_evidence.py --bind REQUEST_DIR --exe APP --dll RECON_DLL --archive-sha256 GENERATOR_DIGEST --harness DLL_TEST_EXE --oracle PIPELINE_TESTS_EXE

   Stage igpu_amaze_debayer_cuda.dll alongside the reconstruction DLL. Build the
   two test executables before binding a mesh request. Omit the last two options
   for other requests. The binder verifies both DLLs, the clean stamped app,
   harness and oracle, archive and parity, and records the test binary hashes. Preserve all three
   receipts. A measurement may not author its own reference or revise these pins.
   A missing preview pin does not prevent the mesh and export checks below.
2. For mesh, build the production scalar oracle with tools/gpu/oracle/build-oracle.ps1
   at 1920 by 512 and a private output directory. Require the normal CUDA DLL
   harness with -RequireParityHarness and explicit -ParityVectors. Save the
   job manifest as recon-manifest.json. On the booked host use the pinned
   harness and oracle with their matching runtime under the venue supervisor.

       py -3 -B gpu_evidence.py --capture-mesh REQUEST_DIR --dll RECON_DLL --vectors VECTOR_DIRECTORY --harness DLL_TEST_EXE --oracle PIPELINE_TESTS_EXE

   The wrapper runs dll_test.exe --factory-mesh VECTOR_DIRECTORY DLL_FILE,
   captures both child outputs and writes mesh-run.json after both exit zero.
   Retain that file, mesh.log, oracles.log and stderr files together. Reconcile
   an interrupted run before scheduling another attempt. Standalone or copied
   logs cannot complete the check. The textured pass tests hints 0, 1 and 2 twenty times
   each, then restores the clip for the independent oracle. The 1× full-resolution
   alias-off 2×2 case must differ from the bypass controls.
   The wrapper uses this pipeline_tests.exe filter for oracles.log.

       --gtest_filter=DualIsoPipeline.GreenBalanceReadsOneStabilizedPlaneAcrossThreads:DualIsoPipeline.PreviewHistogramKeepsBlackAndRecoversClippedRampFromLowRows

3. For export, use a private, empty output directory on the booked host.
   Use the release Qt kit and its matching CUDA DLL. Run the following command.

       py -3 -B gpu_fixture.py --source FULL_SHA --exe ABSOLUTE_EXE --clip TRACKED_LARGE_DUAL_ISO --out NEW_DIR --attempt ATTEMPT

   Pass the integer request attempt (`1`, `2`, or `3`) as `--attempt ATTEMPT` so retries bind to the right attempt folder.

   Keep matrix.json, the per-case profiles, receipts, logs and per-case
   `input/*.dng` outputs in the local evidence directory for `fixture()`
   verification. The runner uses a verified copy of the tracked fixture. It checks
   CPU no-attempt and trusted CUDA replacement on every frame, two interpolation
   methods, both lossless and uncompressed, disabled, sampled, invalid and saved
   curves, the actual DNG tags, and edited-keyframe resume versus clean export.
   The CPU-only diagnostic cannot satisfy this gate. Do not commit generated frames.
   Add long to the binding for a real-footage performance decision and provide
   long.log with the same three-pair format checked by gpu_export_check.verify_export.
   The short fixture checks all 16 AsShotNeutral triplets against the saved
   or edited white balance curve. The long fixture uses temperature and tint
   of 5200/0, 5650/5 and 5350/2 at the first, middle and last frames. The
   checker derives the expected channel ratios from measured Canon gains,
   with a 1e-12 allowance only for decimal text in the long log. Matching
   CPU and CUDA output alone cannot establish correct channel order.
   Pin saved.marxml (SHA-256), ordered part hashes in parts, frames, width,
   height and scale from RAWI and RAWC. Time outside the sequence includes
   opening, metering, safety renders and setup. Never attribute it all to analysis.
4. For preview use the standard venue smoke and display captures. Save a preview
   list in result.json. Include every combination of requested scale 1, 2, 4, 8
   and mode cold, warm, seek, pause, aba and no-readback. Each row records
   scale, mode, actual_scale, frames, cuda_frames, ordered frame/clip identities
   in trace, display_hash, display_width, display_height and readbacks.
   Direct each smoke receipt to preview-SCALE-MODE.receipt.json in the request
   folder. While that app is rendering, sample the actual child PID once using

       & ./Write-GpuPreviewModules.ps1 -RequestDir REQUEST_DIR -AppProcessId CHILD_PID -Scale SCALE -Mode MODE

   Retain preview-SCALE-MODE.modules.json. The checker pairs the observation
   with the smoke process ID, lifetime, clean app hash, venue, attempt and
   binding. Both loaded DLL hashes must match for CUDA. CPU controls may omit
   unloaded modules. A missing observation needs repair. These local records
   detect stale or mixed runs and assume a trusted venue worker.
   Before scanning, the independent reviewer supplies a reference for the
   selected host and fixture under approved/HOST/preview-reference.json in
   the scanner state. The scanner snapshots it and pins its SHA-256 before
   dispatch. Never edit that directory from a worker. A retry keeps the same
   reference. An independently approved reference[scale][mode] provides trace,
   backend, actual_scale, display_hash, rawc_width and rawc_height. A supported
   cpu-fallback control needs its expected reason and zero accelerated frames.
   The CUDA texture path clamps an 8× request to 1×. Paused or scrubbed texture
   frames can also resolve to 1×. For a clamp, record the dual-venue verdict
   DECLARED_CLAMP as reason in both the reference and measured row. Verify the presented
   scale against the pin. Active 2× and 4× no-readback controls must stay native.
   The no-readback case requires CUDA and zero readbacks. Do not invent a
   reference or silently substitute unavailable coverage. If the request
   lacks reference_sha256, finish the independent mesh and export work first.
   Keep captures for review and report partial with running false, actual
   binary hashes and a missing-reference reason. The verifier checks the
   available evidence and routes missing coverage to repair. A partial result
   cannot pass. A later approved baseline needs a new request.
   When the scanner proves no entry exists at approved/HOST/preview-reference.json
   at planning time, the request also carries preview_hold PREVIEW_REFERENCE_ABSENT.
   The worker still runs and records mesh, oracles and export. Once those check,
   assessment.json reads held with reason PREVIEW_REFERENCE_ABSENT. No REPAIR card
   opens. The hold also needs the approved path to still be provably absent. Once
   a reference is approved, each held request routes to repair once. A new request
   is needed, and replaying the old range leaves the unpinned request as it was.
   held/HOST/preview-reference-absent.json is one standing row per host. It is
   fixed content, created once and never rewritten. A row that cannot be created
   fails the scan. The held revisions are the requests whose assessment.json reads
   held. Anything else at that path is never absent: a file of any kind, a
   directory, a parent that is not a directory or was swapped, a reparse point or
   a read error. Such a request keeps the pin or repair route above. Any other
   preview_hold value, or a hold beside reference_sha256, is a bad request. Scan,
   admission, retry, binding and mesh capture refuse it. Write-GpuPreviewModules.ps1
   refuses any request that carries preview_hold.

## Terminal receipts

When a venue baseline job participates, include its raw summary as
venue-baseline.json. Zero measured rows cannot satisfy a request. An
unconfirmed termination goes to reconciliation even if earlier chains measured
frames or the worker reports a busy venue. A timed-out chain or an attempted
kill needs explicit termination confirmation before another job can run.
Normal exits may have a null confirmation. Write result.json atomically
last. Copy source, host, cases and attempt from
request.json. Add status, running, exe, dll and any required preview evidence.
Every result.json also carries buildManifestSha256, the 64-hex sha256 of the
staged build manifest the venue ran (the value the baseline job records), on
every status: a result without it, or with a value the baseline or the staged
venue-stage-manifest.json disagrees with, goes to reconciliation. When a venue
baseline job participates, add startedAtUtc, the UTC time the venue run
started; a measured or partial result without it beside a baseline startedUtc
goes to reconciliation (a terminal busy, skipped or NO_MEASUREMENT may omit it).
Use measured only for finished work with running false. A confirmed terminal
busy, skipped or NO_MEASUREMENT retries on the next scan up to three total
attempts. A timeout, outstanding job or missing result after a day routes to
reconciliation. It cannot automatically repeat the hardware run. A failed or
malformed receipt routes to repair. Inspect assessment.json for the evidence
decision. A verified result only completes the requested evidence. It cannot
approve a merge, certify an installation, or establish fleet-wide performance.
