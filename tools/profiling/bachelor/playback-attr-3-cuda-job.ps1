# playback-attr-3-cuda-job.ps1 -- GENERATOR (runs locally / in a lane; nothing here runs
# on Bachelor). Emits a self-contained <jobId>.job.ps1 for the Bachelor agent inbox
# (tools/profiling/ultra-magnus-agent.ps1 protocol: inbox\<jobId>.job.ps1 in,
# outbox\<jobId>.result.json out).
#
# Modelled on:
#   - the PLAYBACK-ATTR-2 job body (quiescence check, cache hash checks,
#     run-release-gui-smoke.ps1 invocation, prep_region_* frame parsing, PresentMon
#     sidecar handshake, evidence-manifest.json) -- see
#     .claude-state/fleet-runs/lane-PLAYBACK-ATTR-3-CUDA-S1-20260916T165824Z/inputs/playback-attr-2.job.ps1.txt
#   - the provenance sidecar contract in tools/repo_hygiene/gpu_job_result_provenance.py
#     (rangeHeadSha, llrawprocBlobId, dllSha256 lowercase, pendingSymbolPresence)
#
# FOOTAGE (ATTR3-FOOTAGE-BIND-1, PR-B): an owner-clip id is RESOLVED, never handed a path. The
# generator calls tools/gates/resolve_consented_clip.py (PR-A) as a child process with
# --emit-json: the resolver alone proves that the frozen spec's parts for this id (length,
# sha256, and the hook's own norm() of the path) agree with the hook's frozen consent table
# (OWNER_CONSENTED_FOOTAGE in tools/hooks/mlv-never-authorized.py). A non-zero resolver exit is a
# refusal -- this generator throws with the resolver's typed status and emits nothing, never a
# path. On success, each part's path/length/sha256 is baked into the emitted job as base64 of its
# UTF-8 bytes (never an interpolated literal -- see Attr3FootagePresenceJob.psm1's header for
# why), so the job that runs on Bachelor re-checks every part's CONTENT against the live
# filesystem -- via the shared Test-AttrCudaFootagePart verifier -- before it opens anything,
# never trusting that "the resolver approved it" means the bytes are still there.
# -ClipPath and -FixtureSha256 are both REFUSED for an owner id: there is no owner-typed path on
# this route, and a content hash is meaningless without the resolver's own cross-check against
# the frozen table. An interpreter one-liner can still open any path; that residual is
# unchanged. Every verified part -- base part and any continuation part alike -- is named by
# THIS code, never the application: each gets a neutral view name (AttrCudaOwnerFootage.psm1's
# Get-AttrCudaOwnerFootageNeutralName) -- a file symbolic link to the original where the venue can
# create one, else a verified byte copy, NEVER a hard link (OWNER-FOOTAGE-NO-HARDLINK-1) -- a
# read-only pin held on the ORIGINAL before the smoke child ever runs, and a re-verification of
# the view's content against the resolved length/sha256 while those handles are held, all under a
# private per-job directory the application only ever sees by its neutral names. The owner's consent record (receipts/owner-footage-consent-20260916.json
# and its -correction.json) is evidence of consent, never an authorization. Adjudication:
# .claude-state/fleet-runs/swarm-footage-route-20260916T2020Z/SYNTHESIS.md (round 1);
# ATTR3-FOOTAGE-BIND-1 (round 2, this file).
#
# FIXTURE REHEARSAL (ATTR3-FIXTURE-REHEARSAL-1, extended by ATTR3-FIXTURE-STAGE-1): -ClipId
# may instead be exactly 'tiny_dual_iso' or 'large_dual_iso' -- the two tracked fixtures under
# tests/fixtures/clips/, admitted by NA-4 without a CLIP_OR_NONE authorization because they
# never resolve through an id-to-file lookup either. -ClipPath is OPTIONAL for a fixture id:
# omitted, it is derived as the agent cache path for -ClipId; supplied, it must still resolve
# to the agent cache with BaseName -ceq $ClipId. -ClipPath is REFUSED outright for an owner id
# (see FOOTAGE above); only the fixture arm ever takes one. A fixture
# id also requires -FixtureSha256 (64 lowercase hex, baked by attr3-stage-fixture-job.ps1 and
# printed on its own result line): the emitted job hashes the cached clip before it is ever
# opened and fails closed at FIXTURE_CONTENT_MISMATCH (exit 17) on a mismatch -- a cache file
# name proves nothing about its bytes. Such a run bakes fixtureRehearsal=true into every
# summary.json/evidence-manifest.json this job writes, so a fixture run can never be read as
# an attribution result.
#
# Differences from PLAYBACK-ATTR-2:
#   - shipping-default scale (4), NOT forced to 1: no MLVAPP_PLAYBACK_SCALE_FACTOR
#     override is emitted, and -ScaleFactor 4 is passed explicitly.
#   - asserts GPU recon frames > 0 and cpu_frames == 0 from the LAST
#     playback_smoke.gpu_summary line, so a silent CPU fallback fails the job instead
#     of quietly reporting a CPU-path attribution as if it were CUDA.
#   - writes a provenance.json sidecar (top-level rangeHeadSha/llrawprocBlobId/
#     dllSha256/pendingSymbolPresence) that validates under
#     tools/repo_hygiene/gpu_job_result_provenance.py.
#   - the exe/DLL under test are NOT pinned SHA256 constants (PLAYBACK-ATTR-2 already
#     had a built artifact to pin); they are named deterministically from -SourceCommit
#     and expected to already be staged in the Bachelor cache by the split-build route's
#     staging job (tools/profiling/bachelor/playback-attr-3-cuda-stage-job.ps1), which uses
#     the IDENTICAL naming convention. Their hashes are computed fresh at run time and
#     verified against the staged build manifest, not asserted against a value this
#     generator could not have known.
#
# SPLIT BUILD (swarm ruling 2026-09-16,
# .claude-state/fleet-runs/swarm-attr3-buildhost-20260916T2150Z/SYNTHESIS.md). Bachelor has
# no VC tools and no CUDA toolkit, so NOTHING is compiled or inspected with MSVC tooling
# here. The CUDA DLL pair is built on Ultra-Magnus, the exe on the board host, and the
# package is staged into the Bachelor cache by a staging job. Two consequences in this file:
#   - pendingSymbolPresence is READ from the staged build manifest (the old on-Bachelor
#     MSVC export-inspection probe is gone; it could only ever throw here);
#   - the run's own gpu_playback_recon.eligibility diagnostics are parsed BEFORE any
#     verdict, and the job exits 15 (BACKEND_NOT_AVAILABLE) unless
#     cuda_backend_available=1 and r16_available=1, recording both plus r16_reason.
#
# WHICH LOG (sol, PR #133 r2, BLOCKER). The eligibility line is read from the log
# run-release-gui-smoke.ps1 itself designates for the run just executed --
# result.json's `log.path`, the "$outputPath.run.log" per-run snapshot it calls the
# comparison authority -- bound to `evidence.runLogSnapshot.sha256`. NEVER from a glob
# over out\diagnostic\logs, which cannot match anything: that runner writes into a
# GUID-nonced logs-<stem>-<nonce> directory. The exact lines relied on are quoted beside
# the call. A log that is absent, unbound or outside this job's work tree exits 16
# (SMOKE_LOG_UNAVAILABLE) -- a missing gate is never a passed gate.
#
# SESSION LOCK (VENUE-SESSION-LOCKED-REFUSAL-1): exit 30 = SESSION_LOCKED_OWNER_ONLY. The job's
# first action after claim reads whether its own console session is locked
# (Get-AttrCudaSessionLocked). Locked or unknown stops the leg before any input is sent; signing in
# is an owner action. 30 is the next free code: this job's other exits are 0 and 12-29.
# r2: a keep-alive tick refused for a lock that arrives mid-leg ends the leg the same way at each
# of the three keep-alive checkpoints (SESSION_LOCKED_OWNER_ONLY, exit 30, not KEEPALIVE_FAILED/26).
# r4: exit 31 = LOOK_RECEIPT_SHA_MISMATCH (LOOK-ASSIST-FILM-FLAVOR-2 r2 had also taken 30; moved so
# each exit code names one result).
# BACHELOR-CORE-PARTITION-AB-1 r14: exit 32 = CORE_PARTITION_UNRECORDED (a -CorePartitionTelemetry job only: core-partition.json and its
# typed unpublished status both failed to write, so the success summary is refused).
# PROCESSED8-MEASURED-BRANCH-HEAVY-LEG-SPEC-1 r5: exit 33 = PROCESSED8_ROUTE_NOT_TAKEN (a -Backend cpu -PlaybackProcessing receipt job only: the
# measured session did not run the Processed8 stage, or ran the Processed16 route, so the leg is refused instead of standing as a Processed8 run).
#
# Usage (owner clip, id-only -- no -ClipPath, no -FixtureSha256):
#   pwsh -NoProfile -File tools\profiling\bachelor\playback-attr-3-cuda-job.ps1 `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-lowercase-hex> `
#       -ClipId M16-1243 -OutFile <path>\<jobId>.job.ps1
# (the id is resolved through tools/gates/resolve_consented_clip.py; see FOOTAGE above)
# Usage (fixture rehearsal, no -ClipPath):
#   pwsh -NoProfile -File tools\profiling\bachelor\playback-attr-3-cuda-job.ps1 `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-lowercase-hex> -ClipId tiny_dual_iso `
#       -FixtureSha256 <64-lowercase-hex from attr3-stage-fixture-job.ps1's FIXTURE_SHA256= line> `
#       -OutFile <path>\<jobId>.job.ps1
#
# -BuildManifestSha256 is the sha the assembler printed (MANIFEST_SHA256= on its RESULT line)
# and the staging generator echoed as buildManifestSha256; see docs/playback-attr-3-cuda.md.

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[0-9a-f]{40}\z')]
    [string]$SourceCommit,

    # Either the owner-clip id pattern (resolved via tools/gates/resolve_consented_clip.py,
    # ATTR3-FOOTAGE-BIND-1), or exactly one of the two tracked-fixture ids (a literal allowlist,
    # not a loosened pattern -- ATTR3-FIXTURE-REHEARSAL-1). A fixture id never touches the
    # resolver: it names no clip in the frozen spec, so no id-to-file lookup ever runs for it.
    [Parameter(Mandatory = $true)]
    # The fixture arm is CASE-SENSITIVE via (?-i:...): PowerShell's ValidatePattern is
    # case-insensitive by default, so without it 'TINY_DUAL_ISO' would pass validation while the
    # case-sensitive membership test below classified it as an owner clip and emitted
    # fixtureRehearsal=false (sol, PR #137 r1 BLOCKER).
    # \z, not $: .NET's $ also matches before a terminal newline, so 'tiny_dual_iso<LF>' would
    # validate and then miss the case-sensitive membership test (sol, PR #137 r2).
    [ValidatePattern('^(?:[A-Za-z]\d{2}-\d{3,4}|(?-i:tiny_dual_iso|large_dual_iso))\z')]
    [string]$ClipId,

    # A fixture id's cache path, in the agent cache, BaseName -ceq -ClipId; the emitted job
    # re-checks both on Bachelor and fails closed. OPTIONAL for a fixture id
    # (ATTR3-FIXTURE-STAGE-1): omitted, it is derived below as the agent cache path for
    # -ClipId, from the same agent root the template's own $Root already names.
    # REFUSED outright for an owner clip id (ATTR3-FOOTAGE-BIND-1): the owner's footage path is
    # resolved through tools/gates/resolve_consented_clip.py, never typed by a caller.
    # NO ValidatePattern here (round 2, sol/astra BLOCKER): a parameter-level validator runs
    # BEFORE this file's own owner/fixture classification, and PowerShell's binding-failure
    # message echoes the rejected value verbatim -- so a forward-slash owner-clip path (real
    # shape) was disclosed in the diagnostic instead of reaching the path-free
    # PLAYBACK_ATTR3_CLIPPATH_REFUSED throw below. Validated in the body instead, AFTER
    # classification: the owner arm never echoes the value, only the fixture arm's allowlist
    # check does (a fixture path is never footage).
    [Parameter(Mandatory = $false)]
    [string]$ClipPath = '',

    # A fixture id's cached bytes, authenticated before this generator will bake -ClipPath
    # into the emitted job: MANDATORY for a fixture id, REFUSED for an owner clip id (an owner
    # id is bound to its content by the resolver's own cross-check, not by a caller-supplied
    # hash). The value attr3-stage-fixture-job.ps1 bakes and prints on its own FIXTURE_SHA256=
    # result line. Validated below rather than by ValidatePattern, so a malformed value and an
    # outright missing one are told apart in the refusal.
    [string]$FixtureSha256 = '',

    [Parameter(Mandatory = $true)]
    [string]$OutFile,

    # The lowercase sha256 of the build.json that the staging job published into the Bachelor
    # cache -- printed by tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1
    # (MANIFEST_SHA256= on its RESULT line) and echoed as buildManifestSha256 by
    # tools/profiling/bachelor/playback-attr-3-cuda-stage-job.ps1. MANDATORY (sol, PR #133 r2):
    # without it the job trusts whichever same-named manifest sits in the mutable cache, and
    # replacing build.json plus matching artifacts forges pendingSymbolPresence and the DLL
    # association in one move.
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[0-9a-f]{64}$')]
    [string]$BuildManifestSha256,

    # ATTR3-FOOTAGE-BIND-1 PR-B round 4 (BINDING-TIME ORDERING). A parameter DEFAULT expression is
    # evaluated at BIND TIME, before this script's own first statement runs -- so a default that
    # calls Resolve-Path/Join-Path/Test-Path/Get-Item/Get-ChildItem/git does filesystem or process
    # I/O before the owner/fixture flag refusals below ever get a chance to run first. The default
    # is therefore the empty string; the SAME computed default, and its resolution, both move into
    # the body, after those refusals (see "RepoRoot resolution" below). -AgentRoot below drops its
    # ValidatePattern for the same reason ValidatePattern was already removed from -ClipPath in
    # round 2: PowerShell's own binding-failure message echoes the rejected value verbatim, so a
    # malformed path-shaped parameter would disclose a path-shaped string before this file's own
    # path-free refusal ever ran -- validated in the body instead, without echoing the value.
    # -SourceCommit/-BuildManifestSha256 and the filename-shaped parameters below keep their
    # ValidatePattern: a commit hash or a plain filename cannot itself carry a path, so echoing a
    # rejected one discloses nothing.
    [string]$RepoRoot = '',

    # The ONE definition of the agent root, for both the template's own $Root (substituted via
    # __AGENT_ROOT__ below) and this generator's own fixture -ClipPath derivation -- so the two
    # can never drift apart. Overridable only so a test can point the emitted job at a temporary
    # directory instead of the real measurement host's C:\mlvtmp\mlv-agent; production never
    # passes this.
    # NO ValidatePattern (round 4, see the comment above -RepoRoot): validated in the body
    # instead, without echoing the value.
    [string]$AgentRoot = 'C:\mlvtmp\mlv-agent',

    # Derived from -SourceCommit, not pinned to an old package: matches the package
    # tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1 builds on the board host and
    # tools/profiling/bachelor/playback-attr-3-cuda-stage-job.ps1's emitted job stages into the
    # Bachelor cache as MLVApp-playback-attr-3-cuda-<sha12>-pkg.zip -- a raw zip of that build's
    # deployed release dir, so the exe inside keeps its unrenamed build name, MLVApp.exe. This
    # replaces the old default (the July MLVApp-CUDA-W4W5-4d1955f8.zip base, wrong for a build
    # of current master since its Qt runtime may not match). The hub must still verify the
    # derived package is actually staged in the Bachelor cache (built from -SourceCommit, not a
    # stale one) before submitting.
    # ValidatePattern (round 2, astra BLOCKER audit): this plain filename is baked into the
    # emitted job's single-quoted __BASE_PACKAGE_ZIP__ literal. \z, not $, matching -ClipId's
    # own pattern above -- .NET's $ matches before a terminal newline too.
    [ValidatePattern('^[A-Za-z0-9._-]+\.zip\z')]
    [string]$BasePackageZip = "MLVApp-playback-attr-3-cuda-$($SourceCommit.Substring(0,12))-pkg.zip",

    [ValidatePattern('^[A-Za-z0-9._-]+\.exe\z')]
    [string]$BasePackageExeName = 'MLVApp.exe',

    [ValidatePattern('^[A-Za-z0-9._-]+\.exe\z')]
    [string]$PresentMonName = 'PresentMon-2.5.1-x64.exe',
    [string]$PresentMonSha256 = '9BEC3083069F58F911E6A512F4806DB51A27BD096103087BC1D05EF54C80A191',

    # Owner consent for clip M16-1243 on this card; cited (never resolved to a path
    # here) in the evidence manifest for audit trail.
    # ValidatePattern (round 2, astra BLOCKER): this value used to be baked into the emitted
    # job's single-quoted __CONSENT_RECEIPT__ literal with no validation and no quote-escaping,
    # so a receipt-name string shaped like "'; $OwnerPartsJson = '<forged parts>'; #" closed the
    # literal early and re-assigned OwnerPartsJson before the job's own content gate ever ran --
    # arbitrary paths/lengths/hashes, independent of the resolver. Restricted to a plain
    # <name>.json basename, AND still escaped at bake time below (defense in depth, matching the
    # -ClipPath / -OwnerPartsJson treatment): neither protection alone should be the only one.
    [ValidatePattern('^[A-Za-z0-9._-]+\.json\z')]
    [string]$ConsentReceiptFileName = 'owner-footage-consent-20260916.json',

    [string]$LlrawprocRelativePath = 'src/mlv/llrawproc/llrawproc.c',

    # CUDA-PLAYBACK-CONTACT-SHEET-1: opt-in, off by default like every other optional capture
    # in this job. When set, the emitted job passes the app's own --contact-sheet-dir/
    # --contact-sheet-frames through -AdditionalArgs on the SAME leg's un-timed pass (the app
    # captures those frames strictly after its own measured playback interval closes -- see
    # runGuiPlaybackSmoke's contact-sheet capture block -- so this never perturbs the leg's
    # fps/swap-cadence numbers) and publishes the raw PNG+JSON pairs under
    # artifacts/contact-sheet/raw/. Composing them into one labelled sheet (tools/profiling/
    # make-contact-sheet.py) is left to a later step, off this job: round-1 scope keeps this
    # hunk small while UM-CUDA-BENCH-VENUE-1 also edits this file.
    [switch]$ContactSheet,
    [ValidateRange(1, 60)]
    [int]$ContactSheetFrames = 6,
    # CONTACT-SHEET-PLAYBACK-PARITY-1: the -ContactSheet frames are grabbed DURING the measured Play
    # (in-pass, playback_path=true, no replay). This switch also asks the app for a paired SEEK
    # capture of the same frames after the Play stops (--contact-sheet-seek-dir; it never plays,
    # playback_path=false), published apart under paired-seek\contact-sheet\raw. Off by default.
    [switch]$ContactSheetPairedSeek,
    # CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: explicit seek targets for the paired seek capture (the app's
    # --contact-sheet-seek-frames): strictly ascending 0-based frames, exactly -ContactSheetFrames of them,
    # each 0..999999999. Only with -ContactSheet -ContactSheetPairedSeek. Unset = the job is the text it was.
    [int[]]$ContactSheetSeekFrames,
    # PLAYBACK-VISUAL-INSPECTION-1: the app's post-measurement window capture (--visual-capture-dir: after the measured Play's own
    # stop and its summary, ~3 s of untimed play is captured with PrintWindow, then the paused frame and its paused full-quality
    # re-render). Forwarded only when the staged binary's smoke help lists the option; PresentMon's window ends where the tail
    # begins; the captures publish under visual\. Off by default: without it the job is the text it always was.
    [switch]$VisualCapture,

    # CUDA-PLAYBACK-PRESENT-CADENCE-1 round 2 discriminating legs. HEAVY (default, unchanged
    # behavior for every existing caller) keeps every diagnostic env var PLAYBACK-ATTR-3-CUDA
    # has always set. LIGHT drops the four per-frame GUI-thread diagnostic sources that are not
    # needed for THIS job's own pass/fail gating or for the gpu_window swap counters/summary --
    # MLVAPP_PLAYBACK_SMOKE_TIMELINE_TELEMETRY, MLVAPP_PLAYBACK_DETAILED_TIMELINE_TELEMETRY,
    # MLVAPP_STAGE_TIMING, MLVAPP_PERF_FIELD_LOG -- and additionally sets
    # MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG=1 (platform/qt/GpuDisplayWindow.cpp's
    # swapTelemetryPerEventLogEnabled() / MainWindow.cpp's m_playbackSmokeFrameLogEnabled) to
    # suppress the per-frame/per-swap/per-superseded-frame qInfo() lines those two files gate on
    # MLVAPP_PLAYBACK_SMOKE_TELEMETRY alone. MLVAPP_PLAYBACK_SMOKE_TELEMETRY=1 and
    # MLVAPP_GPU_PLAYBACK_RECON_ELIGIBILITY_DIAG=1 stay ON in BOTH arms: the former still drives
    # every counter behind playback_smoke.gate/playback_smoke.gpu_window_swaps regardless of the
    # new flag, and the latter's own eligibility line is what Get-AttrCudaEligibilityVerdict
    # requires to avoid failing this job closed at BACKEND_NOT_AVAILABLE (exit 15) -- it is no
    # longer a per-frame cost either way, since MainWindow.cpp now dedupes it against its last
    # emitted value and a stable CUDA session logs it once.
    [ValidateSet('HEAVY', 'LIGHT')]
    [string]$TelemetryArm = 'HEAVY',

    # CUDA-PLAYBACK-PRESENT-CADENCE-2 same-build A/B: sets
    # MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0 on the emitted leg, restoring the pre-fix
    # update()-driven paint path so a "before" leg can be measured from the exact same
    # package as the "after" leg -- never rebuilt, never a different -SourceCommit.
    [switch]$DisablePaintPerSubmit,

    # BACHELOR-OWNER-CLIP-STAGE-STALL-1: the cold read rate (MB/s) the leg's timeouts are sized
    # from. 0 (default) uses the rate MEASURED on the measurement host and recorded beside
    # $script:AttrCudaMeasuredColdReadMBps in AttrCudaArtifacts.psm1; pass a fresh measurement
    # (attr3-footage-read-rate-job.ps1) to override. The derived smoke-process timeout is baked
    # into the emitted job and the recommended um-run -TimeoutSec is returned as
    # recommendedJobTimeoutSec.
    [ValidateRange(0.0, 100000.0)]
    [double]$ColdReadMBps = 0.0,

    # BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f: the size-independent allowances behind
    # recommendedJobTimeoutSec. 0 (default) uses the values derived from the proof traces and
    # recorded beside $script:AttrCudaMeasuredFixedPreLaunchSeconds / AttrCudaAllowancePostRunSeconds
    # in AttrCudaArtifacts.psm1; pass a fresh measurement to override.
    [ValidateRange(0, 7200)]
    [int]$FixedPreLaunchSeconds = 0,
    [ValidateRange(0, 7200)]
    [int]$PostRunSeconds = 0,

    # DUAL-VENUE-EVIDENCE-1 (C1). Which measurement host this job is authored for. 'bachelor' (the
    # default) is today's behaviour: the emitted job is BYTE-IDENTICAL to what this generator
    # produced before this card, for every argument set that does not name one of the parameters
    # below (pinned by test_dual_venue_evidence.py against the pre-card generator). 'ultra-magnus'
    # keys -AgentRoot and the job's scratch-root safety floor from tools/profiling/dual-venue/
    # venues.json (the tracked venue table) instead of the bachelor literals, and bakes a
    # run-time P6 check into the job: the declared venue must agree with
    # Get-AttrCudaMeasurementVenue on the host that runs it, else the typed terminal
    # VENUE_HOST_MISMATCH (exit 29) -- a disagreement is a refusal, never a recorded note. A
    # bachelor job carries no such in-job check (that would change its bytes); Invoke-VenueLeg.ps1
    # performs the same comparison from the health probe before it submits anything, and again on
    # the job's own display block afterwards.
    [ValidateSet('bachelor', 'ultra-magnus')]
    [string]$Venue = 'bachelor',

    # DUAL-VENUE-EVIDENCE-1 (C1): the CPU-quiescence bar (percent busy TIME) the leg samples
    # against; was an inline literal 20.0. The default reproduces today's text exactly.
    [ValidateRange(0.1, 100.0)]
    [double]$CpuQuiescenceThresholdPercent = 20.0,

    # DUAL-VENUE-EVIDENCE-1 (C1): the scale passed to run-release-gui-smoke.ps1's -ScaleFactor and
    # recorded in the evidence manifest; was an inline literal 4 (the shipping default).
    [ValidateRange(1, 16)]
    [int]$ScaleFactor = 4,

    # DVE-SCALE2-LOOK-LEG-1 r2: the job passes -UsePersistedPlaybackSettings, which leaves the smoke runner's own scale check off (ExpectedScaleRequest -1). A caller that knows the
    # scale the app's request will read (the CUDA texture route clamps it to 1 before the runner reads it) passes it here and the check is live. -1 (the default) emits nothing, so the
    # default job is unchanged. -ExpectedVisualScaleRequest is pinned to -1 so only the summary-line check goes live.
    [ValidateRange(-1, 16)]
    [int]$ExpectedScaleRequest = -1,

    # DUAL-VENUE-EVIDENCE-1, AMENDMENT 1 A1. 'cuda' (default) is byte-identical to today. 'cpu'
    # omits every MLVAPP_GPU_* / MLVAPP_EXPERIMENTAL_GPU_* env (and the GL-window/viewport ones
    # that only serve the GPU path), requires CPU_FRAMES > 0 and GPU frames == 0 (a leg that
    # reached a GPU path is CPU_BACKEND_PATH_MISMATCH, exit 28), never fires exit 13/14 (those
    # stay CUDA-only), and treats PresentMon as informational. CPU frame rate is INFORMATIONAL.
    [ValidateSet('cuda', 'cpu')]
    [string]$Backend = 'cuda',

    # DUAL-VENUE-EVIDENCE-1, AMENDMENT 1 A2: FORCE Look Assist on for this leg instead of
    # inheriting whatever the venue's persisted QSettings say. The job disables the venue's
    # "use default receipt" setting (which could otherwise reset Look Assist off) before the app
    # launches and runs the smoke runner with -RequireLookAssist:$true, which fails the leg closed
    # if Look Assist did not settle and apply. Used by LOOK legs (with -ContactSheet).
    [switch]$ForceLookAssist,

    # DUAL-VENUE-EVIDENCE-1, AMENDMENT 2: the Look Assist flavor a LOOK leg asks for. Passed to the
    # app as MLVAPP_LOOK_ASSIST_FLAVOR. The app reads it (LOOK-ASSIST-FLAVORS-1) and reports the flavor it applied
    # on gui_smoke.visual_state (look_assist_flavor); the job records that report as lookFlavorReported and
    # lookFlavorHonored = (reported equals requested). An app that reports nothing is 'none' -> not honoured.
    # Only emitted for a LOOK leg (-ForceLookAssist); the default 'classic' adds nothing.
    # LOOK-ASSIST-FLAVOR-DISTINCT-1: 'alexa' (ARRI Alexa) added. A LOOK leg that names no flavor gets the owner's audition
    # flavor ($auditionLookFlavor below); every other run keeps 'classic'.
    [ValidateSet('classic', 'cinematic', 'film', 'vision50d', 'alexa')]
    [string]$LookFlavor = 'classic',

    # PLAYBACK-BACHELOR-PRESENT-JITTER-1: a capture-free PACE leg -- -ForceLookAssist (and -LookFlavor) without
    # -ContactSheet, so no contact-sheet grab (a GUI-thread framebuffer readback of 30-71 ms) lands inside the
    # timed Play. Judged on its speed, never on a sheet; the look itself stays the look legs' job.
    [switch]$LookPaceLeg,

    # PLAYBACK-BACHELOR-PRESENT-JITTER-1: the playback render lookahead depth for a LOOK PACE leg's run (passed to the
    # app as MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES, the lookahead A/B). -1 sets nothing, so every other job is unchanged.
    [ValidateRange(-1, 3)][int]$PlaybackRenderLookaheadFrames = -1,

    # PLAYBACK-LJ92-DECODE-THROUGHPUT-1: the raw-uint16 prefetch decoder count for the K A/B on ONE exe. 0 passes
    # MLVAPP_DISABLE_RAW_UINT16_PREFETCH=1 (no prefetch), 1..4 passes MLVAPP_RAW_UINT16_PREFETCH_DECODERS=<k>. -1 sets
    # nothing, so every other job is the text it was.
    [ValidateRange(-1, 4)][int]$RawPrefetchDecoders = -1,

    # LOOK-ASSIST-FILM-FLAVOR-2 r2: a LOOK leg's receipt file (Invoke-VenueLeg writes the bytes COMMITTED for the leg spec's look.receipt). The job
    # embeds it base64 with its sha256, writes it into its work dir, re-verifies the hash and passes it to the smoke runner as -Receipt, so the app
    # applies it before playback. Only with -ForceLookAssist -ContactSheet (a look leg) or -ForceLookAssist -LookPaceLeg (a capture-free pace leg,
    # VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1). Empty (the default) adds nothing: the job is the text it was before.
    [string]$LookReceiptPath = '',

    # GPU-DEVICE-LOSS-SELF-HEAL-1 r2: the device-loss self-heal proof (L1..L4 in ONE job, so two losses land inside the breaker's 10-minute window).
    # -GpuFaultInject <code>@<n> sets MLVAPP_GPU_FAULT_INJECT (the app's injected device loss; never a real TDR) and -GpuSafeStart clear sets
    # MLVAPP_GPU_SAFE_START=clear, both for the measured run. -AutomationSettingsDir <name> gives every launch of the job ONE run-scoped settings
    # store, <work>\<name> (MLVAPP_AUTOMATION_SETTINGS_DIR), created fresh and deleted by proof after the measured run. -GpuPreLaunches runs the
    # measured run's own smoke command once per entry ('<code>@<n>' injects, 'none' does not) BEFORE PresentMon and the measured run, on that
    # store; each publishes under <artifacts>\self-heal. Every default adds nothing: the emitted job is the text it was before these parameters.
    [ValidatePattern('^((700|702|719|999)@[1-9][0-9]*)?$')][string]$GpuFaultInject = '',
    [ValidateSet('', 'clear')][string]$GpuSafeStart = '',
    [ValidatePattern('^([A-Za-z0-9][A-Za-z0-9._-]{0,63})?$')][string]$AutomationSettingsDir = '',
    [string[]]$GpuPreLaunches = @(),

    # Test seam: the venue table to read instead of tools/profiling/dual-venue/venues.json.
    [string]$VenueTablePath = '',

    # PLAYBACK-CLIP-LENGTH-ENFORCE-1 (owner rule 2026-09-30): the settled-playback window the emitted
    # job passes to run-release-gui-smoke.ps1 as -Seconds (it used to be a hard-coded 40). The
    # runner refuses, before launching, any clip shorter than max(20, this); a fixture id is refused
    # HERE, at generation, because both tracked fixtures are far under 20 s and are never played on
    # a venue. Floor 20: a play window under the owner's 20 s minimum is not a playback test.
    # PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner 2026-10-15): an HFR clip (>= 50 fps native) needs 10 s. The generator never
    # opens an owner clip, so it admits the lowest floor any clip has; the runner (the clip's header) and the app refuse a
    # window under that clip's own floor (20 s, or 10 s at >= 50 fps).
    [ValidateRange(10, 3600)]
    [int]$PlaySeconds = 25,

    # DUAL-VENUE-DISPLAY-MATRIX-1 (owner 2026-10-03 and 2026-10-05: playback benchmarks must not be full screen only): 'windowed' appends the app's own --windowed
    # (a normal maximized window with chrome; PR #248) to the smoke runner's -AdditionalArgs. 'fullscreen' (the default) adds nothing: the emitted job is the
    # text it was before this parameter (the windowed statements are added to the expanded text below, only for a windowed leg).
    [ValidateSet('fullscreen', 'windowed')]
    [string]$DisplayMode = 'fullscreen',

    # CPU-DUALISO-REDUCED-ISO-NOTCH-1: the app's playback processing for the run, passed to the smoke runner as
    # -PlaybackProcessing (it forwards --playback-processing). 'receipt' unchecks fast playback processing, so a cpu
    # leg renders processed8 and the CPU reduced dual-ISO recon can engage; the smoke default is 'subset'. Empty (the
    # default) adds nothing: the emitted job is the text it was before this parameter.
    [ValidateSet('', 'receipt', 'subset')]
    [string]$PlaybackProcessing = '',

    # VENUE-LEG-PLAYBACK-DEBAYER-ARG-1: the debayer the app plays with, passed to the smoke runner as -PlaybackDebayer (it forwards --playback-debayer).
    # Empty (the default) adds nothing: the emitted job is the text it was before this parameter. 'bilinear' is refused with -Backend cuda below.
    [ValidateSet('', 'bilinear', 'amaze', IgnoreCase = $false)]
    [string]$PlaybackDebayer = '',

    # CPU-DUALISO-PREVIEW-SCALE-VERIFY-1: the app's quality mode for the run. 'hq' replaces the job's pinned phase3_hq, so a cpu leg
    # runs the default HighQuality mode (Phase 3 Disabled). Empty (the default) adds nothing: the emitted job is the text it was
    # before this parameter. Refused with -Backend cuda: the CUDA texture route needs Phase 3.
    [ValidateSet('', 'hq')]
    [string]$QualityMode = '',

    # UPSTREAM-CPU-BASELINE-1: run the app with Look Assist OFF (the smoke runner's existing -DisableLookAssist, which passes
    # --no-look-assist and fails the run closed if the app still reports Look Assist enabled). The fork turns Look Assist on for
    # every clip by default (ReceiptSettings.cpp), so a no-look leg must ask. Refused with -ForceLookAssist. Absent (the default)
    # adds nothing: the emitted job is the text it was before this parameter.
    [switch]$DisableLookAssist,

    # PLAYBACK-VSYNC-DEFAULT-1: the GL swap interval every playback surface requests (passed to the app as MLVAPP_SWAP_INTERVAL, the
    # vsync A/B), any leg type. -1 (the default) sets nothing: the emitted job is the text it was before this parameter.
    [ValidateRange(-1, 1)][int]$SwapInterval = -1,

    # HFR-NATIVE-60FPS-FULLRES-1: the high-frame-rate conform arm (passed to the app as MLVAPP_PLAYBACK_CONFORM=1 for 'on',
    # 0 for 'off', the native-HFR arm), any leg type. Empty (the default) sets nothing: the emitted job is the text it was before.
    # Case-sensitive (adversary A4): the emitter compares -ceq 'on', so 'ON' must be refused at bind, never emitted as 0.
    [ValidateSet('', 'on', 'off', IgnoreCase = $false)]
    [string]$PlaybackConform = '',

    # GPU-EVENT153-ROOTCAUSE-2: turns the CUDA backends' per-launch timer on (MLVAPP_CUDA_LAUNCH_TIMING=1) with this
    # per-launch line threshold in ms (MLVAPP_CUDA_LAUNCH_TIMING_MIN_MS). -1 (the default) sets nothing: the timer stays
    # OFF and the emitted job is the text it was before this parameter.
    [ValidateRange(-1, 10000)][double]$CudaLaunchTimingMinMs = -1,

    # PLAYBACK-STARTUP-CATCHUP-BURST-1 r7: the app's opt-in per-present playback trace (MLVAPP_PLAYBACK_PRESENT_TRACE=1; its rows
    # land in the run log after the Play stops). Absent: nothing is set and the emitted job is the text it was before this parameter.
    [switch]$PresentTrace,

    # PLAYBACK-STARTUP-WAIT-PREWARM-1: the app's opt-in first-present identity capture (MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE=1: the paused start
    # frame before the measured Play and the first present after its swap, both into the contact-sheet dir as identity-*). Absent: nothing is
    # set and the emitted job is the text it was before this parameter.
    [switch]$FirstPresentCapture,
    # PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-diag: the app's opt-in warm-reuse miss dump
    # (MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR=<published artifacts>\warm-reuse-miss: on a content miss the app writes the warm's and Play's
    # AMaZE input words and their difference there, and logs one playback_warm_output_reuse_miss_dump line). Absent: nothing is set and the
    # emitted job is the text it was before this parameter.
    [switch]$WarmReuseMissDump,
    # CUDA-HEADROOM-1: an unpaced throughput leg (MLVAPP_PLAYBACK_UNPACED=1 lifts the app's pace guard in an automation run, and the
    # smoke runs with -DropFrameMode off, so every frame is rendered and presented as fast as the pipeline allows). Absent: nothing is
    # set and the emitted job is the text it was before this parameter.
    [switch]$Unpaced,
    # VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1: the #680 prep pointwise fast path's kill switch (MLVAPP_DISABLE_PREP_POINTWISE_FAST=1: the app
    # runs the reference loop), so one staged build measures the fast path on and off. Absent: nothing is set and the emitted job is the text it
    # was before this parameter.
    [switch]$DisablePrepPointwiseFast,
    # PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1: the #397 bisect switch that sends drop-frame-on prep work through the move deque instead of master's conflated
    # slot (MLVAPP_PLAYBACK_PREP_CONFLATED_MOVE=1; the app reads it as set-and-not-0), so one staged build measures both queues. The OFF arm is this switch
    # absent: nothing is set and the emitted job is the text it was before this parameter.
    [switch]$PrepConflatedMove,
    # HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: the deferred retained-token release's kill switch (MLVAPP_GPU_RECON_RELEASE_DEFERRED=0: the
    # GUI thread's slot release waits for the recon backend mutex, as before r7), the isolation arm of a same-binary A/B. Absent: nothing is set and the
    # emitted job is the text it was before this parameter.
    [switch]$DisableReconReleaseDeferred,
    # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r1: the posted due wake (MLVAPP_PLAYBACK_DUE_WAKE_DELIVERY=post: PostMessageW, byte for byte the
    # delivery before r1), the isolation arm of a same-binary A/B against the sent wake. Absent: nothing is set and the emitted job is the text it was
    # before this parameter.
    [switch]$DueWakeDeliveryPost,
    # VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 r1: four window-state toggles driven MID-PLAY (MLVAPP_GUI_SMOKE_MID_PLAY_WINDOW_TOGGLES=
    # fs_on@4000,fs_off@8000,restore@12000,maximize@16000), WINDOWED legs only (the app refuses it otherwise). Adds the env at the same env-list site and
    # the windowToggles* scalars to the success summary, only when asked; absent: the emitted job is the text it was before this parameter.
    [switch]$MidPlayWindowToggles,
    # CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the asymmetric playback OpenMP team partition (MLVAPP_PLAYBACK_RECON_OMP_THREADS=<r> and
    # MLVAPP_PLAYBACK_PREP_OMP_THREADS=<p> in the app's env list). Both or neither; 0 (the default) passes nothing and the emitted job is the text it was
    # before these parameters.
    [ValidateRange(0, 20)][int]$ReconOmpThreads = 0,
    [ValidateRange(0, 20)][int]$PrepOmpThreads = 0,

    # PLAYBACK-SCOPES-OPTION-1: the live scope the smoke forces on (the smoke runner's -Scope -> the app's --scope, which also shows the
    # edit area). '' or 'none' (the default) keeps -Scope none: the emitted job is the text it was before this parameter.
    [ValidateSet('', 'none', 'histogram', 'waveform', 'parade', 'vectorscope')]
    [string]$Scope = '',

    # PLAYBACK-SCOPES-OPTION-1: the app's playback scope throttle base interval (MLVAPP_PLAYBACK_SCOPE_INTERVAL_MS; 0 = every presented
    # frame when the render is fast). -1 (the default) sets nothing: the emitted job is the text it was before this parameter.
    [ValidateRange(-1, 1000)][int]$ScopeIntervalMs = -1,

    # PLAYBACK-SCOPES-OPTION-1 r4 (PSO-01): the app's "Scopes During Playback" mode for the run (MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK,
    # honoured only in an automation run such as this smoke). A scope leg on a Hide-default build must ask, or it measures Hide.
    # '' (the default) sets nothing: the emitted job is the text it was before this parameter.
    [ValidateSet('', 'hide', 'throttled', 'live')]
    [string]$ScopesDuringPlayback = '',

    # BACHELOR-CORE-PARTITION-AB-1: the core-partition A/B. All five are opt-in; with every one unset the emitted job is the text it was
    # before them. -BenchAffinityMask pins the MEASURED smoke launch (and so MLVApp, which inherits its parent's mask) to those logical
    # CPUs; -PartitionLoadMask/-PartitionLoadThreads run an MLV-owned synthetic memory load on those CPUs while MLVApp is alive;
    # -CorePartitionTelemetry starts one bounded helper (affinity -CorePartitionHelperMask, BelowNormal) that records topology, the app's
    # observed affinity and per-CPU counters, and publishes core-partition.json plus summary scalars. Masks are '0x' + 1..5 hex digits.
    [string]$BenchAffinityMask = '',
    [string]$PartitionLoadMask = '',
    [int]$PartitionLoadThreads = 0,
    [switch]$CorePartitionTelemetry,
    [string]$CorePartitionHelperMask = '',

    # CUDA-HEADROOM-UTIL-SAMPLER-1: an opt-in utilisation sampler around the MEASURED smoke launch: nvidia-smi every 250 ms into gpu-util.csv (on a
    # cpu leg only when the dGPU already reads D0) and a bounded BelowNormal CPU sampler every 1 s into cpu-util.csv, both published, plus summary
    # scalars. FAIL OPEN: never an exit code or a verdict. Absent: the emitted job is the text it was before this parameter.
    [switch]$UtilSample,

    # VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1: the app's playback worker-thread cap for the run, forwarded as the smoke runner's EXISTING -Threads <n> (the
    # runner sets MLVAPP_PLAYBACK_MAX_THREADS=<n> for the app and records playbackMaxThreads in its result.json). 0 (the default) passes nothing: the
    # emitted job is the text it was before this parameter.
    [ValidateRange(0, 20)][int]$PlaybackMaxThreads = 0
)

$ErrorActionPreference = 'Stop'

# DUAL-VENUE-EVIDENCE-1 (C1). The venue-keyed agent root and scratch root. 'bachelor' never reads
# the table (its values ARE today's literals, and the test suite pins venues.json to them), so the
# default path performs no extra I/O and stays byte-identical; 'ultra-magnus' reads it.
$DefaultAgentRoot = 'C:\mlvtmp\mlv-agent'
$DefaultScratchRoot = 'C:\mlvtmp'
function Get-DualVenueEntry([string]$VenueName) {
    $tablePath = if ([string]::IsNullOrWhiteSpace($VenueTablePath)) { Join-Path $PSScriptRoot '..\dual-venue\venues.json' } else { $VenueTablePath }
    if (-not (Test-Path -LiteralPath $tablePath -PathType Leaf)) {
        throw 'DUAL_VENUE_TABLE_MISSING the venue table (tools/profiling/dual-venue/venues.json) was not found'
    }
    $table = [IO.File]::ReadAllText($tablePath) | ConvertFrom-Json
    $entry = $table.venues.$VenueName
    if ($null -eq $entry) { throw "DUAL_VENUE_UNKNOWN_VENUE the venue table has no entry for '$VenueName'" }
    $entry
}
$venueAgentRoot = $DefaultAgentRoot
$venueScratchRoot = $DefaultScratchRoot
$venueExpectedHost = 'BACHELOR'
$agentRootWasBound = $PSBoundParameters.ContainsKey('AgentRoot')
# LOOK-ASSIST-FLAVOR-DISTINCT-1 r7: the audition default and the canonical LookFlavor check moved below the owner-id decision (see there).
function Resolve-DualVenueRoots {
    if ($Venue -eq 'bachelor') { return }
    $entry = Get-DualVenueEntry -VenueName $Venue
    $script:venueAgentRoot = [string]$entry.agentRoot
    $script:venueScratchRoot = [string]$entry.scratchRoot
    $script:venueExpectedHost = [string]$entry.expectedHost
    # The scratch root is baked into single-quoted literals and is a deletion boundary
    # (Remove-AttrCudaTree -TrustedRoot): same allowlist as -AgentRoot, and the agent root must sit under it.
    if ($script:venueScratchRoot -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$' -or $script:venueAgentRoot -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$' -or
        -not $script:venueAgentRoot.StartsWith($script:venueScratchRoot + '\', [StringComparison]::OrdinalIgnoreCase) -or
        $script:venueExpectedHost -notmatch '^[A-Za-z0-9-]+$') {
        throw 'DUAL_VENUE_TABLE_INVALID the venue table entry has a root or host outside the allowlist, or the agent root is not under the scratch root'
    }
    if (-not $script:agentRootWasBound) { $script:AgentRoot = $script:venueAgentRoot }
}

# --- ATTR3-FOOTAGE-BIND-1 PR-B: resolve an owner-clip id, generator-side only -----------------
# Mirrors attr3-footage-presence-job.ps1's own resolver invocation (PR-A): the resolver runs as a
# CHILD PROCESS that writes paths only into a private --emit-json temp file; this generator reads
# it IN-PROCESS (never Write-Output-ing its content) and deletes it in a `finally` before
# returning. A real footage path may flow only through process memory or through a file a child
# process writes -- never into a tool call or onto this generator's own stdout. This is the
# generator's ONLY path to obtaining parts for an owner id: there is no parameter that skips it.
$OwnerPartPathPattern = '^[A-Za-z]:(?:/[A-Za-z0-9_.-]+)+$'

function Resolve-AttrCudaOwnerPython {
    <#
    .SYNOPSIS
    Prefer `python.exe` only after proving it is Python 3; else fall back to the `py` launcher
    pinned to -3. Mirrors attr3-footage-presence-job.ps1's own interpreter probe.
    #>
    $python = Get-Command python.exe -ErrorAction SilentlyContinue
    if ($null -ne $python) {
        $major = @(& $python.Source -c 'import sys; print(sys.version_info[0])' 2>$null)
        if ($LASTEXITCODE -eq 0 -and $major.Count -eq 1 -and $major[0] -eq '3') {
            return [pscustomobject]@{ Exe = $python.Source; PrefixArgs = @() }
        }
    }
    $pyLauncher = Get-Command py.exe -ErrorAction SilentlyContinue
    if ($null -ne $pyLauncher) {
        return [pscustomobject]@{ Exe = $pyLauncher.Source; PrefixArgs = @('-3') }
    }
    throw 'PLAYBACK_ATTR3_OWNER_NO_PYTHON no Python 3 interpreter is available to resolve an owner-clip id'
}

function Resolve-AttrCudaOwnerClipParts {
    <#
    .SYNOPSIS
    Resolve an owner-clip id to its baked-for-embedding parts (index/pathBase64/length/sha256
    ordered by index), or throw with the resolver's own typed refusal. The resolver script is
    located relative to THIS generator's own checkout ($PSScriptRoot), independent of -RepoRoot
    (which may point at a throwaway repo in a test): the tool itself always ships with the real
    checkout, while -RepoRoot only selects which repo's frozen spec ref is resolved against.
    #>
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)][string]$ClipId,
        [Parameter(Mandatory = $true)][string]$RepoRoot
    )

    $resolverPath = Join-Path $PSScriptRoot '..\..\gates\resolve_consented_clip.py'
    if (-not (Test-Path -LiteralPath $resolverPath -PathType Leaf)) {
        throw "PLAYBACK_ATTR3_OWNER_RESOLVER_MISSING resolver not found at $resolverPath"
    }
    $resolverPath = (Resolve-Path -LiteralPath $resolverPath).Path
    $py = Resolve-AttrCudaOwnerPython

    $emitPath = Join-Path ([IO.Path]::GetTempPath()) ("playback-attr-3-cuda-owner-resolve-$([guid]::NewGuid().ToString('N')).json")
    try {
        $resolverArgs = @($py.PrefixArgs) + @($resolverPath, '--clip-id', $ClipId, '--repo-root', $RepoRoot, '--emit-json', $emitPath)
        $summaryLines = @(& $py.Exe @resolverArgs 2>&1)
        $resolverExit = $LASTEXITCODE
        if ($resolverExit -ne 0) {
            # $summaryLines is the resolver's own path-free JSON summary line (its CLI contract
            # never prints a part path), so folding it into this message is safe.
            throw "PLAYBACK_ATTR3_OWNER_RESOLVE_REFUSED clip '$ClipId' was refused by the resolver (exit $resolverExit): $($summaryLines -join ' ')"
        }
        if (-not (Test-Path -LiteralPath $emitPath -PathType Leaf)) {
            throw 'PLAYBACK_ATTR3_OWNER_EMIT_MISSING resolver exited 0 but wrote no --emit-json file'
        }
        $emitBytes = [IO.File]::ReadAllBytes($emitPath)
    } finally {
        if (Test-Path -LiteralPath $emitPath) { Remove-Item -LiteralPath $emitPath -Force }
    }

    $resolved = [Text.Encoding]::UTF8.GetString($emitBytes) | ConvertFrom-Json
    if ($resolved.clipId -cne $ClipId) {
        throw "PLAYBACK_ATTR3_OWNER_CLIP_ID_MISMATCH resolver emitted clipId '$($resolved.clipId)' for requested '$ClipId'"
    }
    $rawParts = @($resolved.parts)
    if ($rawParts.Count -eq 0) {
        throw "PLAYBACK_ATTR3_OWNER_NO_PARTS resolver returned zero parts for '$ClipId'"
    }

    # Structural check on each part's path, in addition to the resolver's own content
    # cross-check: a drive letter, colon, then forward-slash-separated segments of letters,
    # digits, underscore, dot and hyphen -- the exact shape of the real consented-part paths in
    # tools/gates/output-budget.json. Defense in depth, not the injection-safety mechanism (the
    # base64 embedding below is): this refuses a shape the base64 route would have accepted.
    @($rawParts | Sort-Object { [int]$_.index } | ForEach-Object {
        $path = [string]$_.path
        if ($path -notmatch $OwnerPartPathPattern) {
            throw "PLAYBACK_ATTR3_OWNER_PART_PATH_INVALID part $($_.index) does not match the owner footage path allowlist (drive letter, colon, forward-slash segments)"
        }
        $sha = ([string]$_.sha256).ToLowerInvariant()
        if ($sha -notmatch '^[0-9a-f]{64}$') {
            throw "PLAYBACK_ATTR3_OWNER_PART_SHA_INVALID part $($_.index) sha256 is not 64 hex characters"
        }
        # Each part's path travels ONLY as base64 of its UTF-8 bytes from here on -- never as an
        # interpolated literal (see Attr3FootagePresenceJob.psm1's header for why).
        [ordered]@{
            index = [int]$_.index
            pathBase64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($path))
            length = [int64]$_.length
            sha256 = $sha
        }
    })
}

# ATTR3-FIXTURE-REHEARSAL-1: the literal allowlist the ValidatePattern above also enforces,
# restated here so the fixtureRehearsal flag is decided by an exact membership test rather
# than by re-deriving it from the regex. A fixture run must be unmistakable in its own
# artifacts, so this flag is baked into the job body and never inferred by the job at runtime.
$FixtureClipIds = @('tiny_dual_iso', 'large_dual_iso')
$isFixtureRehearsal = $FixtureClipIds -ccontains $ClipId
$fixtureRehearsalLiteral = if ($isFixtureRehearsal) { '$true' } else { '$false' }

# CUDA-PLAYBACK-CONTACT-SHEET-1: baked the same way fixtureRehearsalLiteral is above --
# a plain bool/int literal substituted into the template, never caller text.
$contactSheetEnabledLiteral = if ($ContactSheet) { '$true' } else { '$false' }
$contactSheetFrameCountLiteral = [string]$ContactSheetFrames
$contactSheetPairedSeekLiteral = if ($ContactSheet -and $ContactSheetPairedSeek) { '$true' } else { '$false' }

# ATTR3-FIXTURE-STAGE-1. The compound suffix the two tracked fixtures carry is never spelled
# as one literal token anywhere in this file: a token ending in it trips this repository's own
# NA-4 PreToolUse gate, even in source text that names no real clip, so it is composed here.
$FixtureClipExtension = '.' + 'mlv'

# --- owner/fixture-clip FLAG refusals FIRST (round 3, STRUCTURAL): pure parameter checks only,
#     no I/O of any kind -- no Import-Module, no Get-AttrCudaEmbeddedFunctionSource, no git, no
#     Test-Path, not even $RepoRoot resolved yet. Round 2 already proved a resolver refusal must
#     surface before an unrelated SourceCommit/PresentMon/closure failure; round 3 goes one step
#     further -- a caller who passes BOTH a bogus -RepoRoot and a refused -ClipPath for an owner
#     id must see PLAYBACK_ATTR3_CLIPPATH_REFUSED, never a RepoRoot error that only fires first
#     because RepoRoot resolution used to sit ahead of this classification in the file. -------
# ATTR3-FOOTAGE-BIND-1 PR-B round 6 (astra major): the owner arm's -AgentRoot shape check no
# longer lives in this if/else at all -- round 5 nested it inside the else branch, after the
# owner arm's own -FixtureSha256/-ClipPath refusals, but STILL ahead of $RepoRoot resolution and
# the resolver call below. -AgentRoot is never used to reach the resolver (only -ClipId and the
# resolved -RepoRoot are), so a malformed -AgentRoot was still the first thing to throw for an
# owner id whose -RepoRoot would otherwise have produced a resolver refusal -- the complete
# owner-id decision is flag refusals, THEN RepoRoot resolution (the resolver needs it), THEN the
# resolver call and its own typed refusal; -AgentRoot validation is unrelated to that decision and
# now runs strictly after it, alongside "everything else" below. The fixture arm is UNCHANGED: it
# still validates -AgentRoot first, before using it to derive -ClipPath, so it keeps its own
# order (never echoing the value, for the same reason the ClipPath refusal never does).
if ($isFixtureRehearsal) {
    Resolve-DualVenueRoots
    if ($AgentRoot -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$') {
        throw 'PLAYBACK_ATTR3_AGENTROOT_INVALID -AgentRoot contains characters outside the allowlist'
    }
    if ($FixtureSha256 -notmatch '^[0-9a-f]{64}$') {
        throw "PLAYBACK_ATTR3_FIXTURE_SHA_REQUIRED -FixtureSha256 must be 64 lowercase hex for a fixture id ('$ClipId'); got '$FixtureSha256'"
    }
    if ([string]::IsNullOrWhiteSpace($ClipPath)) {
        # [IO.Path]::Combine, not Join-Path: this runs on the VM for a venue whose drive (UM's G:) does not exist here.
        $ClipPath = [IO.Path]::Combine([IO.Path]::Combine($AgentRoot, 'cache'), ($ClipId + $FixtureClipExtension))
    }
    if ($ClipPath -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$') {
        throw "PLAYBACK_ATTR3_CLIPPATH_INVALID -ClipPath contains characters outside the allowlist: '$ClipPath'"
    }
} else {
    # ATTR3-FOOTAGE-BIND-1 PR-B round 6 (sol minor): flag PRESENCE is refused, not flag
    # TRUTHINESS -- $PSBoundParameters.ContainsKey() so an owner id with an explicitly bound
    # empty -FixtureSha256/-ClipPath (e.g. -ClipPath '') is refused too, matching this file's own
    # documented "refused outright" contract instead of being silently read as omission.
    if ($PSBoundParameters.ContainsKey('FixtureSha256')) {
        throw "PLAYBACK_ATTR3_FIXTURE_SHA_REFUSED -FixtureSha256 is refused for an owner clip id ('$ClipId')"
    }
    if ($PSBoundParameters.ContainsKey('ClipPath')) {
        throw "PLAYBACK_ATTR3_CLIPPATH_REFUSED -ClipPath is refused for an owner clip id ('$ClipId'): the footage path is resolved through tools/gates/resolve_consented_clip.py, never typed by a caller"
    }
    Resolve-DualVenueRoots
}

# --- RepoRoot resolution: the ONE I/O statement before the resolver call, wrapped so a failure
#     throws a fixed token WITHOUT echoing the caller-supplied value (round 3, STRUCTURAL) -- a
#     bogus -RepoRoot used to surface Resolve-Path's own error text, which echoes the raw value
#     verbatim, ahead of every owner/fixture check below it in the old ordering. ---------------
# ATTR3-FOOTAGE-BIND-1 PR-B round 4: the DEFAULT itself is computed here too, never at
# parameter-bind time (see the comment above -RepoRoot's own declaration). Join-Path is pure
# string composition with no filesystem access, so this adds no I/O ahead of the Resolve-Path
# call immediately below it.
if ([string]::IsNullOrWhiteSpace($RepoRoot)) {
    $RepoRoot = Join-Path $PSScriptRoot '..\..\..'
}
try {
    $RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path
} catch {
    throw 'PLAYBACK_ATTR3_REPOROOT_INVALID -RepoRoot does not resolve to an existing path'
}

# ATTR3-FOOTAGE-BIND-1 PR-B (round 1): an owner-clip id is RESOLVED right here -- before the
# smoke-runner closure resolution, before any build-manifest work, before the SourceCommit/
# PresentMon provenance checks below, and (round 3) before Import-Module and the embedded-
# function extraction -- so a resolver refusal always surfaces on its own, never masked by an
# unrelated closure, build-manifest, provenance or I/O-adjacent failure that would also have
# fired had the code reached that far.
$ownerPartsForJob = $null
if (-not $isFixtureRehearsal) {
    $ownerPartsForJob = @(Resolve-AttrCudaOwnerClipParts -ClipId $ClipId -RepoRoot $RepoRoot)
}
$ownerPartsJson = ''
if (-not $isFixtureRehearsal) {
    $ownerPartsJson = $ownerPartsForJob | ConvertTo-Json -Compress -Depth 5
    if ($ownerPartsForJob.Count -eq 1) { $ownerPartsJson = "[$ownerPartsJson]" }
}

# PLAYBACK-CLIP-LENGTH-ENFORCE-1: refuse at GENERATION time, with the runner's own typed verdict
# (one shared implementation), when the clip's known length cannot cover the play window. A fixture
# id's length is read from its TRACKED header under -RepoRoot (52 bytes, never the footage); an owner
# clip's bytes are never opened by this generator and the resolver records no frame count, so the
# owner arm is enforced by the same gate inside the emitted job's run-release-gui-smoke.ps1 call,
# which reads the clip's header at the venue before anything launches.
. (Join-Path $PSScriptRoot '..\gui-smoke-length-gate.ps1')
if ($isFixtureRehearsal) {
    $fixtureHeaderPath = Join-Path $RepoRoot ('tests' + [IO.Path]::DirectorySeparatorChar + 'fixtures' + [IO.Path]::DirectorySeparatorChar + 'clips' + [IO.Path]::DirectorySeparatorChar + $ClipId + $FixtureClipExtension)
    $fixtureLengthGate = Test-GuiSmokeClipLength -Path $fixtureHeaderPath -WindowSeconds $PlaySeconds
    if ($fixtureLengthGate.verdict -ne 'OK') {
        throw "PLAYBACK_ATTR3_$($fixtureLengthGate.message)"
    }
}

# ATTR3-FOOTAGE-BIND-1 PR-B round 6 (astra major): the owner arm's -AgentRoot shape check runs
# HERE -- after the complete owner-id decision (flag refusals, RepoRoot resolution, the resolver
# call and its own typed refusal) -- never before it. -AgentRoot plays no part in reaching the
# resolver; it is used only below, to build the __AGENT_ROOT__ substitution baked into the
# emitted job. Never echoes the value, same as every other path-shaped parameter's refusal.
if (-not $isFixtureRehearsal) {
    if ($AgentRoot -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$') {
        throw 'PLAYBACK_ATTR3_AGENTROOT_INVALID -AgentRoot contains characters outside the allowlist'
    }
}

# Owner audition (2026-11-29, Layi: "Let future benchmarks use the alexa look so i can audition it over the coming days"):
# a LOOK leg (-ForceLookAssist) that names no -LookFlavor runs the ARRI Alexa flavor. NOT a shipping default; the app's own
# default (shipping-defaults.json m_lookAssistFlavor) is unchanged. To switch back, set this to 'classic'.
$auditionLookFlavor = 'alexa'
if ($ForceLookAssist -and -not $PSBoundParameters.ContainsKey('LookFlavor')) { $LookFlavor = $auditionLookFlavor }
# LOOK-ASSIST-FLAVOR-DISTINCT-1 r2 (sol r1c A2, r2 A1): ValidateSet binds any letter case (-LookFlavor ALEXA) and, comparing
# linguistically, ignores format characters (ALEXA + U+200B / U+00AD / U+FEFF), while the app selects its one lowercase
# spelling exactly and the job compares ordinally (-ceq). The bound flavor is replaced by the ValidateSet member it equals
# ordinally, ignoring case only; anything else is refused. The env var, the summary's lookFlavor and lookFlavorHonored then
# all carry the spelling the app reports.
# r4: the names are a literal copy of the ValidateSet above (LookFlavorSpellingIsCanonicalTests holds the two equal, in order), not
# read back through $MyInvocation: that is a session root to the spliced-body scan, which then cannot bind any splice in this file.
# r7 (hosted CI red on 74d6c336): this check runs HERE, after the owner/fixture flag refusals, RepoRoot resolution, the resolver
# call and the owner arm's AgentRoot check, never ahead of them. FirstThrowCapableStatementAstTests holds the owner-footage
# PLAYBACK_ATTR3_CLIPPATH_REFUSED block as the first statement that can throw (a consent guard), and OwnerDecisionOrderingAstTests
# holds the rest of the owner-id decision order; a flavor refusal must not mask any of them. Nothing above this line reads $LookFlavor.
$lookFlavorNames = @('classic', 'cinematic', 'film', 'vision50d', 'alexa')
$lookFlavorCanonical = @($lookFlavorNames | Where-Object { [string]::Equals([string]$_, $LookFlavor, [StringComparison]::OrdinalIgnoreCase) })
if ($lookFlavorCanonical.Count -ne 1) { throw "LOOK_FLAVOR_NOT_CANONICAL -LookFlavor '$LookFlavor' is not one of $($lookFlavorNames -join ', ') (ordinal, ignoring case only)" }
$LookFlavor = [string]$lookFlavorCanonical[0]

# --- only now: Import-Module and the embedded-function extraction, and everything else --------
# The owner/fixture decision above never needed either: Resolve-AttrCudaOwnerClipParts is
# self-contained (a child-process call plus pure parsing), so moving these two statements past it
# costs nothing and removes them from the set of things a CLIPPATH/REPOROOT refusal could ever be
# masked by. The emitted job runs on a host with no checkout, so it cannot Import-Module: the
# verification functions are spliced into its text VERBATIM at generation time. The test suite
# executes the module copy, so the code under test is the code that runs on Bachelor.
Import-Module (Join-Path $PSScriptRoot 'AttrCudaArtifacts.psm1') -Force
$embeddedFunctions = Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Assert-AttrCudaBuildManifest',
    'Resolve-AttrCudaSmokeRunLog',
    'Get-AttrCudaLastEligibilityLine',
    'Get-AttrCudaEligibilityVerdict',
    'Assert-AttrCudaWritableFileSlot',
    'Test-AttrCudaPathIsReparsePoint',
    'Get-AttrCudaClosureDirectoryMismatch',
    'Publish-AttrCudaText',
    # CUDA-PLAYBACK-CONTACT-SHEET-1 r1b: writes the embedded composer script's decoded bytes
    # to a file under $Work before it is invoked -- the byte-array counterpart of
    # Publish-AttrCudaText, for a payload that arrived base64-decoded rather than copied.
    'Publish-AttrCudaBytes',
    # CUDA-PLAYBACK-CONTACT-SHEET-1 r1d: quotes a Start-Process -ArgumentList element that may
    # contain a space (the composer's --host/--gpu values) -- see its own header.
    'ConvertTo-AttrCudaQuotedProcessArgument',
    # CUDA-PLAYBACK-CONTACT-SHEET-2 round 2: was defined inline in this template until the
    # PRESENTMON-HARNESS-ROBUSTNESS-2 merge's test_every_called_attrcuda_command_is_defined_in_
    # the_real_embedded_text required every -AttrCuda-named call in the template to come from
    # this splice instead -- see its own header in AttrCudaArtifacts.psm1.
    'Publish-AttrCudaContactSheetRawCaptures',
    'Publish-AttrCudaFileCopy',
    # DVE-PRESENTMON-EVIDENCE-1: PresentMon's captured stdout / stderr (bounded) and its CSV-existence record, published after the stop.
    'Publish-AttrCudaBoundedTextCopy',
    'Publish-AttrCudaPresentMonCaptureEvidence',
    'Publish-AttrCudaFileMove',
    'New-AttrCudaDirectory',
    'Assert-AttrCudaNoLinkBelowRoot',
    'Remove-AttrCudaTree',
    # OWNER-FOOTAGE-NO-HARDLINK-1: Remove-AttrCudaTree reads each file's live link count through
    # Get-AttrCudaFileId, and the view cleanup deletes only through Remove-AttrCudaFileById (the
    # identity-checked primitive); both need the one native type Initialize-... defines.
    'Initialize-AttrCudaFileIdNative',
    # UM-PRESENTMON-STOP-2 r2: Start-PresentMonCapture waits on it for verified trace readiness (Win32 via
    # Add-Type in the module, like Initialize-AttrCudaFileIdNative, never in this scanned template).
    'Test-AttrCudaPresentMonTraceReady',
    'ConvertTo-AttrCudaFileIdObject',
    'Get-AttrCudaFileId',
    'Remove-AttrCudaFileByProof',
    'Remove-AttrCudaFileById',
    # OWNER-FOOTAGE-NO-HARDLINK-1 round 2: the creator-recorded ownership journal. Every view entry
    # and probe file is journalled from its creating handle; Remove-AttrCudaTree -OwnedJournal
    # deletes only what the journal names (OWNER-FOOTAGE-NO-HARDLINK-2: the journal is MANDATORY there,
    # and Read-AttrCudaOwnedJournal / Get-AttrCudaOwnershipProof are how it is read and resolved).
    'Add-AttrCudaOwnedRecord',
    'Read-AttrCudaOwnedJournal',
    'Get-AttrCudaOwnershipProof',
    # ATTR3-FOOTAGE-BIND-1 PR-B: the owner-clip content gate. Test-AttrCudaFootagePart is the
    # SAME function Attr3FootagePresenceJob.psm1 embeds for its own probe -- one definition,
    # spliced verbatim into both, never two copies that can drift apart.
    'Read-AttrCudaBase64Payload',
    # BACHELOR-OWNER-CLIP-STAGE-STALL-1: the one large-block reader every hash in this job goes
    # through (Get-Sha, the owner identity check, the fixture check) and the trace writer every
    # pre-launch step reports to. Test-AttrCudaFootagePart calls both by name.
    'Add-AttrCudaTraceLine',
    'Get-AttrCudaFileSha256Blocks',
    'Test-AttrCudaFootagePart',
    'ConvertTo-AttrCudaUtf8String',
    # CUDA-PERF-DISPLAY-IDENTITY-HARNESS-1: the PresentMon post-step's own safety boundary --
    # parses, clips to the playback window, groups by (ProcessID, SwapChainAddress), and returns a
    # typed PRESENTMON_UNAVAILABLE/DISPLAY_ASLEEP refusal instead of an uncaught throw. See its own
    # header in AttrCudaArtifacts.psm1.
    'Get-AttrCudaPresentMonDisplayReport',
    # PRESENTMON-HARNESS-ROBUSTNESS-2: sanitizes free-form reason text before it is embedded in a
    # RESULT= stdout line's quoted REASON="..." field -- see its own header in AttrCudaArtifacts.psm1.
    'ConvertTo-AttrCudaResultLineSafeText',
    # PRESENTMON-HARNESS-ROBUSTNESS-2 r1c (sol PRE-REVIEW #2 BLOCKER): the sufficiency gate's two
    # coverage-arm helpers, called by the emitted template's PresentMon status block below but
    # missing from this list -- every otherwise-successful leg hit CommandNotFoundException on a
    # host with no checkout/Import-Module before publishing presentMonStatus. Both are self-
    # contained (no calls to other AttrCuda functions), so no further names are needed.
    'Get-AttrCudaAppSwapTelemetry',
    'Get-AttrCudaTemporalCoverage',
    # CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: the DISPLAY_ASLEEP override's app-side
    # foreground/fullscreen confirmation -- self-contained (no calls to other AttrCuda
    # functions), like the two above it.
    'Get-AttrCudaForegroundVerification',
    # CUDA-PERF-DISPLAY-WAKE-1/2: wakes the display from the interactive session before this leg
    # launches MLVApp, holds it awake for the leg, and keeps nudging periodically for the whole
    # leg (SetThreadExecutionState alone does not stop the screen saver) -- see their own header in
    # AttrCudaArtifacts.psm1. All twelve call Register-.../Get-AttrCudaScreensaver*/
    # Wait-AttrCudaScreensaverDismissed/Invoke-AttrCudaInputDesktopNudge internally, so all twelve
    # must be embedded together.
    'Register-AttrCudaDisplayWakeNativeMethods',
    'Get-AttrCudaScreensaverRunning',
    'Get-AttrCudaScreensaverTimeoutSeconds',
    'Get-AttrCudaScreensaverActive',
    # CUDA-PERF-DISPLAY-WAKE-2 round 1c: SPI_GETSCREENSAVESECURE (gates every dismiss attempt) and
    # the OpenInputDesktop/SetThreadDesktop dedicated-thread nudge Start-AttrCudaDisplayWake
    # dispatches to when the screen saver is already running and not secure.
    'Get-AttrCudaScreensaverSecure',
    # CUDA-PERF-DISPLAY-WAKE-3 round 3: the bounded after-dismiss poll Start-AttrCudaDisplayWake
    # calls instead of a single immediate Get-AttrCudaScreensaverRunning read.
    'Wait-AttrCudaScreensaverDismissed',
    'Invoke-AttrCudaInputDesktopNudge',
    'Start-AttrCudaDisplayWake',
    'Stop-AttrCudaDisplayWake',
    'Start-AttrCudaDisplayWakeKeepAlive',
    # CUDA-PERF-DISPLAY-WAKE-3 round 1: the keep-alive's own non-throwing health read, checked
    # before the smoke launch and again at the start of the measured interval (see the template
    # body below).
    'Get-AttrCudaDisplayWakeKeepAliveHealth',
    'Stop-AttrCudaDisplayWakeKeepAlive',
    # CUDA-PERF-DISPLAY-WAKE-4 round 1d (sol PRE-REVIEW #2 BLOCKER): Start-AttrCudaDisplayWakeKeepAlive's
    # own loop calls this by name (Get-Command, resolved from whatever is defined in this flat
    # script's own scope) every tick -- omitted here, Get-Command could not find it on a host with no
    # checkout/Import-Module, so keep-alive setup recorded a setupError and the health gate failed
    # every leg.
    'Invoke-AttrCudaBoundedProbe',
    # UM-DISPLAY-SELECT-AND-LOG-1 round 2b: the venue-quiescence gate now reads busy TIME
    # (\Processor(_Total)\% Processor Time), not frequency-scaled utility (LoadPercentage),
    # and publishes the top CPU-seconds consumers as evidence on both the pass and refusal
    # paths. See these functions' own headers in AttrCudaArtifacts.psm1.
    'Get-AttrCudaQuiescenceSample',
    'Get-AttrCudaProcessCpuSnapshot',
    'Get-AttrCudaTopCpuProcesses',
    # UM-DISPLAY-SELECT-AND-LOG-1 item 2: the Windows-API display inventory, the venue/expected-
    # resolution classifier, the three-state degraded verdict, and the parser for the app's own
    # gui_smoke.display_screen/display_target/window_placement lines. See these functions' own
    # headers in AttrCudaArtifacts.psm1.
    'Get-AttrCudaWindowsDisplayInventory',
    'Get-AttrCudaMeasurementVenue',
    'Resolve-AttrCudaPreferredDisplay',
    'Get-AttrCudaDisplayDegradedState',
    'Get-AttrCudaGuiSmokeDisplaySelection',
    # DISPLAY-SMOKE-FAILED-LOG-PRESERVE-1: locates the display log a FAILED smoke run left behind
    # (no result.json) and parses it with the shared parser; calls Get-AttrCudaGuiSmokeDisplaySelection.
    'Find-AttrCudaFailedSmokeDisplayLog',
    # PLAYBACK-CLIP-LENGTH-ENFORCE-3: the receipt oracle (source_advanced >= required_source_frames, native pace, no wrap).
    'Get-AttrCudaSourceFramesVerdict'
)
# ATTR3-FOOTAGE-BIND-1 PR-B round 4b: the private verified-part directory (one view entry per
# verified part -- since OWNER-FOOTAGE-NO-HARDLINK-1 a symbolic link or a byte copy, never a hard
# link -- under a neutral name derived from its index, so nothing downstream -- the smoke
# runner's own sibling glob, the app's own continuation-part walk or sidecar -- ever sees the
# owner's real directory) moved OUT of AttrCudaArtifacts.psm1 into AttrCudaOwnerFootage.psm1: that
# shared module is embedded by every PLAYBACK-ATTR-3-CUDA build-route script (assemble/stage/
# DLL-pair), none of which has any business knowing footage exists (NoFootageTokensTests, in
# tools/repo_hygiene/test_playback_attr_3_cuda_split_route.py). This generator -- the owner-clip
# attribution job, not in that test's NEW_SCRIPTS list -- is the only caller that still embeds
# them, extracted from the new module by the SAME Get-AttrCudaEmbeddedFunctionSource this file
# already imports, pointed at a different -ModulePath.
$embeddedFunctions = $embeddedFunctions + "`r`n`r`n" + (Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'AttrCudaOwnerFootage.psm1') -Name @(
    'Get-AttrCudaOwnerFootageNeutralName',
    'Assert-AttrCudaOwnerPartsNaming',
    'New-AttrCudaFileSymlink',
    'Test-AttrCudaSymlinkCapability',
    'Open-AttrCudaReadOnlyHandle',
    'Assert-AttrCudaOwnerFootageCopySpace',
    'New-AttrCudaOwnerFootageView',
    'Assert-AttrCudaOwnerFootageViewsIntact',
    # BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f: the runner's carried-identity file (see its header).
    'New-AttrCudaVerifiedClipBinding',
    'Clear-AttrCudaOwnerFootageLeftovers',
    'Close-AttrCudaOwnerFootageWorkspace'
))

# --- resolve provenance locally, BEFORE the job ever touches Bachelor -------------
# (round 2: moved here, AFTER the owner/fixture decision above -- see that block's comment.)
& git -C $RepoRoot cat-file -e "$SourceCommit^{commit}" 2>$null
if ($LASTEXITCODE -ne 0) {
    throw "SourceCommit is not a commit known to the local repo at $RepoRoot : $SourceCommit"
}
$llrawprocBlobId = (& git -C $RepoRoot rev-parse "${SourceCommit}:${LlrawprocRelativePath}").Trim()
if ($LASTEXITCODE -ne 0 -or $llrawprocBlobId -notmatch '^[0-9a-f]{40}$') {
    throw "Could not resolve a blob id for $LlrawprocRelativePath at $SourceCommit"
}
if ($PresentMonSha256 -notmatch '^[0-9A-Fa-f]{64}$') {
    throw "PresentMonSha256 is not a 64-hex sha256: $PresentMonSha256"
}

# ATTR3-SMOKE-RUNNER-DEPS-1 round 3 (NARROW BY REDESIGN): the runner is not standalone -- it
# dot-sources gui-smoke-screenshot-provenance.ps1, provenance-stamp.ps1, (since
# ATTR3-VISUAL-QUALITY-EVIDENCE-1 round 2) gui-smoke-color-artifact-scan.ps1, and (since
# CUDA-S4-TEXTURE-ROUTE-CLAMP-1 round 2) gui-smoke-gpu-texture-route-validation.ps1, and imports
# gui-smoke-process-boundary.psm1, all resolved through $PSScriptRoot at runtime. Staging the
# runner alone (ATTR3-SMOKE-RUNNER-PIN-1) left Bachelor unable to launch it at all: the runner
# died at its own dot-source line, the app never launched, PresentMon never saw a target and
# never exited, and PRESENTMON_TIMEOUT masked the real cause. Round 1/2 discovered this closure
# by SCANNING; a design swarm ruled that undiscoverable-by-patching (a literal-based scanner
# cannot see an extension-less load or a bareword Import-Module, and a basename-only classifier
# can be satisfied by an unrelated absolute path). The closure is the EXPLICITLY PINNED six-file
# manifest (Get-AttrCudaSmokeRunnerClosureManifest) -- never mechanically derived or scanned for;
# Assert-AttrCudaClosureComplete is the generator-time proof that the pinned list still matches
# what the real files load, using an AST census instead of a scan. Resolve-AttrCudaSmokeRunnerClosure
# then does nothing but resolve each pinned path's committed bytes -- exactly as
# attr3-stage-smoke-runner-job.ps1 resolves the same closure independently, with no value needing
# to be threaded between the two.
[void](Assert-AttrCudaClosureComplete -RepoRoot $RepoRoot -Commit $SourceCommit)
$smokeRunnerClosure = @(Resolve-AttrCudaSmokeRunnerClosure -RepoRoot $RepoRoot -Commit $SourceCommit)
foreach ($entry in $smokeRunnerClosure) {
    [void](Assert-AttrCudaSafeArtifactName -Name $entry.name)
    # Fable minor (round 2, carried forward): validated as 64 lowercase hex before it is
    # substituted into the emitted job, the same way -PresentMonSha256 is validated above -- a
    # value from this helper is trusted enough to gate a publish decision and deserves the same
    # shape check.
    if ($entry.sha256 -notmatch '^[0-9a-f]{64}$') {
        throw "ATTRCUDA_BLOB_SHA_MALFORMED resolved closure file sha256 is not 64 lowercase hex for $($entry.name): '$($entry.sha256)'"
    }
}
# UM-DISPLAY-SELECT-AND-LOG-1 round 3 (opus-blocker-1): the ONE display-identity parser. The smoke
# runner dot-sources gui-smoke-display-identity.ps1 as a pinned closure sibling; this job embeds the
# SAME file's functions, extracted from its COMMITTED bytes at $SourceCommit (the bytes the closure
# stages -- never the generator's working tree, which may differ), so the job and the runner cannot
# publish two different identities for one leg. Get-AttrCudaGuiSmokeDisplaySelection (embedded from
# AttrCudaArtifacts.psm1 above) delegates to ConvertFrom-GuiSmokeDisplayLog.
$displayIdentityBlobId = Resolve-AttrCudaCommittedBlobId -RepoRoot $RepoRoot -Commit $SourceCommit -RepoRelativePath 'tools/profiling/gui-smoke-display-identity.ps1'
$displayIdentityTemp = Join-Path ([IO.Path]::GetTempPath()) "attrcuda-display-identity-$([Guid]::NewGuid().ToString('N')).ps1"
try {
    [void](Save-AttrCudaCommittedBlobBytes -RepoRoot $RepoRoot -BlobId $displayIdentityBlobId -Destination $displayIdentityTemp)
    $embeddedFunctions = $embeddedFunctions + "`r`n`r`n" + (Get-AttrCudaEmbeddedFunctionSource -ModulePath $displayIdentityTemp -Name @(
        'ConvertFrom-GuiSmokeLogFields',
        'ConvertFrom-GuiSmokeDisplayLog',
        'Find-GuiSmokeDisplayScreen',
        'Get-GuiSmokeDisplayIdentity'
    ))
} finally {
    if (Test-Path -LiteralPath $displayIdentityTemp) { Remove-Item -LiteralPath $displayIdentityTemp -Force -ErrorAction SilentlyContinue }
}
# UM-PRESENTMON-ORPHAN-SWEEP-1: the card's module helpers (the orphan-session name parser and the two logman wrappers, the lost-events scan of PresentMon's stderr, the typed reason detail) are spliced
# into the job inside their own sentinel brackets, so test_dual_venue_evidence's byte-identity strip removes them with the rest of the card's text and the baseline's embedded functions
# still compare byte for byte. (The opening sentinel carries the leading line break: the bracket adds no blank line outside itself.)
$embeddedFunctions = $embeddedFunctions + "`r`n# UM-PRESENTMON-ORPHAN-SWEEP-1 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaPresentMonOrphanSessionName',
    'Get-AttrCudaEtsSessionListing',
    'Invoke-AttrCudaLogman',
    'Stop-AttrCudaEtsSession',
    'Get-AttrCudaTextEncodingFromHead',
    'Get-AttrCudaPresentMonEventsLost',
    'Add-AttrCudaPresentMonEventsLostDetail',
    'Add-AttrCudaPresentMonEventsLostDetailToReport',
    'Add-AttrCudaPresentMonOrphanSweepDetailToReport',
    'Write-AttrCudaPresentMonOwnerRecord',
    'Start-AttrCudaMonotonicClock',
    'Wait-AttrCudaChildProcessExit',
    'Assert-AttrCudaNonOverwritingFileSlot',
    'Publish-AttrCudaFileMoveNonOverwriting',
    'Publish-AttrCudaFileReplace'
)) +"`r`n# UM-PRESENTMON-ORPHAN-SWEEP-1 <<<"
# VENUE-SESSION-LOCKED-REFUSAL-1: the console-lock read Start-AttrCudaDisplayWake makes first and the keep-alive loop re-reads every
# tick, spliced inside its own sentinel brackets for the same byte-identity reason as the splice above.
$embeddedFunctions = $embeddedFunctions + "`r`n# VENUE-SESSION-LOCKED-REFUSAL-1 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaSessionLocked'
)) +"`r`n# VENUE-SESSION-LOCKED-REFUSAL-1 <<<"
# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the conform-aware entry point to the source-frame oracle (it calls the embedded oracle above), spliced inside
# its own sentinel brackets for the same byte-identity reason as the splices above.
$embeddedFunctions = $embeddedFunctions + "`r`n# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaConformAwareSourceFramesVerdict'
)) +"`r`n# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 <<<"
# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1: the temporal arm over the app's swap window (it calls the embedded Get-AttrCudaTemporalCoverage and the strict swap-stamp reader
# beside it, which the job-stop arm calls too), spliced inside its own sentinel brackets for the same byte-identity reason as the splices above.
$embeddedFunctions = $embeddedFunctions + "`r`n# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'ConvertFrom-AttrCudaSwapStampUtc',
    'Get-AttrCudaSwapWindowRecord',
    'Get-AttrCudaPlaybackTemporalCoverage'
)) +"`r`n# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<"
# VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3: the ONE claim-shape predicate every reader of a cached build's artifact claim calls ($manifestChecks below),
# spliced inside its own sentinel brackets for the same byte-identity reason as the splices above (r5: CI run 43580040634).
$embeddedFunctions = $embeddedFunctions + "`r`n# VENUE-STAGE-CLAIM-SHAPE-1 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaBuildManifestClaimSha256'
)) +"`r`n# VENUE-STAGE-CLAIM-SHAPE-1 <<<"
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2: the measured-session readers the DISPLAY_ASLEEP override consumes (they call the two embedded readers above, which stay byte-identical), spliced inside
# their own sentinel brackets for the same byte-identity reason as the splices above.
$embeddedFunctions = $embeddedFunctions + "`r`n# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>`r`n" + (Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Get-AttrCudaMeasuredSessionRecordText',
    'Get-AttrCudaMeasuredSessionSwapTelemetry',
    'Get-AttrCudaMeasuredSessionForegroundVerification'
)) +"`r`n# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<"
$smokeRunnerClosureDigest = Get-AttrCudaClosureDigestHex -Closure $smokeRunnerClosure
if ($smokeRunnerClosureDigest -notmatch '^[0-9a-f]{64}$') {
    throw "ATTRCUDA_BLOB_SHA_MALFORMED smoke-runner closure digest is not 64 lowercase hex: '$smokeRunnerClosureDigest'"
}
# Content-addressed, mirroring ATTR3-SMOKE-RUNNER-PIN-1 round 2's single-file cache name: a
# distinct closure publishes under a distinct directory name, so this job never has to contend
# with -- or touch -- whatever bytes already sit under another closure's directory.
$smokeRunnerClosureDirName = "smoke-runner-$($smokeRunnerClosureDigest.Substring(0, 16))"
[void](Assert-AttrCudaSafeArtifactName -Name $smokeRunnerClosureDirName)
$smokeRunnerName = $smokeRunnerClosure[0].name

# BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f: does the runner that will actually run -- the bytes
# COMMITTED at -SourceCommit, which the closure above pins -- declare the two parameters the job
# passes it to avoid re-reading the clip? Decided here from those committed bytes: the venue has no
# checkout to ask, and a runner without the parameters rejects them and the leg dies at launch.
$smokeRunnerCommittedText = (& git -C $RepoRoot show "${SourceCommit}:tools/profiling/$smokeRunnerName" 2>$null | Out-String)
$runnerAcceptsVerifiedClipBinding = ($LASTEXITCODE -eq 0) -and
    ($smokeRunnerCommittedText -match '\[string\]\$VerifiedClipBindingPath\b') -and
    ($smokeRunnerCommittedText -match '\[string\]\$TracePath\b')
# CPU-LOOK-LEG-PACE-ABORT-1: a cpu leg's pace is informational. The runner at -SourceCommit takes -CpuPlayPaceInformational (and the
# app at that commit honours the variable it sets) or it does not; a runner without the switch would reject it and the leg would die at
# launch, so it is passed only when declared, and the leg then keeps the old (gated) behaviour with the warning below.
$runnerAcceptsCpuPlayPaceInformational = ($LASTEXITCODE -eq 0) -and
    ($smokeRunnerCommittedText -match '\[switch\]\$CpuPlayPaceInformational\b')
$cpuPlayPaceInformational = ($Backend -eq 'cpu') -and $runnerAcceptsCpuPlayPaceInformational
# VENUE-SMOKE-PROCESS-TIMEOUT-BOUND-1 r8 (sol r6 B-04): the runner's leg-derived hard deadline drops the size-derived app read allowance unless it is told
# -LegHardLimitAllowanceMs; decided from the runner bytes committed at -SourceCommit (a runner without the parameter would reject it).
$runnerAcceptsLegHardLimitAllowance = ($LASTEXITCODE -eq 0) -and
    ($smokeRunnerCommittedText -match '\[int\]\$LegHardLimitAllowanceMs\b')
if ($Backend -eq 'cpu' -and -not $runnerAcceptsCpuPlayPaceInformational) {
    Write-Warning ("The smoke runner committed at $($SourceCommit.Substring(0, 12)) does not take -CpuPlayPaceInformational, so this cpu leg keeps the gated pace probe " +
        "(PLAY_PACE_TOO_SLOW after 8 s on a slow host). Generate from a -SourceCommit that contains CPU-LOOK-LEG-PACE-ABORT-1.")
}
if (-not $isFixtureRehearsal -and -not $runnerAcceptsVerifiedClipBinding) {
    Write-Warning ("The smoke runner committed at $($SourceCommit.Substring(0, 12)) does not take -VerifiedClipBindingPath, so it will read the owner clip " +
        "again itself (small blocks, before the app launches). The single-read guarantee is NOT end to end for this leg, and the derived timeouts do not cover those reads. " +
        "Generate from a -SourceCommit that contains the runner from BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f or later.")
}
$runnerAcceptsVerifiedClipBindingLiteral = if ($runnerAcceptsVerifiedClipBinding) { '$true' } else { '$false' }

function ConvertTo-AttrCudaGeneratorPsLiteral([string]$Value) { "'" + $Value.Replace("'", "''") + "'" }
$smokeRunnerClosureLiteral = "@(`r`n" + (($smokeRunnerClosure | ForEach-Object {
    "    [pscustomobject]@{ name = $(ConvertTo-AttrCudaGeneratorPsLiteral $_.name); sha256 = '$($_.sha256)' }"
}) -join ",`r`n") + "`r`n)"

$shortSha = $SourceCommit.Substring(0, 12)
$exeName = "MLVApp-playback-attr-3-cuda-$shortSha.exe"
$reconName = "igpu_recon_cuda-playback-attr-3-cuda-$shortSha.dll"

# CUDA-PLAYBACK-CONTACT-SHEET-1 r1b: the venue has no checkout (see the smoke-runner
# closure comment above), so the composer that turns raw --contact-sheet-dir captures
# into one labelled sheet + stats sidecar must ship INLINE, byte-exact as committed at
# $SourceCommit -- same generator-only, byte-exact mechanism as the smoke-runner closure
# and the llrawproc blob (Resolve-AttrCudaCommittedBlobId/Save-AttrCudaCommittedBlobBytes),
# just base64-embedded directly rather than cached: one small text file, not cache-worthy
# like the six-file closure or the multi-MB llrawproc blob.
# CUDA-PLAYBACK-CONTACT-SHEET-1 r1c (BLOCKER fix): resolved ONLY when -ContactSheet is
# set. This path did not exist at every commit this generator can be asked to build (a
# pre-card $SourceCommit has no tools/profiling/make-contact-sheet.py at all), so
# resolving it unconditionally broke every default-off generation against such a commit --
# the one thing -ContactSheet being off is supposed to leave byte-identical.
if ($ContactSheet) {
    $contactSheetComposerBlobId = Resolve-AttrCudaCommittedBlobId -RepoRoot $RepoRoot -Commit $SourceCommit -RepoRelativePath 'tools/profiling/make-contact-sheet.py'
    $contactSheetComposerTempPath = Join-Path ([IO.Path]::GetTempPath()) "playback-attr-3-cuda-contact-sheet-composer-$([guid]::NewGuid().ToString('N')).py"
    try {
        $contactSheetComposerSha256 = Save-AttrCudaCommittedBlobBytes -RepoRoot $RepoRoot -BlobId $contactSheetComposerBlobId -Destination $contactSheetComposerTempPath
        if ($contactSheetComposerSha256 -notmatch '^[0-9a-f]{64}$') {
            throw "ATTRCUDA_BLOB_SHA_MALFORMED composer script sha256 is not 64 lowercase hex: '$contactSheetComposerSha256'"
        }
        $contactSheetComposerBytes = [IO.File]::ReadAllBytes($contactSheetComposerTempPath)
    } finally {
        if (Test-Path -LiteralPath $contactSheetComposerTempPath) { Remove-Item -LiteralPath $contactSheetComposerTempPath -Force }
    }
    $contactSheetComposerPyBase64 = [Convert]::ToBase64String($contactSheetComposerBytes)
    $contactSheetComposerSha256ForTemplate = $contactSheetComposerSha256
} else {
    $contactSheetComposerPyBase64 = ''
    $contactSheetComposerSha256ForTemplate = ''
}
$disablePaintPerSubmitLiteral = if ($DisablePaintPerSubmit) { '$true' } else { '$false' }

# BACHELOR-OWNER-CLIP-STAGE-STALL-1: timeouts derived from the clip's size and the MEASURED cold
# read rate, never guessed. run-release-gui-smoke.ps1's own derived process timeout (~75 s) has no
# allowance for loading the clip at all, so it is passed explicitly; the same derivation yields the
# um-run -TimeoutSec the hub should submit with. A fixture (tiny tracked file) has no owner parts,
# so it gets the fixed allowances only.
$clipBytesForBudget = [int64]0
if (-not $isFixtureRehearsal) {
    foreach ($budgetPart in $ownerPartsForJob) { $clipBytesForBudget += [int64]$budgetPart.length }
}
$timeBudgetArgs = @{}
if ($ColdReadMBps -gt 0.0) { $timeBudgetArgs['ColdReadMBps'] = $ColdReadMBps }
if ($FixedPreLaunchSeconds -gt 0) { $timeBudgetArgs['FixedPreLaunchSeconds'] = $FixedPreLaunchSeconds }
if ($PostRunSeconds -gt 0) { $timeBudgetArgs['PostRunSeconds'] = $PostRunSeconds }
# PLAYBACK-CLIP-LENGTH-ENFORCE-1: the smoke-process timeout keeps the old 40 s play allowance as a
# floor (extra slack only; the default baked timeout is unchanged) and grows with a longer -PlaySeconds.
$timeBudgetArgs['PlaySeconds'] = [int][Math]::Max(40, $PlaySeconds)
# HFR-NATIVE-M16-1457-TIMEBUDGET-1 extends CPU-LEG-SMOKE-CEILING-1 to every backend: the job's own full margined identity read precedes the runner on every backend, so the
# runner's 3600 s only holds the app's re-read, bounded at the measured cold rate with no margin (see Get-AttrCudaLegTimeBudget). A fixture reads no input and never clamps;
# an input that fits the unshared budget is unchanged.
$timeBudgetArgs['ShareSmokeCeiling'] = $true
# CPU-LOOK-LEG-PACE-ABORT-1: a cpu leg's Play may run to the CPU ceiling (Get-GuiSmokePlaySafetyMs -CpuPaceInformational: requested / (1/30)
# + 15 s), so the smoke-process timeout, the PresentMon capture ceiling and the um-run -TimeoutSec derived from it must cover that ceiling
# -- one derivation (the runner's), never a second hard-coded number.
if ($cpuPlayPaceInformational) {
    $timeBudgetArgs['PlaySeconds'] = [int][Math]::Max($timeBudgetArgs['PlaySeconds'],
        [Math]::Ceiling((Get-GuiSmokePlaySafetyMs -Seconds $PlaySeconds -CpuPaceInformational) / 1000.0))
}
$timeBudget = Get-AttrCudaLegTimeBudget -InputBytes $clipBytesForBudget @timeBudgetArgs
if ($timeBudget.smokeCeilingClamped) {
    Write-Warning ("CPU-LEG-SMOKE-CEILING-1: this leg's smoke timeout is held at the runner's 3600 s ceiling; the app's in-runner re-read allowance is $($timeBudget.appReadAllowanceSec) s " +
        "(the job's own identity read keeps $($timeBudget.identityReadSec) s in the um-run timeout of $($timeBudget.jobTimeoutSec) s).")
}

# --- job body template (placeholders are substituted below; the body itself never
#     touches this generator's variables directly, so there is no accidental capture
#     of this machine's environment into the emitted script) ----------------------
$template = @'
$ErrorActionPreference = 'Stop'
$SourceCommit = '__SOURCE_COMMIT__'
$ClipId = '__CLIP_ID__'
$BuildManifestSha256 = '__BUILD_MANIFEST_SHA256__'
$AuthorizedClipPath = '__CLIP_PATH__'
$OwnerPartsJson = '__OWNER_PARTS_JSON__'
$RangeHeadSha = '__RANGE_HEAD_SHA__'
$LlrawprocBlobId = '__LLRAWPROC_BLOB_ID__'
$ExeName = '__EXE_NAME__'
$ReconName = '__RECON_NAME__'
$BasePackageZip = '__BASE_PACKAGE_ZIP__'
$BasePackageExeName = '__BASE_PACKAGE_EXE_NAME__'
$PresentMonName = '__PRESENTMON_NAME__'
$PresentMonSha = '__PRESENTMON_SHA256__'
$SmokeRunnerClosure = __SMOKE_RUNNER_CLOSURE__
$SmokeRunnerClosureDirName = '__SMOKE_RUNNER_CLOSURE_DIR_NAME__'
$SmokeRunnerName = '__SMOKE_RUNNER_NAME__'
$ConsentReceiptFileName = '__CONSENT_RECEIPT__'
$FixtureRehearsal = __FIXTURE_REHEARSAL__
$FixtureSha256 = '__FIXTURE_SHA256__'
$ContactSheetEnabled = __CONTACT_SHEET_ENABLED__
$ContactSheetFrameCount = __CONTACT_SHEET_FRAME_COUNT__
# CONTACT-SHEET-PLAYBACK-PARITY-1 >>>
$ContactSheetPairedSeek = __CONTACT_SHEET_PAIRED_SEEK__
# CONTACT-SHEET-PLAYBACK-PARITY-1 <<<
$ContactSheetComposerPyBase64 = '__CONTACT_SHEET_COMPOSER_PY_BASE64__'
$ContactSheetComposerSha256 = '__CONTACT_SHEET_COMPOSER_SHA256__'
$TelemetryArm = '__TELEMETRY_ARM__'
$DisablePaintPerSubmit = __DISABLE_PAINT_PER_SUBMIT__
$Root = '__AGENT_ROOT__'
$Cache = Join-Path $Root 'cache'
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$JobId = "playback-attr-3-cuda-$($SourceCommit.Substring(0,12))-$ClipId-$Stamp"
$Work = Join-Path '__SCRATCH_ROOT__' $JobId
$Pub = Join-Path $Root "outbox\$JobId.artifacts"
# ATTR3-ROOT-GUARD-BEFORE-LOCK-READ-1: every job-owned path guard runs and refuses (throw, exit 1) BEFORE
# any host-state read. This job's first host-state read is Start-AttrCudaDisplayWake's session-lock probe
# (the console-lock read, below); when that probe answered locked or unknown the leg exited 30
# (SESSION_LOCKED_OWNER_ONLY) and even created $Root\outbox for the refusal, for a $Root the guard would
# have refused -- so the verdict for an outside root depended on the machine's session state (hosted
# runner: test_the_default_agent_root_guard_still_refuses_a_root_outside_mlvtmp read 30, not 1).
# A valid root is unaffected: the lock probe and its exit 30 are unchanged, just reached after this.
function Assert-UnderMlvTmp([string]$Path, [string]$Label) {
    $full = [IO.Path]::GetFullPath($Path)
    if ($full -ne '__SCRATCH_ROOT__' -and $full -notlike '__SCRATCH_ROOT__\*') {
        throw "job-owned path '$Label' resolves outside __SCRATCH_ROOT__: $full"
    }
}
foreach ($check in @(
    @{ path = $Root; label = 'Root' },
    @{ path = $Work; label = 'Work' },
    @{ path = $Pub; label = 'Pub' }
)) { Assert-UnderMlvTmp $check.path $check.label }
# BACHELOR-OWNER-CLIP-STAGE-STALL-1: every pre-launch step appends a timestamped line here as it
# starts and ends, flushed immediately, so a job the agent kills at its cap (which returns NO
# stdout) still leaves the last step it reached. Fetch it with attr3-trace-fetch-job.ps1.
$Trace = Join-Path $Root "logs\$JobId.trace.txt"
# BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f (fable hardening 1): PresentMon starts BEFORE the smoke
# launch, and an owner leg's app load alone can take many minutes on Bachelor's cold storage, so a
# fixed 55 s capture ended before playback and the leg failed on an empty capture. An owner leg
# sizes the capture CEILING from the same derived budget as the smoke process (its own timeout) and
# asks PresentMon to stop when the app exits (--terminate_on_proc_exit), so the ceiling is never
# waited out. UM-PRESENTMON-STOP-1: that ask is only a hint -- on Ultra-Magnus PresentMon 2.5.1
# did not exit after MLVApp exited cleanly, and a fixture leg's fixed 55 s ceiling ended the
# capture 22.9 s BEFORE the app's playback did. Every leg (owner and fixture) now sizes the ceiling
# from the derived smoke budget, and the job stops the capture itself once the smoke run has
# confirmed the app exited: Wait-PresentMonCapture terminates this job's NAMED ETW session
# ($PresentMonSessionName), waits for the flush, and Kill()s only as a fallback. The display report
# windows the rows to the playback interval, so the idle head of a longer capture is never scored.
$PresentMonTimedSeconds = __PRESENTMON_TIMED_SECONDS__
$PresentMonTerminateOnProcExit = __PRESENTMON_TERMINATE_ON_PROC_EXIT__
$PresentMonSessionName = ''
$SmokeProcessTimeoutMs = __SMOKE_PROCESS_TIMEOUT_MS__
$PlaySeconds = __PLAY_SECONDS__
# BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f: true only when the smoke runner COMMITTED at this leg's
# -SourceCommit declares -VerifiedClipBindingPath and -TracePath (decided by the generator from those
# committed bytes -- the venue has no checkout). A runner without them would reject the parameters
# outright, so they are then not passed and that runner re-reads the clip itself.
$RunnerAcceptsVerifiedClipBinding = __RUNNER_ACCEPTS_VERIFIED_CLIP_BINDING__
$VerifiedClipBindingPath = ''
# ATTR3-FOOTAGE-BIND-1 PR-B round 4: set by the owner branch below; stays $null/empty for a
# fixture run, so the `finally` around the smoke run further down is a no-op for one.
$OwnerClipDir = $null
# OWNER-FOOTAGE-NO-HARDLINK-1: every handle held on an original (the PIN) or on a view entry, and the
# view records the cleanup deletes by identity. Empty for a fixture run.
$ownerViewHandles = [System.Collections.Generic.List[object]]::new()
$ownerViews = [System.Collections.Generic.List[object]]::new()

# --- verifiers, embedded VERBATIM from tools/profiling/bachelor/AttrCudaArtifacts.psm1 --------
# Defined FIRST, before any statement that calls them (sol PR #133 r3: the work-tree cleanup was
# called above its definition, so every emitted job died with command-not-found).
__EMBEDDED_FUNCTIONS__
# --- end embedded verifiers -------------------------------------------------------------------

# Moved above the TEMP boundary (CUDA-PERF-DISPLAY-WAKE-3 round 1): the secure/unknown-screensaver
# gate just below needs Save-Json and $Pub, both already available here, and moving it costs
# nothing to define this early.
function Save-Json($Object, [string]$Path) {
    # Artifact writes go through the slot-checked helper: never through a link or into a directory (sol PR #133).
    [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30))
}

# One line per pre-launch step (path-free text only -- step names, indexes, sizes, rates).
function Write-JobTrace([string]$Message) {
    Add-AttrCudaTraceLine -TracePath $Trace -Message $Message
}
Write-JobTrace "job start id=$JobId commit=$($SourceCommit.Substring(0,12)) clip=$ClipId fixture=$FixtureRehearsal smokeProcessTimeoutMs=$SmokeProcessTimeoutMs__SMOKE_CEILING_TRACE__"

# CUDA-PERF-DISPLAY-WAKE-2 round 1c: THE VERY FIRST ACTION this job takes after claim, before the
# TEMP boundary, before $Work/$Pub are even created, before footage resolution, before package/
# build-manifest verification, and before the CPU-quiescence sleeps far below. Round 1b's live
# leg on Bachelor recorded a 4.5-minute gap between job claim and the keep-alive's first nudge
# (footage resolution and package verification ran first) -- long enough for a 300s screen-saver
# timeout to elapse before this job ever touched the desktop, after which SendInput could no
# longer recover it (screensaverRunningBefore=true, SendInput lastError=5 ERROR_ACCESS_DENIED).
# Bounded and non-throwing -- see Start-AttrCudaDisplayWake's own header in AttrCudaArtifacts.psm1.
# Start-AttrCudaDisplayWake itself reads the screen saver's running/secure state and performs the
# one-time nudge (never attempted when secure or unknown); the SECURE/UNKNOWN GATE below runs
# immediately after it, BEFORE the periodic keep-alive is even started (CUDA-PERF-DISPLAY-WAKE-3
# round 1, sol BLOCKER: the keep-alive's own loop has no secure check of its own -- see
# Start-AttrCudaDisplayWakeKeepAlive's header -- so starting it before this gate had run left
# periodic input injection armed against a screen saver this job had not yet confirmed was safe to
# touch). Order is: read running/secure -> gate -> first (one-time) nudge -> keep-alive; the first
# two are Start-AttrCudaDisplayWake's own work, the gate is the `if` immediately below, and the
# keep-alive starts only once the gate has passed.
#
# CUDA-PERF-DISPLAY-WAKE-3 round 1b (sol HARDENING): the outer `try`/`finally` that stops the
# keep-alive and the wake (see the `finally` far below) used to begin only at the owner-footage
# `try` further down -- everything from Start-AttrCudaDisplayWake here through that later `try`
# ran OUTSIDE it, so a terminating error in that stretch (package expansion, footage resolution,
# build-manifest verification) left the wake and keep-alive to be released only by the process
# itself exiting, never explicitly recorded. The `try` now opens right here, at the first line of
# the claim-time wake lifetime, so Stop-AttrCudaDisplayWakeKeepAlive/Stop-AttrCudaDisplayWake run
# on every exit from this point on, including the `exit 25` immediately below.
Write-JobTrace 'step display-wake start'
try {
$displayWake = Start-AttrCudaDisplayWake
Write-JobTrace 'step display-wake done'
# VENUE-SESSION-LOCKED-REFUSAL-1 >>>
# VENUE-SESSION-LOCKED-REFUSAL-1: a locked console (or one whose lock state could not be read) is
# owner-only. Start-AttrCudaDisplayWake read the lock FIRST and sent no input; the leg stops here,
# before the keep-alive is armed, so nothing is ever injected into a locked console.
if ($displayWake.sessionLocked -ne $false) {
    [void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
    [void](New-AttrCudaDirectory -Path $Pub)
    $sessionLockedRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SESSION_LOCKED_OWNER_ONLY'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $sessionLockedRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SESSION_LOCKED_OWNER_ONLY ARTIFACTS=$Pub"
    exit 30
}
# VENUE-SESSION-LOCKED-REFUSAL-1 <<<
if ($displayWake.screensaverSecureOwnerOnly) {
    [void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
    [void](New-AttrCudaDirectory -Path $Pub)
    $secureRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SCREENSAVER_SECURE_OWNER_ONLY'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $secureRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SCREENSAVER_SECURE_OWNER_ONLY ARTIFACTS=$Pub"
    exit 25
}
# CUDA-PERF-DISPLAY-WAKE-3 round 2 (live UM evidence, defect class fix): a non-secure screen saver
# that was running before this job touched the desktop, and that the dismiss attempt above did not
# CONFIRM ended (still running, or the after-probe itself failed), must stop the leg with a typed
# refusal here -- before the keep-alive even starts -- rather than silently proceeding into a
# measurement PASS176 would score against a screen that was never actually showing MLVApp's output.
# See Start-AttrCudaDisplayWake's own .dismissFailed doc for the fail-closed reasoning.
if ($displayWake.dismissFailed) {
    [void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
    [void](New-AttrCudaDirectory -Path $Pub)
    $dismissRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='DISPLAY_WAKE_DISMISS_FAILED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $dismissRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=DISPLAY_WAKE_DISMISS_FAILED ARTIFACTS=$Pub"
    exit 27
}
$displayWakeKeepAlive = Start-AttrCudaDisplayWakeKeepAlive
# Folded into $displayWake itself (by reference for .keepAliveNudgeState -- the SAME live
# Hashtable instance the background loop mutates) rather than added as a separate field at each
# evidence write site below: every one of those already carries whatever is in $displayWake at
# the moment it serializes, so this is the only edit needed for every recorded outcome to also
# carry live keep-alive evidence, right up to the count at that write's own moment.
$displayWake['keepAliveIntervalSeconds'] = $displayWakeKeepAlive.intervalSeconds
$displayWake['keepAliveStartedUtc'] = $displayWakeKeepAlive.startedUtc
$displayWake['keepAliveNudgeState'] = $displayWakeKeepAlive.nudgeState
$displayWake['keepAliveSetupError'] = $displayWakeKeepAlive.setupError

# TEMP boundary (BLOCKER fix): job-owned scratch dir under this job's own C:\mlvtmp
# work dir, set as TEMP/TMP at the very start -- before any child process (reg.exe,
# the pwsh that runs run-release-gui-smoke.ps1/MLVApp.exe, PresentMon) -- so every one
# of them inherits it instead of the ambient (unconstrained) machine TEMP.
# Mirrors tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1's $Scratch
# pattern. $Work is created here (not later) precisely so the scratch dir it hosts is
# never wiped out from under a live $env:TEMP by a later "recreate $Work" step.
# ATTR3-ROOT-GUARD-BEFORE-LOCK-READ-1: Assert-UnderMlvTmp on Root/Work/Pub now runs right after
# $Pub is named, before the first trace line, the display wake and the session-lock probe (see the
# guard where $Pub is defined above); it used to sit here, after the lock refusal's exit 30.

# OWNER-FOOTAGE-NO-HARDLINK-1: an earlier run of this job that was killed before its `finally` leaves
# view entries (symbolic links or copies) under $Work\owner-clip. Each is removed first, through the
# identity-checked primitive, so the recursive sweep below never meets a reparse point -- and never
# reaches a hard link: an entry with a second name is left and the sweep then REFUSES the tree
# (Remove-AttrCudaTree throws ATTRCUDA_TREE_HAS_HARD_LINK) rather than deleting it.
#
# OWNER-FOOTAGE-NO-HARDLINK-1 round 2 (hub ruling; sol r1 blockers 2 and 3): ownership is CREATOR-
# RECORDED. Every file this job makes under $Work that a later step may delete (the view entries and
# the capability-probe files) is created with CreateNew / without -Force, its identity read from the
# creating handle, and journalled to $OwnerJournal before anything else is done with it. The start
# sweep below deletes ONLY journalled entries (Remove-AttrCudaTree -OwnedJournal); an entry nobody
# journalled -- in particular a neutral-named one a pre-#211 build left, which may be the LAST name of
# old footage once the owner has replaced the original -- is refused and recorded, never deleted and
# never adopted, and the directories above it stay. $Work carries a per-run stamp, so this sweep
# normally finds nothing at all; it exists for a same-second rerun and for the legacy case.
$OwnerJournal = Join-Path $Work '.attrcuda-owned.jsonl'
[void](Assert-AttrCudaNoLinkBelowRoot -TrustedRoot '__SCRATCH_ROOT__' -Path (Join-Path $Work 'owner-clip'))
$ownerLeftovers = @(Clear-AttrCudaOwnerFootageLeftovers -Directory (Join-Path $Work 'owner-clip') -Journal $OwnerJournal)
$workSweep = Remove-AttrCudaTree -TrustedRoot '__SCRATCH_ROOT__' -Path $Work -OwnedJournal $OwnerJournal
if ($ownerLeftovers.Count -gt 0 -or $workSweep.Left.Count -gt 0) {
    # Typed, path-free, and nothing waits on it: the hub reads the tokens; the owner decides later.
    $workLeft = @($ownerLeftovers | ForEach-Object { [ordered]@{ kind = 'view-entry'; token = [string]$_ } }) +
        @($workSweep.Left | ForEach-Object { [ordered]@{ kind = 'scratch-entry'; token = [string]$_.Token } })
    [void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
    [void](New-AttrCudaDirectory -Path $Pub)
    $workNotClean = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='OWNER_WORK_NOT_CLEAN'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        left=@($workLeft)
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $workNotClean (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=OWNER_WORK_NOT_CLEAN LEFT=$($workLeft.Count) ARTIFACTS=$Pub"
    exit 28
}
New-Item -ItemType Directory -Path $Work -Force | Out-Null
$Scratch = Join-Path $Work '.job-tmp'
New-Item -ItemType Directory -Path $Scratch -Force | Out-Null
$env:TEMP = $Scratch
$env:TMP = $Scratch

# PresentMon runs as a DIRECT child of this job (sol PR #131 r3): it inherits the job-owned
# TEMP/TMP above, so every child tool is confined to C:\mlvtmp. The elevated scheduled task
# MLV\PresentMonSidecar is NOT used: the agent account was granted ETW trace rights through
# 'Performance Log Users' (Bachelor fix-presentmon-privilege.ps1, 2026-07-28). If that grant is
# missing, PresentMon exits 6 (access denied) and this job fails closed; it never falls back to
# the task.

function Get-Sha([string]$Path, [string]$Label) {
    # BACHELOR-OWNER-CLIP-STAGE-STALL-1: one large-block read (was the built-in hash cmdlet's small blocks),
    # traced under $Label so each hash's size and rate is on the record.
    (Get-AttrCudaFileSha256Blocks -Path $Path -TracePath $Trace -Label $Label).sha256.ToUpperInvariant()
}

function Get-Mean([double[]]$Values) {
    if ($Values.Count -eq 0) { return $null }
    [double](($Values | Measure-Object -Average).Average)
}

function Get-SampleSd([double[]]$Values) {
    if ($Values.Count -lt 2) { return 0.0 }
    $mean = Get-Mean $Values
    $sum = 0.0
    foreach ($value in $Values) { $sum += [math]::Pow($value - $mean, 2) }
    [math]::Sqrt($sum / ($Values.Count - 1))
}

function Get-Percentile([double[]]$Values, [double]$P) {
    if ($Values.Count -eq 0) { return $null }
    $sorted = @($Values | Sort-Object)
    if ($sorted.Count -eq 1) { return [double]$sorted[0] }
    $rank = ($sorted.Count - 1) * $P
    $low = [math]::Floor($rank)
    $high = [math]::Ceiling($rank)
    if ($low -eq $high) { return [double]$sorted[$low] }
    [double]($sorted[$low] + ($sorted[$high] - $sorted[$low]) * ($rank - $low))
}

function Get-Stats([double[]]$Values) {
    $mean = Get-Mean $Values
    $sd = Get-SampleSd $Values
    [ordered]@{
        count = $Values.Count
        meanMs = $mean
        sdMs = $sd
        cvPct = if ($null -ne $mean -and $mean -ne 0) { 100.0 * $sd / $mean } else { $null }
        p50Ms = Get-Percentile $Values 0.50
        p95Ms = Get-Percentile $Values 0.95
        p99Ms = Get-Percentile $Values 0.99
        fpsEquivalentMean = if ($null -ne $mean -and $mean -gt 0) { 1000.0 / $mean } else { $null }
    }
}

function Start-PresentMonCapture([string]$CsvPath, [int]$ReadyTimeoutSeconds = 10) {
    if (Test-Path -LiteralPath $CsvPath) { throw "PresentMon output already exists: $CsvPath" }
    $pmArgs = @('--process_name', $ExeName, '--output_file', $CsvPath, '--timed', [string]$PresentMonTimedSeconds,
                '--terminate_after_timed', '--session_name', $PresentMonSessionName, '--stop_existing_session', '--no_console_stats')
    if ($PresentMonTerminateOnProcExit) { $pmArgs += '--terminate_on_proc_exit' }
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    # UM-PRESENTMON-ORPHAN-SWEEP-1 item 1: before the spawn, no orphaned PresentMon ETW session may remain (see Invoke-PresentMonOrphanSweep for why, and for when it does not run). The
    # caller's record table is the opt-in and the evidence (index assignment only, like $presentMonTraceReadiness): a caller that supplies none sweeps nothing.
    if ($null -ne $presentMonOrphanSweep) {
        $sweepResult = Invoke-PresentMonOrphanSweep
        # BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1: this job's own owner record, written AFTER the sweep and BEFORE the spawn (see the trace lines below); its outcome joins the sweep
        # record (ownerRecord) before the record is copied to the caller's table
        $ownerRecord = [ordered]@{ written = $false; error = $null }
        if ([string]$Root -eq '') {
            $ownerRecord['error'] = 'agent_root_unset'
        } else {
            $selfRows = $null
            try { $selfRows = @(Get-CimInstance -ClassName Win32_Process -Filter "ProcessId = $PID" -ErrorAction Stop) } catch { $ownerRecord['error'] = 'owner_cim_unreadable' }
            if ($null -ne $selfRows) {
                $selfCreated = $null
                if ($selfRows.Count -eq 1) { $selfCreated = ConvertTo-PresentMonUtcInstant $selfRows[0].CreationDate }
                if ($selfRows.Count -ne 1) { $ownerRecord['error'] = "owner_cim_row_count=$($selfRows.Count)" }
                elseif ($null -eq $selfCreated) { $ownerRecord['error'] = 'owner_cim_creation_unreadable' }
                else {
                    $ownerWrite = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot ([string]$Root) -Path (Join-Path ([string]$Root) "logs\$JobId.presentmon-owner.json") -SessionName ([string]$PresentMonSessionName) -JobId ([string]$JobId) -OwnerPid $PID -OwnerCreatedUtc $selfCreated
                    $ownerRecord['written'] = [bool]$ownerWrite.written
                    $ownerRecord['error'] = $ownerWrite.error
                }
            }
            # r1 adversary A1: a job id can repeat (two jobs in one second, or the repeated DST hour). When this job wrote no bound record, an older incarnation's record
            # at the same path would still name a dead owner and could authorize a sweep of THIS job's live session, so it is superseded by an UNBOUND record (no
            # creation instant; no sweep accepts it). Its outcome is recorded; the capture starts either way
            if (-not $ownerRecord['written']) {
                $unboundWrite = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot ([string]$Root) -Path (Join-Path ([string]$Root) "logs\$JobId.presentmon-owner.json") -SessionName ([string]$PresentMonSessionName) -JobId ([string]$JobId) -OwnerPid $PID -Unbound
                $ownerRecord['unbound'] = [bool]$unboundWrite.written
                if (-not $unboundWrite.written) { $ownerRecord['unboundError'] = $unboundWrite.error }
                # r1 adversary pass 2 A1: when neither record could be written and a record still sits at the path (an earlier incarnation's, held open so the slot could
                # not clear it), this capture takes a session name of its own, MLVAttr3-<JobId>-p<PID>: no record exists for that name (or it does not round-trip once
                # cut to 119 characters), so no sweep can ever act on it, and the old record names a session this job does not run
                if (-not $unboundWrite.written -and (Test-Path -LiteralPath (Join-Path ([string]$Root) "logs\$JobId.presentmon-owner.json"))) {
                    $script:PresentMonSessionName = Get-PresentMonSessionName ([string]$JobId + '-p' + [string]$PID)
                    $pmArgs = @('--process_name', $ExeName, '--output_file', $CsvPath, '--timed', [string]$PresentMonTimedSeconds,
                                '--terminate_after_timed', '--session_name', $script:PresentMonSessionName, '--stop_existing_session', '--no_console_stats')
                    if ($PresentMonTerminateOnProcExit) { $pmArgs += '--terminate_on_proc_exit' }
                    $ownerRecord['sessionRenamed'] = $true
                }
            }
        }
        $sweepResult['ownerRecord'] = $ownerRecord
        foreach ($key in @($sweepResult.Keys)) { $presentMonOrphanSweep[$key] = $sweepResult[$key] }
        $sweepActionText = @($sweepResult['actions'] | ForEach-Object { $_.session + ':' + $_.method + ':' + $_.exitCode }) -join ';'
        Write-JobTrace "step presentmon-orphan-sweep ran=$($sweepResult['ran']) skipped=$($sweepResult['skippedReason']) livePids=$(@($sweepResult['livePresentMonProcessIds']) -join ',') excluded=$(@($sweepResult['excludedPresentMonProcesses'] | Where-Object { $null -ne $_ } | ForEach-Object { $_['name'] + ':' + $_['pid'] }) -join ',') listed=$(@($sweepResult['listed']) -join ',') actions=$sweepActionText aborted=$($sweepResult['abortedReason']) abortedBefore=$($sweepResult['abortedBefore']) remaining=$(@($sweepResult['remaining']) -join ',') newlyListed=$(@($sweepResult['newlyListed']) -join ',') listError=$($sweepResult['listError']) error=$($sweepResult['error']) scope=$($sweepResult['scope']) deferred=$(@($sweepResult['deferred']) -join ',') identified=$(@($sweepResult['livePresentMonProcesses'] | Where-Object { $null -ne $_ -and $null -ne $_['nonCaptureIdentity'] } | ForEach-Object { $_['name'] + ':' + $_['pid'] + ':' + $_['nonCaptureIdentity'] + ':' + $_['parentName'] }) -join ',') unreadableCommandLines=$($sweepResult['unreadableCommandLineCount']) unidentified=$(@($sweepResult['unidentifiedCaptureOwners'] | Where-Object { $null -ne $_ } | ForEach-Object { $_['name'] + ':' + $_['pid'] + ':session' + $_['sessionId'] }) -join ',') unidentifiedBlocking=$(@($sweepResult['unidentifiedCaptureOwnerIds']) -join ',')"
        # BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1: the own-name phase's line (names, verdicts, owner pid, ownerRow, record age, actions; path-free), then the line of this job's own
        # owner record (written above, AFTER the sweep and BEFORE the spawn): it is what lets a later job sweep this job's session if this job dies holding it. The job's own creation instant is read
        # from Win32_Process (the one source the checker reads too). A failure is recorded here and in the trace and nothing is written; the capture still starts (without a record
        # this session can never be swept later: the fail-closed outcome).
        $ownPhase = $sweepResult['ownPhase']
        if ($null -ne $ownPhase) {
            Write-JobTrace "step presentmon-own-session-sweep ran=$($ownPhase['ran']) skipped=$($ownPhase['skippedReason']) sessions=$(@($ownPhase['sessions'] | Where-Object { $null -ne $_ } | ForEach-Object { $_['name'] + ':' + $_['verdict'] + ':owner' + $_['ownerPid'] + ':' + $_['ownerRow'] + ':age' + $_['recordAgeSeconds'] + ':' + (@($_['actions'] | ForEach-Object { $_['method'] + '=' + $_['exitCode'] }) -join '+') }) -join ';') foreignLost=$(@($ownPhase['foreignLost']) -join ',') intelBefore=$(@($ownPhase['intelServicePidsBefore']) -join ',') intelAfter=$(@($ownPhase['intelServicePidsAfter']) -join ',') intelCensusError=$($ownPhase['intelCensusError']) listAttempts=$($ownPhase['listAttempts']) listError=$($ownPhase['listError']) tokens=$(@($ownPhase['tokens']) -join ',') error=$($ownPhase['error'])"
        }
        Write-JobTrace "step presentmon-owner-record written=$($ownerRecord['written']) error=$($ownerRecord['error']) unbound=$($ownerRecord['unbound']) unboundError=$($ownerRecord['unboundError']) sessionRenamed=$($ownerRecord['sessionRenamed']) session=$PresentMonSessionName"
    }
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    # Direct child: inherits this job's TEMP/TMP. -PassThru so the exit code is checked.
    # DVE-PRESENTMON-EVIDENCE-1 item 1: stdout and stderr go to files under this job's own diagnostic dir (the scan proves the targets), so a PresentMon
    # failure keeps its own words.
    $proc = Start-Process -FilePath (Join-Path $Cache $PresentMonName) -ArgumentList $pmArgs -RedirectStandardOutput $presentMonStdoutPath -RedirectStandardError $presentMonStderrPath -PassThru -WindowStyle Hidden
    # UM-PRESENTMON-STOP-2 r2 (sol blocker): this used to sleep 3 s and check only that the process was alive,
    # then claimed that instant bounded PresentMon's TimeInMs origin -- but the origin can be set later than
    # that. Now it waits (bounded) for VERIFIED trace readiness (Test-AttrCudaPresentMonTraceReady -- see its
    # header for why this signal) and records the instant that was OBSERVED, taken after the probe answered, so
    # it is an upper bound for the origin; the app is launched only after it. The record goes into the
    # caller's $presentMonTraceReadiness table (index assignment only). When readiness is not observed (a
    # PresentMon that never answers within the bound, or exited cleanly) the bracket is reported UNVERIFIED
    # rather than assumed: the capture is not aborted, but a stop this job caused can then only read degraded
    # (job-stop readiness arm). A nonzero exit is still PRESENTMON_FAILED right away.
    $waitStartedUtc = Get-Date
    $readyUtc = $null
    $lastDetail = $null
    while (-not $proc.HasExited) {
        # DVE-PRESENTMON-EVIDENCE-1 item 1: note the CSV the first time it is seen, so a CSV that appeared and later vanished is not read as "never created".
        if (Test-Path -LiteralPath $CsvPath -PathType Leaf) { $presentMonStreams['csvSeenDuringReadiness'] = $true }
        $probe = Test-AttrCudaPresentMonTraceReady $proc
        $lastDetail = $probe.detail
        if ($probe.ready) {
            $readyUtc = (Get-Date).ToUniversalTime()
            break
        }
        if (((Get-Date) - $waitStartedUtc).TotalSeconds -ge $ReadyTimeoutSeconds) { break }
        Start-Sleep -Milliseconds 100
    }
    # DVE-PRESENTMON-EVIDENCE-1 item 1: once more after the last probe (readiness can answer before the loop's own check ever sees the file appear).
    if (Test-Path -LiteralPath $CsvPath -PathType Leaf) { $presentMonStreams['csvSeenDuringReadiness'] = $true }
    $presentMonTraceReadiness['verified'] = ($null -ne $readyUtc)
    $presentMonTraceReadiness['readyUtc'] = $readyUtc
    $presentMonTraceReadiness['waitedMs'] = [int]((Get-Date) - $waitStartedUtc).TotalMilliseconds
    $presentMonTraceReadiness['timeoutSeconds'] = $ReadyTimeoutSeconds
    $presentMonTraceReadiness['reason'] = $(if ($null -ne $readyUtc) { $null } elseif ($proc.HasExited) { "PresentMon exited (rc=$($proc.ExitCode)) before trace readiness was observed" } else { "trace readiness not observed within $ReadyTimeoutSeconds s ($lastDetail)" })
    if ($proc.HasExited -and $proc.ExitCode -ne 0) {
        throw "PRESENTMON_FAILED rc=$($proc.ExitCode) (6 = ETW access denied: the agent account needs 'Performance Log Users')"
    }
    return $proc
}

function Get-PresentMonSessionName([string]$Id) {
    # UM-PRESENTMON-STOP-1: one ETW session name per job, so --stop_existing_session and the clean
    # stop below touch only THIS job's session (PresentMon 2.5.1 --help: names are case-insensitive;
    # the default "PresentMon" is shared by every capture on the host). Only [A-Za-z0-9_-] survive and
    # the TAIL of the job id is kept (its timestamp is the unique part), so the name stays short.
    $safe = [string]$Id -replace '[^A-Za-z0-9_-]', '-'
    if ($safe.Length -gt 119) { $safe = $safe.Substring($safe.Length - 119) }
    "MLVAttr3-$safe"
}

function Invoke-PresentMonSessionTerminate([string]$SessionName, [int]$TimeoutSeconds = 10) {
    # UM-PRESENTMON-STOP-1: `PresentMon --session_name <name> --terminate_existing_session` stops the
    # named ETW session and exits (2.5.1 --help). The capturing process then sees its trace end and
    # flushes its CSV. --no_csv: this helper must never write a CSV of its own.
    $helperExitCode = $null
    $timedOut = $false
    $helperError = $null
    try {
        $helper = Start-Process -FilePath (Join-Path $Cache $PresentMonName) -ArgumentList @('--session_name', $SessionName, '--terminate_existing_session', '--no_csv') -PassThru -WindowStyle Hidden
        if ($helper.WaitForExit($TimeoutSeconds * 1000)) {
            $helperExitCode = $helper.ExitCode
        } else {
            $timedOut = $true
            try { $helper.Kill() } catch { $helperError = $_.Exception.Message }
        }
    } catch {
        $helperError = $_.Exception.Message
    }
    [pscustomobject]@{ exitCode = $helperExitCode; timedOut = $timedOut; error = $helperError }
}

# UM-PRESENTMON-ORPHAN-SWEEP-1 >>> (this card's text in the default job is bracketed like this; test_dual_venue_evidence strips every region to prove the rest is byte-identical to the pinned baseline)
function Get-PresentMonProcessSnapshot() {
    # UM-SWEEP-OWNER-PRESENTMONSERVICE-1 (Bachelor, 2026-10-03): the liveness check used to be `Get-Process -Name 'PresentMon*'`, which also matches the always-running PresentMonService (Intel
    # PresentMon's service, the owner's) -- that process never owns a capture session of this harness, yet it skipped the sweep on both Bachelor legs, so the sweep could never run there.
    # r2 (hub ruling on sol blocker 1, fable): a `PresentMon*` process is NOT live only when it is POSITIVELY identified as something that never owns a capture: (a) its pid is the ProcessId of a
    # registered Windows service (Win32_Service -- the owner's PresentMonService; recorded with the service name), or (b) its path is readable, it is neither the pinned image nor the pinned path,
    # and its image name is not a capture image (PresentMon, PresentMon-<version>-x64, ...). Everything else is LIVE: the pinned executable (image name equal to the pinned one, case-insensitive,
    # no extension, e.g. PresentMon-2.5.1-x64; or the pinned cache path), an unreadable path that is no registered service (an unidentified process may own a capture), a foreign capture image.
    # Every candidate records pathReadable (a boolean -- never the path text). The process list and the service lookup are read with -ErrorAction Stop: a host whose list or lookup cannot be read
    # throws, and the sweep records the error and touches nothing (it never reads an unreadable list or an unanswered lookup as "no capture alive").
    # operators only: the publish-write scan (attr3_publish_write_scan.ps1, R4) allowlists static members, and the path is compared as written (no GetFullPath: it expands 8.3 short names, so a runner TEMP spelled RUNNER~1 would never equal the process's own path -- the image name, not the path, is what keeps the pinned capture live then)
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r2 (Dot advisory on #707, hub-confirmed): a readable path is no identity -- a second harness started with -PresentMonName PresentMon-custom.exe under
    # the same agent account has one -- so a readable-path process that is no service and no capture image is LIVE now (reason readable_path_not_a_registered_service), never excluded on its path.
    # Excluded (not live at all) is a registered service only. A live process may still be no capture blocker for scope harness_sessions, but only on POSITIVE identity recorded in
    # nonCaptureIdentity (Get-PresentMonParentIdentity: the Intel PresentMonService under IntelGraphicsSoftware.Service.exe); Get-PresentMonCaptureBlockerId reads nothing else.
    # r3 (sol B2 on 2519ce4f, Dot advisory, hub-confirmed): the enumeration was `Get-Process -Name 'PresentMon*'`, but -PresentMonName accepts any `<name>.exe` (capture.exe): a live capture
    # under such a name was never seen, so beside the identified Intel service the scope was harness_sessions and the sweep terminated that harness's LIVE MLVAttr3-* session. Every process is
    # enumerated now; a process is a CANDIDATE capture owner when ANY of these holds: its image name starts with PresentMon; it equals the configured -PresentMonName (case-insensitive, no
    # extension); its image path is the pinned cache path; its main module's SHA-256 is the pinned one (read best-effort, only for a readable path whose file has the pinned file's length);
    # its command line (Win32_Process.CommandLine) names an MLVAttr3- session or a --session_name / -session_name argument. A candidate is classified exactly as before (live, or excluded as a
    # registered service), except that a session-naming command line is live with no identity read (reason capture_session_command_line). The sweeping job itself ($PID) is never a candidate.
    # The command lines are ONE Win32_Process query: if it throws, commandLineError is set and every consumer fails closed (no scope, no destructive action); a single process whose command
    # line reads empty is no candidate by that alone, and is counted in unreadableCommandLineCount.
    # r4 (Dot advisory on a79a5a89, hub-confirmed): "no candidate by that alone" dropped a process whose path is unreadable AND whose command line reads empty with no record -- a capture.exe
    # whose identity cannot be read at all. Beside the identified Intel service the scope was harness_sessions and the sweep could terminate that capture's live MLVAttr3-* session (base 038ba335
    # skipped). A process with no readable command line that no route names (its path readable or not) is now an UNIDENTIFIED possible owner (in `unidentified`, which the
    # harness_sessions scope refuses on) unless its pid is a registered service's ProcessId -- the one positive non-ownership evidence (session 0 is none; see below). The pinned image hash
    # is read with the module's large-block reader (a file's content is never read twice in this job's text; test_attr3_owner_clip_stage_stall).
    $pinnedName = ([string]$PresentMonName) -replace '\.[A-Za-z0-9]{1,4}$', ''
    $pinnedPath = Join-Path ([string]$Cache) ([string]$PresentMonName)
    $captureImagePattern = '^PresentMon([-_.]?(\d|x64|x86|console|capture|cli)|$)'
    $sessionCommandLinePattern = '(?i)(MLVAttr3-|(^|[\s"])--?session_name([\s"=]|$))'
    $pinnedSha = [string]$PresentMonSha
    $pinnedLength = $null
    try { if ($pinnedSha.Trim() -ne '' -and (Test-Path -LiteralPath $pinnedPath)) { $pinnedLength = (Get-ChildItem -LiteralPath $pinnedPath -ErrorAction Stop).Length } } catch { $pinnedLength = $null }
    $commandLines = @{}
    $commandLineError = $null
    try {
        # r4 (adversary A1 on 9ebee964): the row's image name is kept so a command line is used only for the process it was read from (a pid reused between this query and the
        # enumeration below carries another image name; its stale command line then counts as unreadable and the process is held)
        # r5 (sol B1 on 2c226cd8, folds ATTR-CUDA-PRESENTMON-SAME-NAME-PID-GENERATION-1): the name is no identity -- a capture.exe that exits and a later capture.exe at the same pid share
        # it. Each row keeps its CreationDate as a UTC instant; the command line is used only when that instant equals the enumerated process's own StartTime (UTC), read below
        foreach ($row in @(Get-CimInstance -ClassName Win32_Process -Property ProcessId, CommandLine, Name, CreationDate -ErrorAction Stop)) { $commandLines[[int]$row.ProcessId] = [pscustomobject]@{ commandLine = [string]$row.CommandLine; name = [string]$row.Name; created = (ConvertTo-PresentMonUtcInstant $row.CreationDate) } }
    } catch {
        $commandLineError = $_.Exception.Message
    }
    $unreadableCommandLineCount = 0
    $live = @()
    $liveDetail = @()
    $excluded = @()
    $unreadableIdentity = @()
    $jobSession = Get-PresentMonProcessSessionId $null
    foreach ($candidate in @(Get-Process -ErrorAction Stop)) {
        $candidateId = [int]$candidate.Id
        if ($candidateId -eq $PID) { $jobSession = Get-PresentMonProcessSessionId $candidate; continue }
        # r5 (sol B1): a process is (pid, creation instant). Path opens the pid at the moment it is read, so the instant is read before the path and again after it: an instant that is
        # unreadable or that changed means the path may be another process's, and it is not used (an unreadable path only ever keeps a process live or held, never clears it)
        $started = $null
        try { $started = ConvertTo-PresentMonUtcInstant $candidate.StartTime } catch { $started = $null }
        $candidatePath = ''
        try { $candidatePath = [string]$candidate.Path } catch { $candidatePath = '' }
        $startedAfterPath = $null
        # r5 adversary A1 on 5e3d8a4c: Process.StartTime is cached by the object after its first read, so the second read is a FRESH process object for the pid (an exited pid throws)
        try { $startedAfterPath = ConvertTo-PresentMonUtcInstant (Get-Process -Id $candidateId -ErrorAction Stop).StartTime } catch { $startedAfterPath = $null }
        if ($null -eq $started -or $started -ne $startedAfterPath) { $candidatePath = '' }
        $pathReadable = ($candidatePath -ne '')
        $candidateName = [string]$candidate.Name
        $commandLine = ''
        # the CIM row (read BEFORE this enumeration) is this process's only when its name AND its creation instant equal the enumerated process's: one instant read at both ends means
        # one process held the pid throughout, so the enumerated name and session are its too. Anything unreadable leaves the command line unread (held below, never "same process")
        if ($commandLines.ContainsKey($candidateId) -and (Test-PresentMonIdentityText ([string]$commandLines[$candidateId].name -replace '\.exe$', '') $candidateName) -and $null -ne $started -and $null -ne $commandLines[$candidateId].created -and $commandLines[$candidateId].created -eq $started -and $started -eq $startedAfterPath) { $commandLine = [string]$commandLines[$candidateId].commandLine }
        if ($null -eq $commandLineError -and $commandLine.Trim() -eq '') { $unreadableCommandLineCount = $unreadableCommandLineCount + 1 }
        $namesSession = ($commandLine -match $sessionCommandLinePattern)
        $pinnedHash = $false
        if ($pathReadable -and $null -ne $pinnedLength) {
            try {
                if ((Get-ChildItem -LiteralPath $candidatePath -ErrorAction Stop).Length -eq $pinnedLength) { $pinnedHash = (Test-PresentMonIdentityText ([string](Get-AttrCudaFileSha256Blocks -Path $candidatePath -TracePath $Trace -Label 'presentmon-candidate-image-hash').sha256) $pinnedSha) }
            } catch { $pinnedHash = $false }
        }
        if (-not ($candidateName.StartsWith('PresentMon', 'OrdinalIgnoreCase') -or (Test-PresentMonIdentityText $candidateName $pinnedName) -or ($pathReadable -and (Test-PresentMonIdentityText $candidatePath $pinnedPath)) -or $pinnedHash -or $namesSession)) {
            # r4: no route names it, but with no readable command line nothing says it is no capture either (a readable path is no identity: a renamed, non-pinned copy has one --
            # r4 adversary A1): held for the non-ownership evidence below
            if ($null -eq $commandLineError -and $commandLine.Trim() -eq '') { $unreadableIdentity += [pscustomobject]@{ name = $candidateName; pid = $candidateId; pathReadable = $pathReadable; session = (Get-PresentMonProcessSessionId $candidate); started = $started } }
            continue
        }
        $reason = $null
        $serviceName = $null
        $parent = [ordered]@{ nonCaptureIdentity = $null; parentName = $null; parentPid = $null; identityError = $null }
        if (Test-PresentMonIdentityText $candidateName $pinnedName) { $reason = 'pinned_image_name' }
        elseif ($pathReadable -and (Test-PresentMonIdentityText $candidatePath $pinnedPath)) { $reason = 'pinned_image_path' }
        elseif ($pinnedHash) { $reason = 'pinned_image_sha256' }
        elseif ($namesSession) { $reason = 'capture_session_command_line' }
        else {
            $registered = @(Get-CimInstance -ClassName Win32_Service -Filter "ProcessId = $candidateId" -ErrorAction Stop | Where-Object { [int]$_.ProcessId -eq $candidateId })
            if ($registered.Count -gt 0) { $serviceName = [string]$registered[0].Name }
            else {
                if (-not $pathReadable) { $reason = 'unreadable_path_not_a_registered_service' }
                elseif ($candidateName -imatch $captureImagePattern) { $reason = 'capture_image_name' }
                else { $reason = 'readable_path_not_a_registered_service' }
                $parent = Get-PresentMonParentIdentity -ProcessId $candidateId -Name $candidateName -Started $started
            }
        }
        if ($null -ne $reason) {
            $live += $candidateId
            $liveDetail += [ordered]@{ name = $candidateName; pid = $candidateId; pathReadable = $pathReadable; reason = $reason; nonCaptureIdentity = $parent.nonCaptureIdentity; parentName = $parent.parentName; parentPid = $parent.parentPid; identityError = $parent.identityError }
        } else {
            $excluded += [ordered]@{ name = $candidateName; pid = $candidateId; service = $serviceName; pathReadable = $pathReadable; nonCaptureIdentity = 'registered_service' }
        }
    }
    # r4: the held processes are judged once the enumeration is complete. The ONE positive non-ownership evidence is a registered service's pid, read in ONE Win32_Service query (a failure
    # throws: the sweep records the error and touches nothing). Session 0 is NOT evidence (r4 adversary A2: another harness may run its job, and so its capture, in session 0); the
    # sessions are recorded for the diagnosis only (the job's own, and each unidentified process's).
    $unidentified = @()
    $serviceCount = 0
    $servicePids = @{}
    if ($unreadableIdentity.Count -gt 0) {
        foreach ($serviceRow in @(Get-CimInstance -ClassName Win32_Service -Property ProcessId, Name -ErrorAction Stop)) { if ([int]$serviceRow.ProcessId -gt 0) { $servicePids[[int]$serviceRow.ProcessId] = [string]$serviceRow.Name } }
    }
    foreach ($held in $unreadableIdentity) {
        if ($servicePids.ContainsKey([int]$held.pid)) { $serviceCount = $serviceCount + 1; continue }
        $unidentified += [ordered]@{ name = $held.name; pid = $held.pid; pathReadable = $held.pathReadable; sessionId = $held.session.sessionId; sessionError = $held.session.error; startedUtc = $held.started }
    }
    $nonOwnership = [ordered]@{ jobSessionId = $jobSession.sessionId; jobSessionError = $jobSession.error; heldCount = $unreadableIdentity.Count; registeredServiceCount = $serviceCount }
    return [pscustomobject]@{ live = @($live); liveDetail = @($liveDetail); excluded = @($excluded); commandLineError = $commandLineError; unreadableCommandLineCount = $unreadableCommandLineCount; unidentified = @($unidentified); unidentifiedNonOwnership = $nonOwnership }
}

function ConvertTo-PresentMonUtcInstant($Stamp) {
    # r5 (sol B1): a creation stamp (Win32_Process.CreationDate, Process.StartTime) as the text of its UTC instant truncated to the microsecond CIM carries
    # (yyyy-MM-ddTHH:mm:ss.ffffffZ), so the two reads of one process compare equal; $null when it is missing or no date. A DateTimeOffset gives its UtcDateTime, a DateTime its ToUniversalTime()
    if ($null -eq $Stamp) { return $null }
    $utc = $null
    try {
        if ($Stamp -is [DateTimeOffset]) { $utc = $Stamp.UtcDateTime }
        elseif ($Stamp -is [datetime]) { $utc = $Stamp.ToUniversalTime() }
    } catch { $utc = $null }
    if ($null -eq $utc) { return $null }
    # the round-trip text (culture-invariant) cut to its six fractional digits: one string per instant, compared with -eq
    return ($utc.ToString('o').Substring(0, 26) + 'Z')
}
function Get-PresentMonProcessSessionId($Process) {
    # r4: the typed session probe, recorded for the diagnosis only (never evidence) -- Process.SessionId comes from the system's process list (no handle on the process is opened, so it
    # reads for a process whose path does not). A null process, a missing or null value, a getter that throws (PowerShell reads it as null), or a value that is no integer is an error.
    $probe = [ordered]@{ sessionId = $null; error = $null }
    if ($null -eq $Process) { $probe['error'] = 'process_not_enumerated'; return [pscustomobject]$probe }
    try {
        $raw = $Process.SessionId
        if ($null -eq $raw -or -not ([string]$raw -match '^\d+$')) { $probe['error'] = 'session_id_unreadable' }
        else { $probe['sessionId'] = [int]$raw }
    } catch {
        $probe['error'] = 'session_id_read_failed: ' + $_.Exception.Message
    }
    return [pscustomobject]$probe
}

function Test-PresentMonIdentityText([string]$Text, [string]$Expected) {
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r7 (r6 adversary A1 on 836a3d61): every name, path, hash and identity the sweep compares is compared ORDINALLY, case-insensitive. PowerShell's
    # -eq / -ieq / -in / -like are culture-sensitive and ignore U+00AD, U+200B and U+0000, so `PresentMonSer<U+00AD>vice` read as PresentMonService and got the Intel identity. Equal lengths plus
    # an OrdinalIgnoreCase prefix is String.Equals OrdinalIgnoreCase (that comparison maps each UTF-16 unit to one unit), in the members the template scan admits.
    return ($Text.Length -eq $Expected.Length -and $Text.StartsWith($Expected, 'OrdinalIgnoreCase'))
}

function Get-PresentMonParentIdentity([int]$ProcessId, [string]$Name, $Started = $null) {
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r2: the ONE positive identity that lets a live, unregistered PresentMon* out of the harness_sessions blockers -- the Bachelor shape, image name exactly
    # PresentMonService AND its parent (Win32_Process ParentProcessId, then that process's Name) exactly IntelGraphicsSoftware.Service.exe. Any other name reads no parent and has no identity. The
    # parent must have started no later than the child (CreationDate), so a parent pid reused after the real parent exited is no evidence. Every read that fails, throws, finds no single row or no
    # CreationDate is recorded in identityError and leaves nonCaptureIdentity null: the process stays a blocker (fail closed). parentName and parentPid are recorded as read.
    $result = [ordered]@{ nonCaptureIdentity = $null; parentName = $null; parentPid = $null; identityError = $null }
    if (-not (Test-PresentMonIdentityText $Name 'PresentMonService')) { return $result }
    try {
        $self = @(Get-CimInstance -ClassName Win32_Process -Filter "ProcessId = $ProcessId" -ErrorAction Stop | Where-Object { [int]$_.ProcessId -eq $ProcessId })
        if ($self.Count -ne 1) { $result['identityError'] = "process_row_count=$($self.Count)"; return $result }
        # r5 (sol B1): this row is read after the enumeration; it is the enumerated process's only when its name and its creation instant equal that process's (Name, StartTime as UTC):
        # a pid reused in between (the Intel service restarted, or another process under the name) carries another instant. An unreadable StartTime is no identity (fail closed)
        if (-not (Test-PresentMonIdentityText ([string]$self[0].Name -replace '\.exe$', '') $Name)) { $result['identityError'] = 'process_row_name_changed'; return $result }
        $selfCreated = ConvertTo-PresentMonUtcInstant $self[0].CreationDate
        if ($null -ne $self[0].CreationDate -and ($null -eq $Started -or $null -eq $selfCreated -or $selfCreated -ne $Started)) { $result['identityError'] = 'process_creation_instant_unbound'; return $result }
        $parentId = [int]$self[0].ParentProcessId
        $result['parentPid'] = $parentId
        $parentRows = @(Get-CimInstance -ClassName Win32_Process -Filter "ProcessId = $parentId" -ErrorAction Stop | Where-Object { [int]$_.ProcessId -eq $parentId })
        if ($parentRows.Count -ne 1) { $result['identityError'] = "parent_row_count=$($parentRows.Count)"; return $result }
        $result['parentName'] = [string]$parentRows[0].Name
        if ($null -eq $self[0].CreationDate -or $null -eq $parentRows[0].CreationDate) { $result['identityError'] = 'creation_date_unreadable'; return $result }
        # r2 (adversary A1): compare INSTANTS, never wall clocks (a parent started after the child across a DST change reads earlier on the wall clock): a DateTimeOffset by its UtcDateTime, a
        # DateTime by ToUniversalTime() (CIM's local DateTime keeps its daylight/standard side, so the repeated hour converts to the right instant)
        $instants = @()
        foreach ($stamp in @($self[0].CreationDate, $parentRows[0].CreationDate)) {
            if ($stamp -is [DateTimeOffset]) { $instants += $stamp.UtcDateTime }
            else { $instants += ([datetime]$stamp).ToUniversalTime() }
        }
        # r7 (adversary A1 on 0805902c): the stamps are wall-clock, so a stamp later than now means the clock stepped back since that process started -- a parent pid reused after the
        # step can then read EARLIER than the child -- and their order is no evidence (fail closed)
        $nowUtc = (Get-Date).ToUniversalTime()
        if ($instants[0] -gt $nowUtc -or $instants[1] -gt $nowUtc) { $result['identityError'] = 'creation_instant_after_now'; return $result }
        # r8 (r7 adversary A1 on 6d30ac14, hub ruling): the order is evidence only when it is PROVEN -- both stamps strictly before this sweep's own start instant (a process created
        # during the sweep may follow a step the stamps cannot show), no step seen during the sweep (the clock now earlier than that start), and the parent strictly earlier than the
        # child. A sweep start that was never recorded is no proof. Anything else is no identity: the pid stays a harness_sessions blocker (the pre-PR behaviour)
        $sweepStartUtc = $script:presentMonSweepStartUtc
        if (-not ($sweepStartUtc -is [datetime])) { $result['identityError'] = 'sweep_start_unknown'; return $result }
        if ($nowUtc -lt $sweepStartUtc) { $result['identityError'] = 'clock_stepped_back_during_sweep'; return $result }
        if ($instants[0] -ge $sweepStartUtc -or $instants[1] -ge $sweepStartUtc) { $result['identityError'] = 'creation_instant_not_before_sweep_start'; return $result }
        if ($instants[1] -gt $instants[0]) { $result['identityError'] = 'parent_started_after_child'; return $result }
        if ($instants[1] -eq $instants[0]) { $result['identityError'] = 'parent_started_with_child'; return $result }
        if (Test-PresentMonIdentityText $result.parentName 'IntelGraphicsSoftware.Service.exe') { $result['nonCaptureIdentity'] = 'intel_graphics_presentmonservice' }
        else { $result['identityError'] = 'parent_not_intel_graphics_service' }
    } catch {
        $result['nonCaptureIdentity'] = $null
        $result['identityError'] = 'parent_read_failed: ' + $_.Exception.Message
    }
    return $result
}

function Get-PresentMonLiveProcessId() {
    # the ids of every live capture-mode PresentMon (the pinned executable) on the host -- any of them may own a capture, and so a session; the sweep asks this before the scan, after it, and before each action it takes
    return @((Get-PresentMonProcessSnapshot).live)
}

function Get-PresentMonCaptureBlockerId($Snapshot) {
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 (Bachelor, 2026-10-27): the live processes that may own an MLVAttr3-* session. That namespace is this harness's own, and only a capture-mode PresentMon
    # creates one: the pinned image (by name or path) or any capture image name (another pinned version, its path readable or not). A live PresentMon* whose image name is no capture image stays live
    # for the default `PresentMon` session, which any console capture may own, but it can never own an MLVAttr3-* session. On Bachelor that process is Intel's PresentMonService (a child of
    # IntelGraphicsSoftware.Service.exe, itself no registered service, its path unreadable to the agent): it skipped the whole sweep on every leg, so the MLVAttr3-* session a lease tree-kill left at
    # 20:06:20Z starved every later capture (no CSV on 16 of 16 cuda legs).
    # r2 (Dot advisory on #707, hub-confirmed): this used to keep only capture-image NAMES, so a second harness's live `PresentMon-custom` (a permitted -PresentMonName that misses the name pattern)
    # was no blocker and the sweep stopped its live MLVAttr3-* capture. Now every live pid is a blocker unless its detail carries POSITIVE identity (nonCaptureIdentity, recorded by
    # Get-PresentMonProcessSnapshot); a pid with no detail, a missing or an unknown identity stays a blocker. The scope choice and both re-checks (Get-PresentMonSweepBlockerId) ask only this.
    $identified = @(@($Snapshot.liveDetail) | Where-Object { $null -ne $_ -and ((Test-PresentMonIdentityText ([string]$_.nonCaptureIdentity) 'registered_service') -or (Test-PresentMonIdentityText ([string]$_.nonCaptureIdentity) 'intel_graphics_presentmonservice')) } | ForEach-Object { [int]$_.pid })
    return @(@($Snapshot.live) | Where-Object { $identified -notcontains [int]$_ } | ForEach-Object { [int]$_ })
}

function Get-PresentMonSweepBlockerId([string]$Scope, $Snapshot = $null) {
    # the processes that stop a sweep of this scope: every live PresentMon for 'all' (the default session is among the names), every live one without positive non-capture identity for
    # 'harness_sessions' (MLVAttr3-* names only) -- the same helper the scope choice uses
    # r3: a snapshot whose command lines could not be read cannot see a capture under a name outside PresentMon*: it throws, so the sweep records the typed error and touches nothing more
    # r4: returns { live; unidentified }: for 'harness_sessions' unidentified is every possible capture owner whose identity could not be read and that no non-ownership evidence covers
    # (Get-PresentMonProcessSnapshot); either list non-empty stops the sweep. The scope choice passes the snapshot it already took; every re-check takes a fresh one.
    $snapshot = $Snapshot
    if ($null -eq $snapshot) { $snapshot = Get-PresentMonProcessSnapshot }
    if ($null -ne $snapshot.commandLineError) { throw ('capture_owner_command_lines_unreadable: ' + $snapshot.commandLineError) }
    if (Test-PresentMonIdentityText $Scope 'harness_sessions') { return [pscustomobject]@{ live = @(Get-PresentMonCaptureBlockerId $snapshot); unidentified = @(@($snapshot.unidentified) | Where-Object { $null -ne $_ } | ForEach-Object { [int]$_.pid }) } }
    return [pscustomobject]@{ live = @($snapshot.live); unidentified = @() }
}

function Get-PresentMonLogmanTimeoutSecond() {
    # UM-SWEEP-LOGMAN-BOUND-1: the deadline of every logman call the sweep makes -- 15 s (a test sets $presentMonLogmanTimeoutSeconds to shorten it)
    $rawConfigured = $null
    try { $rawConfigured = $presentMonLogmanTimeoutSeconds } catch { $rawConfigured = $null }
    if ($null -ne $rawConfigured) {
        $configured = [int]$rawConfigured
        if ($configured -gt 0) { return $configured }
    }
    return 15
}

function Format-PresentMonSessionTerminateText($Terminate) {
    # r2 (sol blocker 2): the outcome of a PresentMon --terminate_existing_session helper as one line for a reason or a trace; '<not issued>' when none ran
    if ($null -eq $Terminate) { return '<not issued>' }
    return "exitCode:$($Terminate.exitCode) timedOut:$($Terminate.timedOut) error:$($Terminate.error)"
}

function Get-PresentMonEtsListing() {
    # UM-SWEEP-LISTING-RETRY-1: `logman query -ets` fails now and then with a transient error (UM, 2026-10-03: "GUID passed was not recognized" in two full listings), so a failing listing is asked
    # for once more before it is believed. Returns the listing the way Get-AttrCudaEtsSessionListing does, plus how many attempts it took.
    $listing = Get-AttrCudaEtsSessionListing -LogmanPath ([string]$presentMonLogmanPath) -TimeoutSeconds (Get-PresentMonLogmanTimeoutSecond)
    $attempts = 1
    if ($null -ne $listing.error -or $listing.exitCode -ne 0) {
        Start-Sleep -Milliseconds 500
        $listing = Get-AttrCudaEtsSessionListing -LogmanPath ([string]$presentMonLogmanPath) -TimeoutSeconds (Get-PresentMonLogmanTimeoutSecond)
        $attempts = 2
    }
    return [pscustomobject]@{ exitCode = $listing.exitCode; text = $listing.text; error = $listing.error; timedOut = $listing.timedOut; attempts = $attempts }
}

# BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1 (Bachelor, 2026-12-07; lane-BACHELOR-PRESENTMON-ORPHAN-1 r1): the legacy sweep below can never run on Bachelor. Under the Limited agent token
# Intel's SYSTEM PresentMonService has no readable StartTime, so its identity cannot bind and it is a live blocker (presentmon_process_alive); and Idle, System and ~90 more always have
# no readable command line (capture_owner_unidentified). An orphaned MLVAttr3-<jobId> session of a pre-upgrade job killed at 2026-12-05T23:42:46Z starved every capture for 35.5 h
# (reaped once by operator action in BACHELOR-PRESENTMON-ORPHAN-1). Pre-upgrade sessions lacking a bound v1 owner record fail closed as owner_record_absent; every post-upgrade capture
# writes logs\<jobId>.presentmon-owner.json (Write-AttrCudaPresentMonOwnerRecord) before spawning PresentMon so Invoke-PresentMonOwnSessionSweep prevents future orphan starvation
# using only that owner record, Win32_Process liveness, and the agent's running\ markers as an extra veto. The default PresentMon session and every non-MLVAttr3 name are never candidates;
# the legacy logic then runs unchanged.
function Test-PresentMonOrdinalText([string]$Text, [string]$Expected) {
    # case-SENSITIVE ordinal equality (the record schema, the session name round trip), in the members the template scan admits
    return ($Text.Length -eq $Expected.Length -and $Text.StartsWith($Expected, 'Ordinal'))
}

function ConvertTo-PresentMonOwnerRecordUtc($Value) {
    # a record time as a UTC DateTime, or $null. ConvertFrom-Json turns an ISO text into a DateTime (Kind Utc for a Z text, Local for an offset text), so a DateTime of Kind Utc or Local
    # is read as its instant; Kind Unspecified, any other type, or a text that is no ISO UTC stamp is unreadable
    if ($Value -is [datetime]) {
        if ($Value.Kind -eq 'Utc') { return $Value }
        if ($Value.Kind -eq 'Local') { return $Value.ToUniversalTime() }
        return $null
    }
    if ($Value -is [DateTimeOffset]) { return $Value.UtcDateTime }
    if ($Value -is [string] -and $Value -cmatch '^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d{1,7})?Z\z') {
        try { return ([DateTimeOffset]$Value).UtcDateTime } catch { return $null }
    }
    return $null
}

function Get-PresentMonEtsSessionNames([string]$ListingText) {
    # every session name a `logman query -ets` listing shows: the rows after the rule line, up to the first blank line; a name is the text before the last two columns (type, status),
    # so a name with spaces is kept whole. Evidence for the foreign-session post-check only (never a candidate list)
    $names = @()
    $inRows = $false
    foreach ($line in @([string]$ListingText -split "\r?\n")) {
        if (-not $inRows) { if ($line -match '^\s*-{10,}\s*$') { $inRows = $true }; continue }
        if ($line.Trim() -eq '') { break }
        if ($line -match '^\s*(.+?)\s+\S+\s+\S+\s*$') { $names += $Matches[1] }
    }
    return $names
}

function Get-PresentMonIntelServicePid() {
    # the ids of every PresentMonService process (Name and Id are readable under a Limited token; Path and StartTime are never read here), as { pids; error }.
    # r2 (r1 adversary pass 3 A5): a census that failed is error 'census_failed' and never an empty census (an empty one would fabricate a lost service); only the
    # cmdlet's own no-such-process answer is an empty census
    $census = [ordered]@{ pids = @(); error = $null }
    $found = @()
    try { $found = @(Get-Process -Name 'PresentMonService' -ErrorAction Stop) }
    catch {
        if ([string]$_.FullyQualifiedErrorId -like 'NoProcessFoundForGivenName*') { $found = @() }
        else { $census['error'] = 'census_failed'; return $census }
    }
    try { $census['pids'] = @($found | ForEach-Object { [int]$_.Id } | Sort-Object) } catch { $census['pids'] = @(); $census['error'] = 'census_failed' }
    return $census
}

function Get-PresentMonMarkerTopLevelKeyState([string]$Text) {
    # r3 (Gemini Reviewer 3 B1+B2): scan ONLY depth-1 property names of the root JSON object.
    # Rejects \u escapes inside top-level key names (blocking "child\u0050id"), duplicate top-level keys
    # (including case-insensitive collisions), and missing/wrongly-cased jobId, while allowing PS 5.1
    # \u003c/\u003e/\u0026/\u0027 escapes in string values and nested "phase" keys (admission.holderLost[*].phase, leaseRelease.phase).
    $res = [ordered]@{ ok = $false }
    $len = $Text.Length
    $i = 0
    while ($i -lt $len -and ($Text[$i] -eq ' ' -or $Text[$i] -eq "`t" -or $Text[$i] -eq "`r" -or $Text[$i] -eq "`n")) { $i++ }
    if ($i -ge $len -or $Text[$i] -ne '{') { return $res }
    $depth = 0
    $expectKey = $false
    $seenTopKeys = @{}
    $jobIdSeen = $false
    while ($i -lt $len) {
        $ch = $Text[$i]
        if ($ch -eq '"') {
            $isTopKey = ($depth -eq 1 -and $expectKey)
            $i++
            $keyStart = $i
            $escaped = $false
            $closed = $false
            while ($i -lt $len) {
                $sc = $Text[$i]
                if ($escaped) {
                    $escaped = $false
                } elseif ($sc -eq '\') {
                    $escaped = $true
                } elseif ($sc -eq '"') {
                    $closed = $true
                    break
                }
                $i++
            }
            if (-not $closed) { return $res }
            if ($isTopKey) {
                $rawKey = $Text.Substring($keyStart, $i - $keyStart)
                if ($rawKey -cmatch '\\') { return $res }
                if ($seenTopKeys.ContainsKey($rawKey)) { return $res }
                $seenTopKeys[$rawKey] = $true
                if (Test-PresentMonOrdinalText $rawKey 'jobId') { $jobIdSeen = $true }
                $expectKey = $false
            }
            $i++
            continue
        }
        if ($ch -eq '{' -or $ch -eq '[') {
            $depth++
            if ($depth -eq 1) { $expectKey = ($ch -eq '{') }
            else { $expectKey = $false }
        } elseif ($ch -eq '}' -or $ch -eq ']') {
            $depth--
            if ($depth -lt 0) { return $res }
            if ($depth -eq 0) {
                $i++
                break
            }
            $expectKey = $false
        } elseif ($depth -eq 1) {
            if ($ch -eq ',') { $expectKey = $true }
            elseif ($ch -eq ':') { $expectKey = $false }
        }
        $i++
    }
    while ($i -lt $len -and ($Text[$i] -eq ' ' -or $Text[$i] -eq "`t" -or $Text[$i] -eq "`r" -or $Text[$i] -eq "`n")) { $i++ }
    if ($depth -ne 0 -or $i -lt $len -or -not $jobIdSeen) { return $res }
    $res['ok'] = $true
    return $res
}

function Get-PresentMonAgentMarkerState() {
    # the agent's running\ markers (ultra-magnus-agent.ps1 writes <inbox id>.started.json there, with childPid once the job is launched): a folder that cannot be read, any unresolved
    # marker tmp or unparseable marker, or no readable marker naming THIS job's $PID skips the whole own-name phase. childPids is every marker's child pid (the veto list). Read
    # again around each destructive re-check (r1 adversary A9, pass 2 A4: a marker the agent publishes after the first census still vetoes)
    # r1 adversary A2: a marker is ONE JSON object (its text starts with '{'; ConvertFrom-Json unwraps a one-element array) and childPid is a JSON integer.
    # r1 adversary pass 2 A5: its jobId is the file's own name (the agent's binding), no key is duplicated, a launched marker carries a childPid, and the leaf is no link.
    # Anything else is unresolved
    $state = [ordered]@{ skippedReason = $null; childPids = @() }
    $runDir = Join-Path ([string]$Root) 'running'
    $items = $null
    try {
        [void](Assert-AttrCudaNoLinkBelowRoot -TrustedRoot ([string]$Root) -Path $runDir)
        $items = @(Get-ChildItem -LiteralPath $runDir -Force -ErrorAction Stop)
    } catch {
        $state['skippedReason'] = 'agent_markers_unreadable'
        return $state
    }
    $unresolved = $false
    $childPids = @()
    foreach ($item in $items) {
        $itemName = [string]$item.Name
        if ($itemName -match '(?i)\.tmp\z') { $unresolved = $true; continue }
        if ($itemName -notmatch '(?i)\.started\.json\z') { continue }
        $marker = $null
        $markerText = ''
        try {
            [void](Assert-AttrCudaNoLinkBelowRoot -TrustedRoot ([string]$Root) -Path (Join-Path $runDir $itemName))
            $markerText = [string](Get-Content -LiteralPath $item.FullName -Raw -ErrorAction Stop)
            if ($markerText -notmatch '^\s*\{') { throw 'marker is no JSON object' }
            if (-not (Get-PresentMonMarkerTopLevelKeyState $markerText)['ok']) { throw 'marker top-level keys invalid' }
            $marker = $markerText | ConvertFrom-Json -ErrorAction Stop
        } catch { $unresolved = $true; continue }
        if ($null -eq $marker -or $marker -isnot [System.Management.Automation.PSCustomObject]) { $unresolved = $true; continue }
        $jobIdProperty = $marker.PSObject.Properties['jobId']
        if ($null -eq $jobIdProperty -or $jobIdProperty.Value -isnot [string] -or -not (Test-PresentMonOrdinalText ([string]$jobIdProperty.Value) $itemName.Substring(0, $itemName.Length - 13))) { $unresolved = $true; continue }
        # r2 (r1 adversary pass 3 A3): the phase is exactly one of the agent's three (admission-wait, launching, launched); a marker with NO phase is the agent's legacy
        # launched form. Any other phase (null, a non-string, an unknown or differently cased word, or one holding zero-width chars) is unresolved, and a launched marker with no childPid is unresolved
        $phaseProperty = $marker.PSObject.Properties['phase']
        $markerPhase = $null
        if ($null -eq $phaseProperty) { $markerPhase = 'launched' }
        elseif ($phaseProperty.Value -is [string]) {
            $rawPhase = [string]$phaseProperty.Value
            if (Test-PresentMonOrdinalText $rawPhase 'admission-wait') { $markerPhase = 'admission-wait' }
            elseif (Test-PresentMonOrdinalText $rawPhase 'launching') { $markerPhase = 'launching' }
            elseif (Test-PresentMonOrdinalText $rawPhase 'launched') { $markerPhase = 'launched' }
            else { $unresolved = $true; continue }
        }
        else { $unresolved = $true; continue }
        $childPidProperty = $marker.PSObject.Properties['childPid']
        $childPid = $null
        if ($null -ne $childPidProperty) { $childPid = $childPidProperty.Value }
        if ($null -eq $childPid) {
            if (Test-PresentMonOrdinalText $markerPhase 'launched') { $unresolved = $true }
            continue
        }
        if (($childPid -is [int] -or $childPid -is [long]) -and [string]$childPid -cmatch '^[0-9]{1,9}\z') { $childPids += [int][string]$childPid } else { $unresolved = $true }
    }
    $state['childPids'] = @($childPids)
    if ($unresolved) { $state['skippedReason'] = 'agent_markers_unresolved' }
    elseif (@($childPids) -notcontains [int]$PID) { $state['skippedReason'] = 'agent_root_unverified' }
    return $state
}

function Get-PresentMonOwnSessionVerdict([string]$Name, $ChildPids) {
    # step d of the own-name phase for ONE listed MLVAttr3-* name: a typed verdict (never a path), the owner pid, ownerRow (absent / reused) and the record's age. Only 'eligible' may be acted on
    $v = [ordered]@{ verdict = $null; ownerPid = $null; ownerRow = $null; recordAgeSeconds = $null; recordText = $null }
    # r3 (r2 pass 4 A3): require exact case-sensitive ASCII MLVAttr3-[A-Za-z0-9_-]+ before round-trip/lookup (case-insensitive regex admits U+212A Kelvin sign)
    if ($Name -cnotmatch '\AMLVAttr3-[A-Za-z0-9_-]+\z' -or $Name.Length -le 9) { $v['verdict'] = 'session_name_not_reversible'; return $v }
    $jobId = $Name.Substring(9)
    if (-not (Test-PresentMonOrdinalText (Get-PresentMonSessionName $jobId) $Name)) { $v['verdict'] = 'session_name_not_reversible'; return $v }
    $recordPath = Join-Path ([string]$Root) "logs\$jobId.presentmon-owner.json"
    if (-not (Test-Path -LiteralPath $recordPath)) { $v['verdict'] = 'owner_record_absent'; return $v }
    $record = $null
    $recordText = ''
    try {
        [void](Assert-AttrCudaNoLinkBelowRoot -TrustedRoot ([string]$Root) -Path $recordPath)
        if (-not (Test-Path -LiteralPath $recordPath -PathType Leaf)) { throw 'owner record is no file' }
        # r1 adversary A2: the record is ONE JSON object (ConvertFrom-Json unwraps a one-element array, so the text itself must start with '{')
        $recordText = [string](Get-Content -LiteralPath $recordPath -Raw -ErrorAction Stop)
        if ($recordText -notmatch '^\s*\{') { throw 'owner record is no JSON object' }
        $record = $recordText | ConvertFrom-Json -ErrorAction Stop
    } catch { $v['verdict'] = 'owner_record_unreadable'; return $v }
    $schemaProperty = if ($null -ne $record -and $record -is [System.Management.Automation.PSCustomObject]) { $record.PSObject.Properties['schema'] } else { $null }
    if ($null -eq $schemaProperty -or $schemaProperty.Value -isnot [string] -or -not (Test-PresentMonOrdinalText ([string]$schemaProperty.Value) 'mlvapp.presentmon-session-owner.v1')) { $v['verdict'] = 'owner_record_unreadable'; return $v }
    # r1 adversary pass 2 A6, r2 (r1 adversary pass 3 A1, A2): the record is EXACTLY the text Write-AttrCudaPresentMonOwnerRecord writes (ConvertTo-Json -Compress of its six
    # fields, in order, once each, at the top level) and every field is read from that one anchored match. No backslash can appear in it, so no escape can spell a duplicate
    # key ("owner\u0050id"), no field can hide in a nested object, and an offset or other instant shape never matches (ConvertFrom-Json would have turned an offset text into a
    # Local DateTime before any shape check could see it). An UNBOUND record (ownerCreatedUtc null: its job could not read its own instant) never matches either, so it never
    # authorizes a sweep (r1 adversary A1)
    $recordFields = $null
    if ($recordText -cmatch '\A\s*\{"schema":"mlvapp\.presentmon-session-owner\.v1","sessionName":"([^"\\]*)","jobId":"([^"\\]*)","ownerPid":([1-9][0-9]{0,8}),"ownerCreatedUtc":"([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{6}Z)","writtenUtc":"([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{7}Z)"\}\s*\z') { $recordFields = $Matches }
    if ($null -eq $recordFields) { $v['verdict'] = 'owner_record_unreadable'; return $v }
    if (-not (Test-PresentMonIdentityText ([string]$recordFields[1]) $Name) -or -not (Test-PresentMonIdentityText ([string]$recordFields[2]) $jobId)) { $v['verdict'] = 'owner_record_mismatch'; return $v }
    $ownerPid = [int][string]$recordFields[3]
    $v['ownerPid'] = $ownerPid
    $createdRaw = [string]$recordFields[4]
    $writtenRaw = [string]$recordFields[5]
    $created = ConvertTo-PresentMonOwnerRecordUtc $createdRaw
    $written = ConvertTo-PresentMonOwnerRecordUtc $writtenRaw
    if ($null -eq $created -or $null -eq $written) { $v['verdict'] = 'owner_record_unreadable'; return $v }
    # r1 adversary A6: the owner writes its record after it was created, so a record written before its own owner's instant is no record of that owner
    if ($written -lt $created) { $v['verdict'] = 'owner_record_unreadable'; return $v }
    $createdText = ConvertTo-PresentMonUtcInstant $created
    $nowUtc = (Get-Date).ToUniversalTime()
    $age = ($nowUtc - $written).TotalSeconds
    # r1 adversary A6: a [long] (an [int] overflows for a record decades old and the throw used to end the whole phase)
    $v['recordAgeSeconds'] = [long]$age
    if ($written -gt $nowUtc) { $v['verdict'] = 'owner_record_time_after_now'; return $v }
    if ($age -lt 120) { $v['verdict'] = 'owner_record_too_young'; return $v }
    $rows = $null
    try { $rows = @(Get-CimInstance -ClassName Win32_Process -Filter "ProcessId = $ownerPid" -ErrorAction Stop) } catch { $v['verdict'] = 'owner_liveness_unreadable'; return $v }
    if ($rows.Count -gt 1) { $v['verdict'] = 'owner_liveness_unreadable'; return $v }
    if ($rows.Count -eq 1) {
        $creationProperty = $rows[0].PSObject.Properties['CreationDate']
        if ($null -eq $creationProperty -or $null -eq $creationProperty.Value) { $v['verdict'] = 'owner_liveness_unreadable'; return $v }
        $rowCreated = ConvertTo-PresentMonUtcInstant $creationProperty.Value
        if ($null -eq $rowCreated) { $v['verdict'] = 'owner_liveness_unreadable'; return $v }
        if (Test-PresentMonOrdinalText $rowCreated $createdText) {
            $v['verdict'] = 'owner_alive'
            return $v
        }
        $v['ownerRow'] = 'reused'
    } else {
        $v['ownerRow'] = 'absent'
    }
    if (@($ChildPids) -contains $ownerPid) {
        $v['verdict'] = 'agent_marker_names_owner'
        return $v
    }
    $v['recordText'] = $recordText
    $v['verdict'] = 'eligible'
    return $v
}

function Get-PresentMonOwnSessionRecheck([string]$Name) {
    # the re-check immediately before a destructive call (r1 adversary A9, pass 2 A4, r3/pass 4 A4): the markers are read, the verdict is re-run with them, the markers are read AGAIN
    # after it, and the owner record itself is re-read and verified unchanged so a replacement incarnation reusing the jobId during the CIM read still vetoes. Returns { verdict }: 'eligible' or 'aborted_<reason>'
    $markersFirst = Get-PresentMonAgentMarkerState
    if ($null -ne $markersFirst['skippedReason']) { return [ordered]@{ verdict = 'aborted_' + $markersFirst['skippedReason'] } }
    $again = Get-PresentMonOwnSessionVerdict -Name $Name -ChildPids $markersFirst['childPids']
    if (-not (Test-PresentMonOrdinalText ([string]$again['verdict']) 'eligible')) { return [ordered]@{ verdict = 'aborted_' + $again['verdict'] } }
    $markersAfter = Get-PresentMonAgentMarkerState
    if ($null -ne $markersAfter['skippedReason']) { return [ordered]@{ verdict = 'aborted_' + $markersAfter['skippedReason'] } }
    if (@($markersAfter['childPids']) -contains [int]$again['ownerPid']) { return [ordered]@{ verdict = 'aborted_agent_marker_names_owner' } }
    $recordPath = Join-Path ([string]$Root) "logs\$($Name.Substring(9)).presentmon-owner.json"
    $recordAfterText = $null
    try {
        [void](Assert-AttrCudaNoLinkBelowRoot -TrustedRoot ([string]$Root) -Path $recordPath)
        if (-not (Test-Path -LiteralPath $recordPath -PathType Leaf)) { throw 'owner record missing' }
        $recordAfterText = [string](Get-Content -LiteralPath $recordPath -Raw -ErrorAction Stop)
    } catch {
        return [ordered]@{ verdict = 'aborted_owner_record_changed' }
    }
    if (-not (Test-PresentMonOrdinalText $recordAfterText ([string]$again['recordText']))) { return [ordered]@{ verdict = 'aborted_owner_record_changed' } }
    return [ordered]@{ verdict = 'eligible' }
}

function Test-PresentMonEtsListingUsable($Listing) {
    # a listing that answered (exit 0, no error) AND shows logman's complete table framing: rule line, 0+ rows, blank line, non-blank footer line (r1 pass 2 A7, r3/pass 4 A6)
    if ($null -ne $Listing.error -or $Listing.exitCode -ne 0) { return $false }
    $sawRule = $false
    $sawBlankAfterRows = $false
    foreach ($line in @([string]$Listing.text -split "\r?\n")) {
        if (-not $sawRule) {
            if ($line -match '^\s*-{10,}\s*$') { $sawRule = $true }
            continue
        }
        if (-not $sawBlankAfterRows) {
            if ($line.Trim() -eq '') { $sawBlankAfterRows = $true }
            continue
        }
        if ($line.Trim() -ne '') { return $true }
    }
    return $false
}

function Get-PresentMonSessionListedState($Listing, [string]$Name) {
    # 'listed' or 'absent' from a usable listing; 'unknown' from one that failed or showed no table (r1 adversary A4, pass 2 A7: such a listing is neither evidence that a
    # session remains, so no fallback stop runs on it, nor that it is gone, so it is never a sweep)
    if (-not (Test-PresentMonEtsListingUsable $Listing)) { return 'unknown' }
    if (@(@(Get-AttrCudaPresentMonOrphanSessionName -ListingText $Listing.text) | Where-Object { Test-PresentMonIdentityText ([string]$_) $Name }).Count -gt 0) { return 'listed' }
    return 'absent'
}

function Get-PresentMonOwnPhaseBudgetSecond() {
    # r1 adversary A7 / pass 2 A3 / r3 (Codex K6 #1): the own-name phase issues no destructive call once this many seconds have passed since it began (30 s; a test sets
    # $presentMonOwnPhaseBudgetSeconds to 0..30, never more). Strict-mode safe when unset.
    $rawBudget = $null
    try { $rawBudget = $presentMonOwnPhaseBudgetSeconds } catch { $rawBudget = $null }
    if ($null -ne $rawBudget -and [string]$rawBudget -match '^\d{1,2}\z' -and [int][string]$rawBudget -le 30) { return [int][string]$rawBudget }
    return 30
}

function Get-PresentMonOwnPhaseElapsedSecond($Clock) {
    # r2 (r1 adversary pass 3 A4): the phase's elapsed seconds from its MONOTONIC clock (the Stopwatch the phase starts; its Elapsed never steps back, the wall clock can).
    # A clock that cannot be read is $null (no time left)
    if ($null -eq $Clock) { return $null }
    $elapsed = $null
    try {
        $elapsedProperty = $Clock.PSObject.Properties['Elapsed']
        if ($null -ne $elapsedProperty) { $elapsed = $elapsedProperty.Value }
    } catch { return $null }
    if ($elapsed -isnot [TimeSpan]) { return $null }
    return [double]$elapsed.TotalSeconds
}

function Test-PresentMonOwnPhaseBudgetLeft($Clock, [int]$BudgetSeconds) {
    # true while the phase is inside its budget, measured on the monotonic clock only (r1 adversary pass 2 A3, pass 3 A4: a backward wall-clock step can no longer shorten it);
    # an unreadable or negative reading is no time left
    $elapsedSeconds = Get-PresentMonOwnPhaseElapsedSecond $Clock
    if ($null -eq $elapsedSeconds -or $elapsedSeconds -lt 0) { return $false }
    return ($elapsedSeconds -lt $BudgetSeconds)
}

function Invoke-PresentMonOwnSessionTerminate([string]$SessionName, [int]$TimeoutSeconds = 10) {
    # r3 (Codex K6 #3): bounded process-tree cleanup, exit confirmation, and handle disposal via Wait-AttrCudaChildProcessExit
    $helper = $null
    try {
        $helper = Start-Process -FilePath (Join-Path $Cache $PresentMonName) -ArgumentList @('--session_name', $SessionName, '--terminate_existing_session', '--no_console_stats') -PassThru -WindowStyle Hidden
    } catch {
        return [pscustomobject]@{ exitCode = $null; timedOut = $false; confirmedExited = $true; error = 'terminate_failed' }
    }
    return (Wait-AttrCudaChildProcessExit -Process $helper -TimeoutMs ($TimeoutSeconds * 1000) -KillWaitMs 2000)
}

function Get-PresentMonActionField($ActionResult, [string]$FieldName) {
    if ($null -eq $ActionResult) { return $null }
    if ($ActionResult -is [System.Collections.IDictionary]) {
        if ($ActionResult.Contains($FieldName)) { return $ActionResult[$FieldName] }
        return $null
    }
    $prop = $ActionResult.PSObject.Properties[$FieldName]
    if ($null -ne $prop) { return $prop.Value }
    return $null
}

function Get-PresentMonOwnActionError([string]$Method, $ActionResult) {
    # r3 (r2 pass 4 A8, Codex K6 #3): ownPhase action errors are typed and path-free (never raw .Exception.Message), and timedOut emits a timeout token even when Kill succeeds
    if ($null -eq $ActionResult) { return $null }
    $timedOutVal = Get-PresentMonActionField $ActionResult 'timedOut'
    $timedOut = ($null -ne $timedOutVal -and [bool]$timedOutVal)
    $confirmedVal = Get-PresentMonActionField $ActionResult 'confirmedExited'
    $confirmed = ($null -eq $confirmedVal -or [bool]$confirmedVal)
    $errVal = Get-PresentMonActionField $ActionResult 'error'
    if (Test-PresentMonOrdinalText $Method 'presentmon_terminate') {
        if (-not $confirmed) { return 'terminate_timed_out_kill_unconfirmed' }
        if ($timedOut) { return 'terminate_timed_out' }
        if ($null -ne $errVal -and [string]$errVal -ne '') { return 'terminate_failed' }
        return $null
    }
    if (-not $confirmed) { return 'logman_stop_timed_out_kill_unconfirmed' }
    if ($timedOut) { return 'logman_stop_timed_out' }
    if ($null -ne $errVal -and [string]$errVal -ne '') { return 'logman_stop_failed' }
    return $null
}

function Invoke-PresentMonOwnSessionSweep() {
    # the own-name phase (see the header above Test-PresentMonOrdinalText). Its record is the sweep record's ownPhase; it never throws (an unexpected failure lands in error,
    # one candidate's in its own entry: r1 adversary A6). Its text is typed and path-free (r1 adversary pass 2 A10)
    $phase = [ordered]@{ ran = $false; skippedReason = $null; abortedCleanup = $false; sessions = @(); foreignBefore = @(); foreignAfter = @(); foreignLost = @(); foreignBeforeCount = 0; foreignAfterCount = 0; foreignLostCount = 0; intelServicePidsBefore = @(); intelServicePidsAfter = @(); intelCensusError = $null; listAttempts = 0; listError = $null; tokens = @(); error = $null }
    try {
        if ([string]$Root -eq '') { $phase['skippedReason'] = 'agent_root_unset'; return $phase }
        # r2 (r1 adversary pass 3 A4): the budget runs on a monotonic Stopwatch (Start-AttrCudaMonotonicClock, spliced from the module), never on the wall clock
        $phaseClock = Start-AttrCudaMonotonicClock
        $budgetSeconds = Get-PresentMonOwnPhaseBudgetSecond
        # r2 (r1 adversary pass 3 A5): a census that failed is recorded in intelCensusError and is never compared (it is no evidence that a service was lost)
        $intelCensusBefore = Get-PresentMonIntelServicePid
        $intelBefore = @($intelCensusBefore['pids'])
        $phase['intelServicePidsBefore'] = $intelBefore
        if ($null -ne $intelCensusBefore['error']) { $phase['intelCensusError'] = 'before_' + $intelCensusBefore['error'] }
        # a. the first listing; a listing that fails (or shows no table) touches nothing
        $listing = Get-PresentMonEtsListing
        $phase['listAttempts'] = $listing.attempts
        if (-not (Test-PresentMonEtsListingUsable $listing)) {
            $phase['listError'] = "logman query -ets exit=$($listing.exitCode) timedOut=$($listing.timedOut) failed=$($null -ne $listing.error) attempts=$($listing.attempts)"
            return $phase
        }
        # b. the candidates: MLVAttr3-* names only (never the default PresentMon session), this job's own name excluded. r1 adversary A5: a candidate is also the WHOLE name
        # of a listed row (a session named 'MLVAttr3-job-1 Extended' is never its prefix)
        $allBefore = @(Get-PresentMonEtsSessionNames $listing.text)
        $latestNames = $allBefore
        $candidates = @()
        $sessions = @()
        foreach ($name in @(Get-AttrCudaPresentMonOrphanSessionName -ListingText $listing.text)) {
            if (-not ([string]$name).StartsWith('MLVAttr3-', 'OrdinalIgnoreCase')) { continue }
            $wholeName = [string]$name
            if (@($allBefore | Where-Object { Test-PresentMonOrdinalText ([string]$_) $wholeName }).Count -eq 0) { continue }
            if (Test-PresentMonIdentityText $wholeName ([string]$PresentMonSessionName)) { $sessions += [ordered]@{ name = $wholeName; verdict = 'own_session'; ownerPid = $null; ownerRow = $null; recordAgeSeconds = $null; actions = @() }; continue }
            $candidates += $wholeName
        }
        $foreignBeforeAll = @($allBefore | Where-Object { $foreignName = [string]$_; @($candidates | Where-Object { Test-PresentMonIdentityText ([string]$_) $foreignName }).Count -eq 0 })
        $phase['foreignBefore'] = @(@(@($foreignBeforeAll | Where-Object { $_ -match '(?i)(presentmon|pm\d|mlvattr3)' }) + @($foreignBeforeAll | Where-Object { $_ -notmatch '(?i)(presentmon|pm\d|mlvattr3)' })) | Select-Object -First 20)
        $phase['foreignBeforeCount'] = $foreignBeforeAll.Count
        $phase['sessions'] = $sessions
        # c. the agent markers
        $markers = Get-PresentMonAgentMarkerState
        if ($null -ne $markers['skippedReason']) { $phase['skippedReason'] = $markers['skippedReason']; return $phase }
        $phase['ran'] = $true
        # d, e. each candidate: a verdict, and for an eligible one a re-check (Get-PresentMonOwnSessionRecheck) and the time budget immediately before each destructive call
        $acted = @()
        $abortedCleanup = $false
        foreach ($name in $candidates) {
            if ($abortedCleanup) { break }
            $entry = [ordered]@{ name = $name; verdict = $null; ownerPid = $null; ownerRow = $null; recordAgeSeconds = $null; actions = @() }
            try {
                $first = Get-PresentMonOwnSessionVerdict -Name $name -ChildPids $markers['childPids']
                $entry['verdict'] = $first['verdict']; $entry['ownerPid'] = $first['ownerPid']; $entry['ownerRow'] = $first['ownerRow']; $entry['recordAgeSeconds'] = $first['recordAgeSeconds']
                if (Test-PresentMonOrdinalText ([string]$first['verdict']) 'eligible') {
                    # r3 (Codex K6 #2): if the previous verification listing was inconclusive ($null -eq $latestNames), take a fresh usable listing before acting on this candidate
                    if ($null -eq $latestNames) {
                        $refresh = Get-PresentMonEtsListing
                        if (-not (Test-PresentMonEtsListingUsable $refresh)) {
                            $phase['listError'] = "a refresh listing before acting was unusable: exit=$($refresh.exitCode) timedOut=$($refresh.timedOut) attempts=$($refresh.attempts)"
                            $entry['verdict'] = 'aborted_listing_unusable'
                            $sessions += $entry
                            $phase['sessions'] = $sessions
                            continue
                        }
                        $latestNames = @(Get-PresentMonEtsSessionNames $refresh.text)
                    }
                    # r1 adversary pass 2 A8: a name the latest usable listing no longer shows (another candidate's stop took it) is never acted on; the post-check counts it lost
                    if (@($latestNames | Where-Object { Test-PresentMonIdentityText ([string]$_) $name }).Count -eq 0) { $entry['verdict'] = 'vanished_before_action' }
                    else {
                        $beforeTerminate = Get-PresentMonOwnSessionRecheck -Name $name
                        if (-not (Test-PresentMonOrdinalText ([string]$beforeTerminate['verdict']) 'eligible')) { $entry['verdict'] = $beforeTerminate['verdict'] }
                        elseif (-not (Test-PresentMonOwnPhaseBudgetLeft $phaseClock $budgetSeconds)) { $entry['verdict'] = 'deferred_time_budget' }
                        else {
                            $acted += $name
                            $ownTerminate = Invoke-PresentMonOwnSessionTerminate -SessionName $name -TimeoutSeconds 10
                            $entry['actions'] = @($entry['actions']) + @([ordered]@{ method = 'presentmon_terminate'; exitCode = $ownTerminate.exitCode; timedOut = [bool]$ownTerminate.timedOut; error = (Get-PresentMonOwnActionError 'presentmon_terminate' $ownTerminate) })
                            $terminateConfirmedVal = Get-PresentMonActionField $ownTerminate 'confirmedExited'
                            if ($null -ne $terminateConfirmedVal -and -not [bool]$terminateConfirmedVal) {
                                $entry['verdict'] = 'stop_failed_terminate_unconfirmed'
                                $abortedCleanup = $true
                                $phase['abortedCleanup'] = $true
                            } else {
                                $afterTerminate = Get-PresentMonEtsListing
                                $state = Get-PresentMonSessionListedState $afterTerminate $name
                                if (Test-PresentMonOrdinalText $state 'unknown') { $latestNames = $null }
                                else { $latestNames = @(Get-PresentMonEtsSessionNames $afterTerminate.text) }
                                if (Test-PresentMonOrdinalText $state 'listed') {
                                    $beforeStop = Get-PresentMonOwnSessionRecheck -Name $name
                                    if (-not (Test-PresentMonOrdinalText ([string]$beforeStop['verdict']) 'eligible')) { $entry['verdict'] = $beforeStop['verdict'] }
                                    elseif (-not (Test-PresentMonOwnPhaseBudgetLeft $phaseClock $budgetSeconds)) { $entry['verdict'] = 'stop_failed_time_budget' }
                                    else {
                                        # the same deadline as every other logman call (Get-PresentMonLogmanTimeoutSecond), read into a local first
                                        $ownLogmanTimeout = Get-PresentMonLogmanTimeoutSecond
                                        $ownStop = Stop-AttrCudaEtsSession -LogmanPath ([string]$presentMonLogmanPath) -SessionName $name -TimeoutSeconds $ownLogmanTimeout
                                        $entry['actions'] = @($entry['actions']) + @([ordered]@{ method = 'logman_stop'; exitCode = $ownStop.exitCode; timedOut = [bool]$ownStop.timedOut; error = (Get-PresentMonOwnActionError 'logman_stop' $ownStop) })
                                        $stopConfirmedVal = Get-PresentMonActionField $ownStop 'confirmedExited'
                                        if ($null -ne $stopConfirmedVal -and -not [bool]$stopConfirmedVal) {
                                            $entry['verdict'] = 'stop_failed'
                                            $abortedCleanup = $true
                                            $phase['abortedCleanup'] = $true
                                        } else {
                                            $afterStop = Get-PresentMonEtsListing
                                            $state = Get-PresentMonSessionListedState $afterStop $name
                                            if (Test-PresentMonOrdinalText $state 'unknown') {
                                                $latestNames = $null
                                                $phase['listError'] = "a verification listing after a logman stop was unusable: exit=$($afterStop.exitCode) timedOut=$($afterStop.timedOut) attempts=$($afterStop.attempts)"
                                            }
                                            else { $latestNames = @(Get-PresentMonEtsSessionNames $afterStop.text) }
                                            $entry['verdict'] = $(if (Test-PresentMonOrdinalText $state 'absent') { 'swept' } else { 'stop_failed' })
                                        }
                                    }
                                } elseif (Test-PresentMonOrdinalText $state 'unknown') {
                                    $phase['listError'] = "a verification listing after a terminate was unusable: exit=$($afterTerminate.exitCode) timedOut=$($afterTerminate.timedOut) attempts=$($afterTerminate.attempts)"
                                    $entry['verdict'] = 'stop_failed'
                                } else {
                                    $entry['verdict'] = 'swept'
                                }
                            }
                        }
                    }
                }
            } catch {
                $entry['verdict'] = 'verdict_failed'
            }
            $sessions += $entry
            $phase['sessions'] = $sessions
        }
        # f. the post-check: every name of the first listing that no destructive call was aimed at (r1 adversary A8: a live candidate included) must still be listed, and
        # every PresentMonService pid still alive (evidence only; nothing is retried or undone). With no destructive call there is nothing to check and no listing is spent (A7).
        # r1 adversary pass 2 A7: a session recorded swept that the final listing still shows is stop_failed
        if ($acted.Count -eq 0) {
            $phase['foreignAfter'] = $phase['foreignBefore']
            $phase['foreignAfterCount'] = $foreignBeforeAll.Count
        } else {
            $final = Get-PresentMonEtsListing
            if (-not (Test-PresentMonEtsListingUsable $final)) {
                $phase['listError'] = "the post-check listing was unusable: exit=$($final.exitCode) timedOut=$($final.timedOut) attempts=$($final.attempts)"
            } else {
                $allAfter = @(Get-PresentMonEtsSessionNames $final.text)
                foreach ($done in @($sessions)) {
                    $doneName = [string]$done['name']
                    if ((Test-PresentMonOrdinalText ([string]$done['verdict']) 'swept') -and @($allAfter | Where-Object { Test-PresentMonIdentityText ([string]$_) $doneName }).Count -gt 0) { $done['verdict'] = 'stop_failed' }
                }
                $phase['sessions'] = $sessions
                $foreignAfterAll = @($allAfter | Where-Object { $foreignName = [string]$_; @($candidates | Where-Object { Test-PresentMonIdentityText ([string]$_) $foreignName }).Count -eq 0 })
                $phase['foreignAfter'] = @(@(@($foreignAfterAll | Where-Object { $_ -match '(?i)(presentmon|pm\d|mlvattr3)' }) + @($foreignAfterAll | Where-Object { $_ -notmatch '(?i)(presentmon|pm\d|mlvattr3)' })) | Select-Object -First 20)
                $phase['foreignAfterCount'] = $foreignAfterAll.Count
                $protected = @($allBefore | Where-Object { $protectedName = [string]$_; @($acted | Where-Object { Test-PresentMonIdentityText ([string]$_) $protectedName }).Count -eq 0 })
                # r1 adversary A10: every lost name is kept (never cut to 20) and counted
                $lost = @($protected | Where-Object { $beforeName = [string]$_; @($allAfter | Where-Object { Test-PresentMonIdentityText ([string]$_) $beforeName }).Count -eq 0 })
                $phase['foreignLost'] = @($lost)
                $phase['foreignLostCount'] = $lost.Count
                if ($lost.Count -gt 0) { $phase['tokens'] = @($phase['tokens']) + @('PRESENTMON_SWEEP_FOREIGN_SESSION_LOST') }
            }
        }
        $intelCensusAfter = Get-PresentMonIntelServicePid
        $intelAfter = @($intelCensusAfter['pids'])
        $phase['intelServicePidsAfter'] = $intelAfter
        if ($null -ne $intelCensusAfter['error']) { $phase['intelCensusError'] = @(@($phase['intelCensusError']) + @('after_' + $intelCensusAfter['error']) | Where-Object { $null -ne $_ }) -join ',' }
        if ($null -eq $intelCensusBefore['error'] -and $null -eq $intelCensusAfter['error'] -and @($intelBefore | Where-Object { $intelAfter -notcontains $_ }).Count -gt 0 -and @($phase['tokens']) -notcontains 'PRESENTMON_SWEEP_FOREIGN_SESSION_LOST') { $phase['tokens'] = @($phase['tokens']) + @('PRESENTMON_SWEEP_FOREIGN_SESSION_LOST') }
    } catch {
        $phase['error'] = 'phase_failed'
    }
    return $phase
}

function Invoke-PresentMonOrphanSweep() {
    # UM-PRESENTMON-ORPHAN-SWEEP-1 item 1 (Ultra-Magnus, 2026-10-03): an orphaned default-named PresentMon ETW session made every other-named session lose all of its events, so
    # no CSV was written; the per-job session name (UM-PRESENTMON-STOP-1) meant --stop_existing_session no longer cleared it. Before a capture starts this terminates the default
    # `PresentMon` session and every `MLVAttr3-*` session that `logman query -ets` lists -- but ONLY when no live PresentMon capture is on the host (Get-PresentMonProcessSnapshot: the owner's PresentMonService is positively recognised and does not count; an unidentified PresentMon does): a live one may own a capture,
    # and a session a live capture owns is never an orphan (the sweep then records that it did not run, and why). Each session goes through the pinned PresentMon's own
    # --terminate_existing_session (Invoke-PresentMonSessionTerminate, the helper the clean stop already uses); `logman stop <name> -ets` runs only for a session STILL listed after
    # that, because a failed helper must not leave the orphan this card exists to remove, and what remains afterwards is recorded rather than assumed gone. Never throws and never
    # blocks the capture: a failure is recorded in the returned table.
    # r2 (sol blocker 1, fable UM-SWEEP-FALLBACK-SCOPE-1): the sweep acts ONLY on the names in $listed -- the orphan list captured before the second liveness check -- never on a name a later
    # listing shows (that is another job's capture that started meanwhile, recorded in newlyListed and left alone), and liveness (no PresentMon process) is re-checked immediately before EACH
    # terminate and EACH logman stop: the first process that appears stops the sweep (abortedReason / abortedBefore) and what is left is still listed in `remaining`.
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: scope is 'all' (no PresentMon process alive) or 'harness_sessions' (every live process positively identified as no capture, Get-PresentMonCaptureBlockerId): the
    # harness's own MLVAttr3-* orphans are swept then, and the default session is left untouched and recorded in deferred. Every re-check asks the blockers of the sweep's own scope.
    # r4: harness_sessions also needs every unidentified possible owner (no readable command line, no route, no service registration) to be absent: the scope choice skips with
    # capture_owner_unidentified, a re-check aborts with it (unidentifiedCaptureOwnerIds names the pids). Scope 'all' is unchanged.
    $record =[ordered]@{ ran = $false; skippedReason = $null; abortedReason = $null; abortedBefore = $null; livePresentMonProcessIds = @(); livePresentMonProcesses = @(); excludedPresentMonProcesses = @(); listed = @(); matchingListingLines = @(); listAttempts = 0; actions = @(); remaining = @(); newlyListed = @(); listError = $null; error = $null; scope = $null; deferred = @(); unreadableCommandLineCount = $null; commandLineError = $null; unidentifiedCaptureOwners = @(); unidentifiedCaptureOwnerIds = @(); unidentifiedNonOwnership = $null }
    # BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1: the own-name phase runs first, before the process snapshot (it never throws); everything below is the legacy sweep, unchanged
    $record['ownPhase'] = Invoke-PresentMonOwnSessionSweep
    if ($null -ne $record['ownPhase'] -and $record['ownPhase'].Contains('abortedCleanup') -and [bool]$record['ownPhase']['abortedCleanup']) {
        $record['skippedReason'] = 'own_phase_aborted_cleanup'
        return $record
    }
    # r8 (r7 adversary A1): the sweep's own start instant, read before its first snapshot -- the Intel parent identity needs both creation stamps strictly before it
    $script:presentMonSweepStartUtc = (Get-Date).ToUniversalTime()
    try {
        $snapshot = Get-PresentMonProcessSnapshot
        $live = @($snapshot.live)
        $record['livePresentMonProcessIds'] = $live
        # UM-SWEEP-OWNER-PRESENTMONSERVICE-1: what made each process live (name, pid, pathReadable, reason) and the PresentMon* processes positively identified as not a capture (the owner's
        # PresentMonService: name, pid, service, pathReadable) -- evidence only, never a path; the excluded ones never skip the sweep
        $record['livePresentMonProcesses'] = @($snapshot.liveDetail)
        $record['excludedPresentMonProcesses'] = @($snapshot.excluded)
        # r3: the command lines are what finds a capture under a name outside PresentMon*; when they cannot be read at all, no scope is chosen (fail closed, a typed skip)
        $record['unreadableCommandLineCount'] = $snapshot.unreadableCommandLineCount
        $record['commandLineError'] = $snapshot.commandLineError
        if ($null -ne $snapshot.commandLineError) {
            $record['skippedReason'] = 'capture_owner_command_lines_unreadable'
            return $record
        }
        # r4: what the harness_sessions scope would refuse on is recorded whatever scope is chosen (pids and names only, never a path)
        $record['unidentifiedCaptureOwners'] = @($snapshot.unidentified)
        $record['unidentifiedNonOwnership'] = $snapshot.unidentifiedNonOwnership
        $scope = 'all'
        if ($live.Count -gt 0) {
            $initial = Get-PresentMonSweepBlockerId -Scope 'harness_sessions' -Snapshot $snapshot
            if (@($initial.live).Count -gt 0) {
                $record['skippedReason'] = 'presentmon_process_alive'
                return $record
            }
            if (@($initial.unidentified).Count -gt 0) {
                $record['unidentifiedCaptureOwnerIds'] = @($initial.unidentified)
                $record['skippedReason'] = 'capture_owner_unidentified'
                return $record
            }
            $scope = 'harness_sessions'
        }
        $record['scope'] = $scope
        $listing = Get-PresentMonEtsListing
        $record['listAttempts'] = $listing.attempts
        if ($null -ne $listing.error -or $listing.exitCode -ne 0) {
            $record['listError'] = "logman query -ets exit=$($listing.exitCode) error=$($listing.error) attempts=$($listing.attempts)"
            return $record
        }
        $record['matchingListingLines'] = @(($listing.text -split "\r?\n") | Where-Object { $_ -match 'PresentMon|MLVAttr3-' } | Select-Object -First 20 | ForEach-Object { $_.Trim() })
        $listed = @(Get-AttrCudaPresentMonOrphanSessionName -ListingText $listing.text)
        # r2 (Dot's improvement on #707): newlyListed is what the FULL initial listing lacked, so a deferred default session that was there all along is never reported as new
        $initialNames = @($listed)
        if (Test-PresentMonIdentityText $scope 'harness_sessions') {
            $record['deferred'] = @($listed | Where-Object { -not ([string]$_).StartsWith('MLVAttr3-', 'OrdinalIgnoreCase') })
            $listed = @($listed | Where-Object { ([string]$_).StartsWith('MLVAttr3-', 'OrdinalIgnoreCase') })
        }
        $record['listed'] = $listed
        # a PresentMon that appeared while the listing ran is a capture that may own a session: nothing is touched
        $recheck = Get-PresentMonSweepBlockerId $scope
        $liveNow = @($recheck.live)
        if ($liveNow.Count -gt 0) {
            $record['livePresentMonProcessIds'] = $liveNow
            $record['skippedReason'] = 'presentmon_process_started_during_sweep'
            return $record
        }
        if (@($recheck.unidentified).Count -gt 0) {
            $record['unidentifiedCaptureOwnerIds'] = @($recheck.unidentified)
            $record['skippedReason'] = 'capture_owner_unidentified'
            return $record
        }
        $record['ran'] = $true
        $actions = @()
        $aborted = $false
        foreach ($name in $listed) {
            $recheck = Get-PresentMonSweepBlockerId $scope
            $liveBeforeTerminate = @($recheck.live)
            if ($liveBeforeTerminate.Count -gt 0) {
                $record['livePresentMonProcessIds'] = $liveBeforeTerminate
                $record['abortedReason'] = 'presentmon_process_started_during_sweep'
                $record['abortedBefore'] = $name + ':presentmon_terminate'
                $aborted = $true
                break
            }
            if (@($recheck.unidentified).Count -gt 0) {
                $record['unidentifiedCaptureOwnerIds'] = @($recheck.unidentified)
                $record['abortedReason'] = 'capture_owner_unidentified'
                $record['abortedBefore'] = $name + ':presentmon_terminate'
                $aborted = $true
                break
            }
            $terminate = Invoke-PresentMonSessionTerminate -SessionName $name -TimeoutSeconds 10
            $actions += [ordered]@{ session = $name; method = 'presentmon_terminate'; exitCode = $terminate.exitCode; timedOut = [bool]$terminate.timedOut; error = $terminate.error }
            $record['actions'] = $actions
        }
        $afterTerminate = Get-PresentMonEtsListing
        $afterTerminateNames = @(Get-AttrCudaPresentMonOrphanSessionName -ListingText $afterTerminate.text)
        # the fallback's candidates are the scan's own names that are still listed; a name only the later listing shows is never one of them
        $stillListed = @($listed | Where-Object { $afterTerminateNames -contains $_ })
        if (-not $aborted) {
            foreach ($name in $stillListed) {
                $recheck = Get-PresentMonSweepBlockerId $scope
                $liveBeforeStop = @($recheck.live)
                if ($liveBeforeStop.Count -gt 0) {
                    $record['livePresentMonProcessIds'] = $liveBeforeStop
                    $record['abortedReason'] = 'presentmon_process_started_during_sweep'
                    $record['abortedBefore'] = $name + ':logman_stop'
                    break
                }
                if (@($recheck.unidentified).Count -gt 0) {
                    $record['unidentifiedCaptureOwnerIds'] = @($recheck.unidentified)
                    $record['abortedReason'] = 'capture_owner_unidentified'
                    $record['abortedBefore'] = $name + ':logman_stop'
                    break
                }
                $stopResult = Stop-AttrCudaEtsSession -SessionName $name -LogmanPath ([string]$presentMonLogmanPath) -TimeoutSeconds (Get-PresentMonLogmanTimeoutSecond)
                $actions += [ordered]@{ session = $name; method = 'logman_stop'; exitCode = $stopResult.exitCode; timedOut = [bool]$stopResult.timedOut; error = $stopResult.error }
                $record['actions'] = $actions
            }
        }
        $afterStop = Get-PresentMonEtsListing
        $finalNames = @(Get-AttrCudaPresentMonOrphanSessionName -ListingText $afterStop.text)
        $record['remaining'] = @($listed | Where-Object { $finalNames -contains $_ })
        $record['newlyListed'] = @($finalNames | Where-Object { $finalName = [string]$_; @($initialNames | Where-Object { Test-PresentMonIdentityText ([string]$_) $finalName }).Count -eq 0 })
        if ($null -ne $afterTerminate.error -or $afterTerminate.exitCode -ne 0 -or $null -ne $afterStop.error -or $afterStop.exitCode -ne 0) {
            $record['listError'] = "a verification listing failed: afterTerminate exit=$($afterTerminate.exitCode) error=$($afterTerminate.error) afterStop exit=$($afterStop.exitCode) error=$($afterStop.error)"
        }
    } catch {
        $record['error'] = $_.Exception.Message
    }
    return $record
}
# UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
function Split-PresentMonCsvLine([string]$Line) {
    # Quote-aware split of ONE csv line into fields (a doubled quote inside a quoted field is a literal
    # quote). openQuote is true when the line ends inside a quoted field, i.e. it was cut off.
    $fields = [System.Collections.Generic.List[object]]::new()
    $cur = ''
    $inQuote = $false
    for ($i = 0; $i -lt $Line.Length; $i++) {
        $c = [string]$Line[$i]
        if ($inQuote) {
            if ($c -eq '"') {
                if (($i + 1) -lt $Line.Length -and [string]$Line[$i + 1] -eq '"') {
                    $cur = $cur + '"'
                    $i++
                } else {
                    $inQuote = $false
                }
            } else {
                $cur = $cur + $c
            }
        } elseif ($c -eq '"') {
            $inQuote = $true
        } elseif ($c -eq ',') {
            $fields.Add($cur)
            $cur = ''
        } else {
            $cur = $cur + $c
        }
    }
    $fields.Add($cur)
    [pscustomobject]@{ fields = @($fields); openQuote = $inQuote }
}

function Repair-PresentMonCsvTail([string]$Path) {
    # UM-PRESENTMON-STOP-1: a Kill()ed PresentMon loses its unflushed write buffer, so the CSV can end
    # mid-field (both Ultra-Magnus owner captures did). Newline ABSENCE is not proof that the last row is
    # incomplete: PresentMon 2.5.1 writes a row's newline separately from its fields (CsvOutput.cpp), so a
    # buffer boundary can land between the last field and its newline. The unterminated last line is
    # judged on its CONTENT: it is COMPLETE (kept) when it has the header's full field count and every
    # field parses (numeric columns hold a number or NA, the others are non-empty); it is dropped only
    # when it is genuinely short, ends inside a quote, or does not parse. The raw capture is NEVER
    # modified: when a row is dropped the complete rows are written to a sibling presentmon-repaired.csv
    # (through the write-confined Publish-AttrCudaText) and the caller parses and publishes THAT, with the
    # raw file kept beside it as evidence. A kept row needs no repaired copy (trimmed=$false,
    # repairedPath=$null). unterminatedTail records which case happened: none (the file ends on a
    # newline), kept_complete, or dropped_incomplete.
    $text = Get-Content -LiteralPath $Path -Raw
    if ($null -eq $text -or $text.Length -eq 0 -or $text -match "`n\z") {
        return [pscustomobject]@{ trimmed = $false; unterminatedTail = 'none'; droppedChars = 0; droppedText = $null; repairedPath = $null; headerFieldCount = $null; tailFieldCount = $null; tailReason = $null }
    }
    $newlines = [regex]::Matches($text, "`n")
    $keep = if ($newlines.Count -eq 0) { 0 } else { $newlines[$newlines.Count - 1].Index + 1 }
    $tailLine = $text.Substring($keep) -replace '\r\z', ''
    $headerFieldCount = $null
    $tailFieldCount = $null
    $tailReason = $null
    $complete = $false
    if ($newlines.Count -eq 0) {
        $tailReason = 'no header line (the file has no newline at all)'
    } else {
        $header = Split-PresentMonCsvLine ($text.Substring(0, $newlines[0].Index) -replace '\r\z', '')
        $headerFieldCount = $header.fields.Count
        $tail = Split-PresentMonCsvLine $tailLine
        $tailFieldCount = $tail.fields.Count
        if ($tailLine.Length -eq 0) {
            $tailReason = 'empty last line'
        } elseif ($tail.openQuote) {
            $tailReason = 'last line ends inside a quoted field'
        } elseif ($tailFieldCount -ne $headerFieldCount) {
            $tailReason = "last line has $tailFieldCount field(s), the header has $headerFieldCount"
        } else {
            $bad = $null
            for ($i = 0; $i -lt $headerFieldCount -and $null -eq $bad; $i++) {
                $name = $header.fields[$i]
                $value = $tail.fields[$i]
                if ($name -match '^(Ms|ProcessID$|SyncInterval$|PresentFlags$|AllowsTearing$|TimeInMs$|CPUStartTimeInMs$|AnimationTime$)') {
                    [double]$parsed = 0.0
                    if ($value -ne 'NA' -and -not [double]::TryParse($value, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$parsed)) {
                        $bad = "numeric column $name holds '$value'"
                    }
                } elseif ($value.Length -eq 0) {
                    $bad = "column $name is empty"
                }
            }
            if ($null -ne $bad) { $tailReason = $bad } else { $complete = $true }
        }
    }
    if ($complete) {
        return [pscustomobject]@{ trimmed = $false; unterminatedTail = 'kept_complete'; droppedChars = 0; droppedText = $null; repairedPath = $null; headerFieldCount = $headerFieldCount; tailFieldCount = $tailFieldCount; tailReason = 'complete row without its trailing newline: full field count and every field parses' }
    }
    $droppedText = $text.Substring($keep)
    $droppedChars = $droppedText.Length
    if ($droppedText.Length -gt 200) { $droppedText = $droppedText.Substring(0, 200) }
    # Publish-AttrCudaText ends the file with one newline of its own, so the kept text loses its last one.
    $kept = $text.Substring(0, $keep) -replace '\r?\n\z', ''
    $repairedPath = Publish-AttrCudaText -Path (Join-Path (Split-Path -Parent $Path) 'presentmon-repaired.csv') -Value $kept
    [pscustomobject]@{ trimmed = $true; unterminatedTail = 'dropped_incomplete'; droppedChars = $droppedChars; droppedText = $droppedText; repairedPath = $repairedPath; headerFieldCount = $headerFieldCount; tailFieldCount = $tailFieldCount; tailReason = $tailReason }
}

function Wait-PresentMonCapture($Proc, [string]$SessionName = '', [int]$TimeoutSeconds = 10, [int]$KillWaitTimeoutSeconds = 10) {
    # UM-PRESENTMON-STOP-1: called only once the smoke run has confirmed the app exited, so the capture
    # is OVER; this no longer waits for PresentMon to notice that itself (on Ultra-Magnus it did not).
    # With a -SessionName: terminate that named session first, wait up to -TimeoutSeconds for the
    # process to exit (the CSV is flushed by then), and only then Kill() as a FALLBACK -- reported as
    # stopMethod='kill_fallback' so the caller drops the cut-off last CSV row. Without one: the
    # legacy passive wait, then Kill() and PRESENTMON_TIMEOUT.
    # UM-PRESENTMON-STOP-2 (sol r2 blocker 2): the job is credited with ending PresentMon only if it
    # OBSERVED the process alive immediately before its own terminate or Kill(). Both are gated on a fresh
    # HasExited read taken right before they are issued; a capture seen dead there is a SELF-exit (a crash
    # code is then judged as one at the call site), however a later Kill() or helper call may report.
    $exitedBeforeStop = [bool]$Proc.HasExited
    $terminate = $null
    $terminateIssuedUtc = $null
    $aliveBeforeTerminate = $false
    if (-not $exitedBeforeStop -and $SessionName -ne '') {
        if ($Proc.HasExited) {
            $exitedBeforeStop = $true
        } else {
            $aliveBeforeTerminate = $true
            $terminateIssuedUtc = (Get-Date).ToUniversalTime().ToString('o')
            $terminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName
        }
    }
    # A stop is only CAUSED BY THIS JOB when the terminate helper itself succeeded (exit 0, no timeout,
    # no error) or the job issued the Kill() below. A failed helper followed by an exit leaves the cause
    # unknown (exited_after_failed_terminate): the capture may have crashed on its own, so the caller
    # judges it by its exit code like any other self-ended capture.
    $terminateSucceeded = ($null -ne $terminate) -and ($null -eq $terminate.error) -and (-not $terminate.timedOut) -and ($null -ne $terminate.exitCode) -and ([int]$terminate.exitCode -eq 0)
    $stopMethod = if ($exitedBeforeStop) { 'already_exited' } elseif ($SessionName -eq '') { 'legacy_wait' } elseif ($terminateSucceeded) { 'session_terminate' } else { 'exited_after_failed_terminate' }
    $killUsed = $false
    $aliveBeforeKill = $false
    $killIssuedUtc = $null
    $killError = $null
    $waitError = $null
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    $postKillTerminate = $null
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    # A process that exits between the timed-out wait and the Kill() leaves Kill() a no-op on Windows (.NET
    # returns without terminating an already-exited process), so "Kill() ran, then the exit was confirmed"
    # proves nothing about who ended it: the Kill() is issued only at a process observed alive just before.
    if (-not $Proc.WaitForExit($TimeoutSeconds * 1000) -and -not $Proc.HasExited) {
        $aliveBeforeKill = $true
        # ATTR3-SMOKE-RUNNER-DEPS-1 (sol, PR #144 major 3, carried to round 3): the empty catch
        # here used to swallow a Kill() failure outright -- a PresentMon that survived both the
        # timeout and the kill attempt left no trace anywhere. Reported the same way
        # Stop-PresentMonCapture already reports it: killError and waitError captured,
        # confirmedExited read from $Proc itself AFTER the attempt, never assumed from "Kill()
        # didn't throw".
        # Round 4 (fable round-3 minor, PR #144): Kill() is asynchronous -- sampling HasExited in
        # the very next statement could still read false for a process that exits milliseconds
        # later, sending an operator hunting a lingering process that is not there. Wait bounded
        # after Kill(), exactly as Stop-PresentMonCapture already does, before sampling HasExited.
        $killUsed = $true
        $killIssuedUtc = (Get-Date).ToUniversalTime().ToString('o')
        try { $Proc.Kill() } catch { $killError = $_.Exception.Message }
        try {
            if (-not $Proc.WaitForExit($KillWaitTimeoutSeconds * 1000)) {
                $waitError = "did not exit within $KillWaitTimeoutSeconds s after Kill()"
            }
        } catch {
            $waitError = $_.Exception.Message
        }
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        # UM-PRESENTMON-ORPHAN-SWEEP-1 item 2: a killed controller does not stop its ETW session, and the per-job name means nothing else ever clears it (the diagnostic's inferred second
        # source of orphans). After a job-issued Kill() the job's OWN named session is terminated again, bounded, whatever the first terminate did; the outcome is recorded below.
        if ($SessionName -ne '') {
            $postKillTerminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName -TimeoutSeconds 5
        }
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
        $confirmedExited = [bool]$Proc.HasExited
        if ($SessionName -eq '' -or -not $confirmedExited) {
            $killErrorText = if ($null -eq $killError) { '<none>' } else { $killError }
            $waitErrorText = if ($null -eq $waitError) { '<none>' } else { $waitError }
            # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
            # r2 (sol blocker 2, fable UM-STOP-POSTKILL-EVIDENCE-1): this throw is all a reader gets of this stop, so it names the post-Kill session terminate -- a cleanup that failed is visible on the job that caused it.
            $waitErrorText = $waitErrorText + ' postKillTerminate=' + (Format-PresentMonSessionTerminateText $postKillTerminate)
            # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
            throw "PRESENTMON_TIMEOUT: did not exit within $TimeoutSeconds s after playback (confirmedExited=$confirmedExited killError=$killErrorText waitError=$waitErrorText)"
        }
        # UM-PRESENTMON-STOP-2 r2 (fable hardening 2): .NET's Kill() ends a process with exit code -1. A capture
        # that was alive at the liveness read but is shown here with ANY other code died in the one statement
        # before Kill() ran (Kill() then did nothing), so the job did not end it: it stays attributed as the
        # terminate left it (session_terminate when that succeeded, else exited_after_failed_terminate) and a
        # crash code reaches the call site as a failed capture. killUsed / aliveBeforeKill still record the attempt.
        if ([int]$Proc.ExitCode -eq -1) { $stopMethod = 'kill_fallback' }
    }
    [pscustomobject]@{
        status = 'done'
        exitCode = $Proc.ExitCode
        sessionName = $SessionName
        stopMethod = $stopMethod
        stopCausedByJob = ($stopMethod -in @('session_terminate', 'kill_fallback'))
        exitedBeforeStop = $exitedBeforeStop
        aliveBeforeTerminate = $aliveBeforeTerminate
        aliveBeforeKill = $aliveBeforeKill
        terminateSucceeded = [bool]$terminateSucceeded
        terminateIssuedUtc = $terminateIssuedUtc
        terminateExitCode = $(if ($null -ne $terminate) { $terminate.exitCode } else { $null })
        terminateTimedOut = $(if ($null -ne $terminate) { [bool]$terminate.timedOut } else { $false })
        terminateError = $(if ($null -ne $terminate) { $terminate.error } else { $null })
        killUsed = $killUsed
        killIssuedUtc = $killIssuedUtc
        killError = $killError
        waitError = $waitError
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        postKillTerminateIssued = ($null -ne $postKillTerminate)
        postKillTerminateExitCode = $(if ($null -ne $postKillTerminate) { $postKillTerminate.exitCode } else { $null })
        postKillTerminateTimedOut = $(if ($null -ne $postKillTerminate) { [bool]$postKillTerminate.timedOut } else { $false })
        postKillTerminateError = $(if ($null -ne $postKillTerminate) { $postKillTerminate.error } else { $null })
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    }
}

function Stop-PresentMonCapture($Proc, [int]$TimeoutSeconds = 10, [string]$SessionName = '') {
    # UM-PRESENTMON-STOP-1 r2 (fable hardening 1): given this job's -SessionName, the NAMED ETW session
    # is terminated first (best effort, bounded) and the capture gets a short grace to exit on its own
    # before the Kill(); a bare Kill() leaves its uniquely named session behind and nothing reclaims it.
    # ATTR3-SMOKE-RUNNER-DEPS-1 (D): used only when the smoke run itself is already known to have
    # failed -- PresentMon is stopped, never waited out, so a smoke-side failure is reported as
    # SMOKE_RUN_FAILED and not mis-diagnosed as PRESENTMON_TIMEOUT.
    # ATTR3-SMOKE-RUNNER-DEPS-1 (sol, PR #144 major 3): the empty catch blocks used to swallow a
    # Kill() or WaitForExit() failure outright, so a PresentMon that survived the kill left no
    # trace anywhere. Both are now captured and returned -- confirmedExited is read from $Proc
    # itself AFTER the attempt, never assumed from "Kill() didn't throw" -- so the caller can
    # report a stop that did not actually confirm exit instead of silently trusting it.
    $killError = $null
    $waitError = $null
    $sessionTerminate = $null
    $graceWaitError = $null
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    $postKillSessionTerminate = $null
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    if (-not $Proc.HasExited -and $SessionName -ne '') {
        $sessionTerminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName -TimeoutSeconds 5
        try { [void]$Proc.WaitForExit(5000) } catch { $graceWaitError = $_.Exception.Message }
    }
    if (-not $Proc.HasExited) {
        try { $Proc.Kill() } catch { $killError = $_.Exception.Message }
        try {
            if (-not $Proc.WaitForExit($TimeoutSeconds * 1000)) {
                $waitError = "did not exit within $TimeoutSeconds s after Kill()"
            }
        } catch {
            $waitError = $_.Exception.Message
        }
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        # UM-PRESENTMON-ORPHAN-SWEEP-1 item 2: the same rule as Wait-PresentMonCapture -- after a job-issued Kill() the job's own named session is terminated again, so a killed capture
        # cannot orphan it (the terminate above ran before the Kill(), and may have failed or found the capture still starting).
        if ($SessionName -ne '') {
            $postKillSessionTerminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName -TimeoutSeconds 5
        }
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    }
    [pscustomobject]@{
        confirmedExited = [bool]$Proc.HasExited
        killError = $killError
        waitError = $waitError
        sessionTerminate = $sessionTerminate
        graceWaitError = $graceWaitError
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        postKillSessionTerminate = $postKillSessionTerminate
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    }
}

function Get-MeasuredSmokeSessionId([string]$RawLog) {
    <#
    .SYNOPSIS
    The playback_smoke session id of the MEASURED interval -- BLOCKER fix (r1c): with a
    contact-sheet capture pass on the leg, the raw log can carry more than one
    playback_smoke session (see MainWindow.cpp's on_actionPlay_toggled and the
    m_contactSheetCaptureActive guard around beginPlaybackSmokeTelemetry -- suppressed for a
    capture restart, but this parser must not depend on that app-side suppression alone).
    .DESCRIPTION
    HARDENING (r1d, sol; rebound in CUDA-PLAYBACK-CONTACT-SHEET-2): bind to the app's own
    explicit "playback_smoke.measured_session id=N" marker when the log carries one, rather
    than positionally assuming the first playback_smoke.summary line is the measured one -- an
    alternate GUI-smoke mode (e.g. an Auto Look Assist warmup or lifecycle stress pass that
    opens its own session first) could make that assumption false. As of
    CUDA-PLAYBACK-CONTACT-SHEET-2, MainWindow.cpp's runGuiPlaybackSmoke() logs this marker
    itself, right after the measured play trigger that opens the measured session -- not from
    finishPlaybackSmokeTelemetry() on a "play-stop", which a warmup settle or an in-loop
    lifecycle-stress toggle could reach first and mislabel. Falls back to the old first-summary
    heuristic against a log from a build that predates the marker, so this never regresses an
    older build's run: on such a log, the measured interval's own
    playback_smoke.summary/gpu_summary line pair runs strictly BEFORE the contact-sheet capture
    block even starts (see runGuiPlaybackSmoke's own ordering comment), so every session opened
    afterwards is chronologically LATER, and the FIRST playback_smoke.summary line's session id
    is still the measured one.
    #>
    # SESSION-ANCHOR-1 >>>
    # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r5 (Grok G5 sibling, r4 adversary pass 10 A1): each marker counts only where it
    # STARTS the record body, after at most three `[...] ` prefix fields (DualVenueRunner.psm1's $script:DvRecordStart rule), so a
    # run_metadata command line or any other record holding the marker text never selects the session. This region returns or throws;
    # the baseline's substring loops after it stay verbatim (the default job's byte-identity pin) and are no longer reached.
    $recordStart = '^(?:\[[^\]]*\] ){0,3}'
    # r10 (sol r9 B1 class sweep): the id is the WHOLE token up to whitespace or the end of the line, one plain decimal [0-9]+; a malformed first
    # marker (or, with no marker, a malformed first summary) is unreadable and throws, never its numeric prefix (id=3x was 3) or a later record's id
    # r11 (r10 adversary A1 sibling): the FIRST record starting with the marker's name (any case, ending at a non-name character) is the marker, read whole
    # (case-sensitive ` id=`) or as the empty token: `... id`, a doubled space or `ID=` throws unreadable, never skipped for a later marker; same for the summary
    # r11 pass 11 (A3 sibling, `id=3 id=4`): the marker names the word id once, the summary the word session once (bounded by any non-name character)
    # r12 (r12 adversary B1 on 7e66a3af, its input: `measured_session id=3 (C:/id/MainWindow.cpp:1)`): words are counted in the record BODY only. A
    # readable Qt location ` (<path>:<digits>)` (or the old writer's `:%2)`), from the first ` (` that is not the summary's conform group, is cut
    # first (DualVenueRunner.psm1 Get-DvLogRecordBody); any other ` (` tail is -1, so unreadable (that reader's LOCATION_UNREADABLE). r12 (B3, a Kelvin
    # sign U+212A before `id=4`): a name character is ASCII [A-Za-z0-9_] matched case-sensitively, (?-i:...), even inside (?i) and -match
    # r14 (hosted CI on 116db0cb, attr3_publish_write_scan R3/R4): the template may call `&` only on a child executable and only allowlisted .NET
    # members, so the counter is a function defined here (a known template function) and every ' (' position comes from [regex]::Matches
    # r18 (r18 adversary A1 on 3945c36c, its input `measured_session id=3 (1 -> 2)"`): the conform group is stepped over only in its place, right after
    # `gui_fps_status_text="Playback: <n> fps` at the line start or after a space, within 96 characters (Test-DvConformStatusGroupAt's look-back)
    function Get-MeasuredRecordWordCount([string]$x, [string]$w) { $p = [regex]::Matches($x, ' \('); $o = $(if ($p.Count -gt 0) { $p[0].Index } else { -1 }); if ($o -ge 0 -and $x.Substring($o) -cmatch '^ \([0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)? -> [0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)?\)"' -and $x.Substring(0, $o) -cmatch '(?:^(?=.{0,96}$)| (?=.{0,95}$))gui_fps_status_text="Playback: [0-9]+(?:\.[0-9])? fps$') { $o = $(if ($p.Count -gt 1) { $p[1].Index } else { -1 }) }; if ($o -ge 0) { if ($x.Substring($o) -cnotmatch '^ \(.+:(?:[0-9]+|%2)\)$') { return -1 }; $x = $x.Substring(0, $o) }; [regex]::Matches($x, '(?<!(?-i:[A-Za-z0-9_]))' + $w + '(?!(?-i:[A-Za-z0-9_]))', 'IgnoreCase, CultureInvariant').Count }
    $token = $null
    foreach ($line in ($RawLog -split "`r?`n")) { if ([regex]::Matches($line, ($recordStart + 'playback_smoke\.measured_session(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant').Count -gt 0) { $token = $(if ((Get-MeasuredRecordWordCount $line 'id') -eq 1 -and (Get-MeasuredRecordWordCount $line 'session') -eq 0 -and $line -cmatch ($recordStart + 'playback_smoke\.measured_session id=(?<session>\S*)')) { $Matches['session'] } else { '' }); break } }
    if ($null -eq $token) { foreach ($line in ($RawLog -split "`r?`n")) { if ([regex]::Matches($line, ($recordStart + 'playback_smoke\.summary(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant').Count -gt 0) { $token = $(if ((Get-MeasuredRecordWordCount $line 'session') -eq 1 -and $line -cmatch ($recordStart + 'playback_smoke\.summary session=(?<session>\S*)')) { $Matches['session'] } else { '' }); break } } }
    if ($null -ne $token) {
        if ($token -cmatch '^[0-9]+$') { return $token }
        throw ("the measured playback_smoke session id is unreadable (not one whole decimal id): '" + $token + "'")
    }
    throw 'no playback_smoke.summary line found in the MLVApp log'
    # SESSION-ANCHOR-1 <<<
    foreach ($line in ($RawLog -split "`r?`n")) {
        if ($line -match 'playback_smoke\.measured_session id=(?<session>\d+)') {
            return $Matches['session']
        }
    }
    foreach ($line in ($RawLog -split "`r?`n")) {
        if ($line -match 'playback_smoke\.summary session=(?<session>\d+)') {
            return $Matches['session']
        }
    }
    throw 'no playback_smoke.summary line found in the MLVApp log'
}

function Get-FrameRows([string]$RawLog, [string]$MeasuredSessionId, [switch]$AllowFewRows) {
    $rows = [System.Collections.Generic.List[object]]::new()
    $keys = @(
        'prep_region_setup_ms', 'prep_region_gpu_ms', 'prep_region_image_ms',
        'prep_region_present_ms', 'prep_region_finish_ms',
        'prep_region_total_ms', 'prep_region_unattributed_ms'
    )
    foreach ($line in ($RawLog -split "`r?`n")) {
        if ($line -notmatch 'playback_smoke\.frame ') { continue }
        $values = @{}
        foreach ($match in [regex]::Matches($line, '(?<key>[A-Za-z0-9_]+)=(?<value>[^\s]+)')) {
            $values[$match.Groups['key'].Value] = $match.Groups['value'].Value
        }
        if (-not $values.ContainsKey('prep_region_total_ms')) { continue }
        # BLOCKER fix (r1c): a contact-sheet capture pass can (or, on a code path that fails
        # to suppress it, could) open further playback_smoke sessions after the measured
        # one -- select ONLY the measured session's rows, even when more lines exist.
        if ($values.ContainsKey('session') -and $values['session'] -ne $MeasuredSessionId) { continue }
        $row = [ordered]@{}
        foreach ($key in @('session','index','elapsed_ms','interval_ms','display_frame','serial')) {
            if ($values.ContainsKey($key)) { $row[$key] = $values[$key] }
        }
        foreach ($key in $keys) {
            if (-not $values.ContainsKey($key)) { continue }
            $row[$key] = [double]::Parse($values[$key], [Globalization.CultureInfo]::InvariantCulture)
        }
        if ($row.Contains('prep_region_total_ms') -and $row.Contains('prep_region_unattributed_ms')) {
            [void]$rows.Add([pscustomobject]$row)
        }
    }
    # CUDA-PLAYBACK-PRESENT-CADENCE-1 round 2: the LIGHT telemetry arm sets
    # MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG=1, which deliberately suppresses the
    # source of these rows (platform/qt/MainWindow.cpp's playback_smoke.frame line) in exchange
    # for far less GUI-thread log I/O during the very measurement this round exists to take. Zero
    # rows is therefore EXPECTED and not a defect for that arm -- $AllowFewRows lets the caller
    # say so explicitly, rather than this function guessing from an env var of its own. $rows is
    # never used for this job's own pass/fail gating (that comes from playback_smoke.gpu_summary
    # and PresentMon, both unconditional one-shot lines) -- only for the optional prep_region_*
    # percentile stats and probe-timeline.csv, both empty for a LIGHT leg by design.
    if ($rows.Count -lt 10 -and -not $AllowFewRows) {
        throw "only $($rows.Count) high-resolution frame rows; require >=10"
    }
    return @($rows)
}

function Get-LastGpuSummary([string]$RawLog, [string]$MeasuredSessionId) {
    # Cumulative per-session counters: the LAST line FOR THE MEASURED SESSION carries that
    # session's final totals. BLOCKER fix (r1c): a plain "last line in the log" pick is wrong
    # once a contact-sheet capture pass can open further sessions after the measured one --
    # each such session emits its own gpu_summary line, chronologically after the measured
    # session's, so "last" used to mean "the capture pass's, not the measured interval's".
    $last = $null
    foreach ($line in ($RawLog -split "`r?`n")) {
        if ($line -notmatch 'playback_smoke\.gpu_summary ') { continue }
        $values = @{}
        foreach ($match in [regex]::Matches($line, '(?<key>[A-Za-z0-9_]+)=(?<value>[^\s]+)')) {
            $values[$match.Groups['key'].Value] = $match.Groups['value'].Value
        }
        if ($values.ContainsKey('session') -and $values['session'] -ne $MeasuredSessionId) { continue }
        $last = $values
    }
    if ($null -eq $last) { throw 'no playback_smoke.gpu_summary line found in the MLVApp log for the measured session' }
    $required = @('cpu_frames','gpu_preview_frames','gpu_recon_readback_frames','gpu_texture_readback_frames','gpu_texture_no_readback_frames')
    foreach ($key in $required) {
        if (-not $last.ContainsKey($key)) { throw "playback_smoke.gpu_summary line missing $key" }
    }
    [ordered]@{
        cpuFrames = [int]$last['cpu_frames']
        gpuPreviewFrames = [int]$last['gpu_preview_frames']
        gpuReconReadbackFrames = [int]$last['gpu_recon_readback_frames']
        gpuTextureReadbackFrames = [int]$last['gpu_texture_readback_frames']
        gpuTextureNoReadbackFrames = [int]$last['gpu_texture_no_readback_frames']
    }
}

function Build-AttrCudaDisplayBlock {
    # UM-DISPLAY-SELECT-AND-LOG-1 item 2c: assembles the `display` block published into every
    # summary.json and the evidence manifest this leg writes from leg start onward. -AppSelection is
    # $null before the smoke log is available -- windowsDisplays is already known and published,
    # while appScreens/target/mode/preview are 'unknown'/$null with their own reason, never
    # defaulted or folded into "not degraded" (item 3/e).
    param(
        [Parameter(Mandatory = $true)] $WindowsInventory,
        [Parameter(Mandatory = $true)] [string]$Venue,
        $ExpectedWidth,
        $ExpectedHeight,
        $AppSelection,
        $PreferredResolution = $null
    )

    $appKnown = ($null -ne $AppSelection)
    $screensCollected = ($appKnown -and $AppSelection.screensCollected)
    $screens = if ($screensCollected) { $AppSelection.screens } else { @() }
    $screensError = if ($appKnown) { $AppSelection.screensError } else { 'smoke log not yet available' }
    $targetInfo = if ($appKnown) { $AppSelection.target } else { $null }
    $targetError = if ($appKnown) { $AppSelection.targetError } else { 'smoke log not yet available' }
    $placement = if ($appKnown) { $AppSelection.placement } else { $null }
    $placementError = if ($appKnown) { $AppSelection.placementError } else { 'smoke log not yet available' }

    # Cross-references the app's own chosen screen NAME (gui_smoke.display_target) against its
    # own per-screen inventory (gui_smoke.display_screen) for that screen's physical width/height/
    # refresh -- both lines come from the app, never from the independent Windows-API inventory,
    # so a name mismatch between Qt and Win32 device naming can never produce a wrong target size.
    $targetPhysical = $null
    if ($null -ne $targetInfo) {
        # ONE lookup rule with the identity block: Find-GuiSmokeDisplayScreen (case-insensitive; a
        # screen re-logged at the same index is last-wins, a name shared by two distinct indexes
        # matches nothing) -- round 4, fable DISPLAY-BLOCK-LOOKUP-LAST-WINS-1.
        $targetPhysical = Find-GuiSmokeDisplayScreen -Screens $screens -Name ([string]$targetInfo.name)
    }
    $targetBlock = $null
    $targetUnknownReason = $null
    if ($null -ne $targetPhysical) {
        $targetBlock = [ordered]@{
            name = $targetInfo.name
            width = $targetPhysical.physicalWidth
            height = $targetPhysical.physicalHeight
            refreshHz = $targetPhysical.refreshHz
        }
    } elseif ($null -ne $targetInfo) {
        $targetUnknownReason = 'no gui_smoke.display_screen line matched the chosen target name'
    } else {
        $targetUnknownReason = $targetError
    }

    # UM-DISPLAY-SELECT-AND-LOG-1 round 1c (sol BLOCKER 3 job-side gap / opus design-review
    # item 3): the ACTUAL presentation screen -- MainWindow.cpp's own re-verified
    # this->screen(), never the merely-intended target -- is what a leg was really
    # benchmarked on. A rejected move (this topology has two same-size 4K outputs, so size
    # alone cannot tell them apart) leaves target/presentation different; publishing only the
    # target here would be sol's blocker moved one layer down into this job. $null on a
    # legacy log line that predates the presentation_screen= field (never guessed).
    $presentationName = if ($placement) { $placement.presentationScreenName } else { $null }
    $presentationPhysical = $null
    if ($null -ne $presentationName) {
        $presentationPhysical = Find-GuiSmokeDisplayScreen -Screens $screens -Name ([string]$presentationName)
    }
    $presentationBlock = $null
    $presentationUnknownReason = $null
    if ($null -ne $presentationPhysical) {
        $presentationBlock = [ordered]@{
            name = $presentationName
            width = $presentationPhysical.physicalWidth
            height = $presentationPhysical.physicalHeight
            refreshHz = $presentationPhysical.refreshHz
        }
    } elseif ($null -ne $presentationName) {
        # Two attached screens of one model share a Qt name, so the name alone cannot say which one
        # presented (Find-GuiSmokeDisplayScreen returns $null for that) -- a distinct reason, because
        # "no line matched" would send a reader looking for a missing log line.
        $sameNamePresentation = @(@($screens) | Where-Object { $null -ne $_ -and [string]$_.name -ieq [string]$presentationName })
        if ($sameNamePresentation.Count -gt 1) {
            $presentationUnknownReason = 'presentation screen name is shared by ' + $sameNamePresentation.Count +
                ' attached screens (indexes ' + (($sameNamePresentation | ForEach-Object { [string]$_.index } | Sort-Object -Unique) -join ',') +
                '): the name cannot tell them apart'
        } else {
            $presentationUnknownReason = 'no gui_smoke.display_screen line matched the presentation screen name'
        }
    } elseif ($appKnown) {
        $presentationUnknownReason = 'smoke log has no presentation_screen field (legacy binary, or window_placement did not match)'
    } else {
        $presentationUnknownReason = 'smoke log not yet available'
    }
    # UM-DISPLAY-QT-WINDOWS-MAPPING-2 (class scope of the PROOF-1 sol r1/r2 blockers): NO target,
    # preference or default stands in for the PRESENTATION -- not for an ambiguous, unmapped or "none"
    # one (r1), and not for an absent one on a legacy log line either (r2: a legacy line's verified=1
    # only says the window matched the target's size, it does not say which screen it was on). The
    # device lookup, displayDegraded and the RESULT tail's DISPLAY=/RES= below read ONLY
    # $presentationBlock / $presentationPhysical, so every unresolved state is UNKNOWN with
    # $presentationUnknownReason. $targetBlock is published as the target and used for nothing else.

    # UM-DISPLAY-SELECT-AND-LOG-1 round 1c (sol BLOCKER 2 / opus design-review hardening): the
    # verdict must be blind to the app's own report the moment the INDEPENDENT Windows-API
    # inventory it is meant to be cross-checked against cannot itself be trusted -- collected=
    # $false, or collected=$true with zero devices / no device whose mode was readable (both
    # plausible in the headless/Session-0 contexts this fleet has hit before).
    # Round 2 (sol PRE-REVIEW #2 BLOCKER b): "some Windows device was readable" is not
    # corroboration -- the screen the leg ACTUALLY presented on (the presentation block's screen,
    # located through the device the app derived for it; the Qt name is an EDID friendly name on
    # a monitor that has one) must map to a Windows device whose own mode was readable, else the
    # verdict is unknown. status: mapped | unreadable (device found, mode not) | unmapped (no
    # inventory device is the one derived) | unknown (no resolvable presentation: ambiguous,
    # unmapped, none or absent -- the target never stands in, see above).
    # (Locals, then one literal: the publish-write lint R5 refuses member assignment in this template.)
    $presentationDeviceStatus = 'unknown'
    $presentationDeviceName = $null
    $presentationMonitorName = $null
    $windowsAnyModeCollected = $false
    # UM-DISPLAY-QT-WINDOWS-MAPPING-PROOF-1: the Qt NAME is not the GDI device name on a monitor that
    # has an EDID name (measured on UM: "PA329C", "LG TV"), so matching it against deviceName left this
    # status permanently 'unmapped' there. The device to look up is the one the APP derived for that
    # screen (display_screen device=, from native origin + physical size); the name is used only when
    # it IS a GDI device name (a monitor with no EDID name, or a log that predates device=) and never
    # when it contradicts the derived device. No lookup device at all -> 'unmapped', never a guess.
    $derivedDevice = if ($presentationPhysical) { [string]$presentationPhysical.device } else { '' }
    $nameIsDevice = ($presentationBlock -and ([string]$presentationBlock.name).StartsWith('\\.\'))
    $lookupDevice = $null
    if (-not [string]::IsNullOrWhiteSpace($derivedDevice)) {
        if (-not $nameIsDevice -or ([string]$presentationBlock.name -ieq $derivedDevice)) { $lookupDevice = $derivedDevice }
    } elseif ($nameIsDevice) {
        $lookupDevice = [string]$presentationBlock.name
    }
    if ($presentationBlock -and $presentationBlock.name) {
        $mappedDevice = @($WindowsInventory.devices | Where-Object {
            $lookupDevice -and $_.deviceName -and ([string]$_.deviceName -ieq $lookupDevice)
        }) | Select-Object -First 1
        if ($null -eq $mappedDevice) {
            $presentationDeviceStatus = 'unmapped'
        } else {
            $presentationDeviceName = $mappedDevice.deviceName
            $presentationMonitorName = $mappedDevice.monitorName
            if ($mappedDevice.modeCollected) {
                $presentationDeviceStatus = 'mapped'
                $windowsAnyModeCollected = $true
            } else {
                $presentationDeviceStatus = 'unreadable'
            }
        }
    }
    $presentationWindowsDevice = [ordered]@{ status = $presentationDeviceStatus; deviceName = $presentationDeviceName; monitorName = $presentationMonitorName }
    $degraded = Get-AttrCudaDisplayDegradedState `
        -TargetWidth $(if ($presentationBlock) { $presentationBlock.width } else { $null }) `
        -TargetHeight $(if ($presentationBlock) { $presentationBlock.height } else { $null }) `
        -ExpectedWidth $ExpectedWidth -ExpectedHeight $ExpectedHeight `
        -WindowsCollected ([bool]$WindowsInventory.collected) -WindowsAnyModeCollected $windowsAnyModeCollected

    [ordered]@{
        # Round 3 (sol hardening): which side of the smoke run this block describes. A refusal that
        # fires before the smoke log exists (SMOKE_RUN_FAILED, VENUE_NOT_QUIESCENT, ...) publishes a
        # 'pre-smoke' block -- the app never reported anything, so nothing in it was measured.
        phase = $(if ($appKnown) { 'post-smoke' } else { 'pre-smoke' })
        # DISPLAY-SMOKE-FAILED-LOG-PRESERVE-1: the same fact as a boolean a consumer can key on. $false
        # means the app never reported a display for this leg (its log was unavailable or unlocatable),
        # so no field below is a measurement of the presented screen and A/B must treat it as unknown.
        measured = $appKnown
        windowsDisplaysCollected = [bool]$WindowsInventory.collected
        windowsDisplays = $WindowsInventory.devices
        windowsDisplaysError = $WindowsInventory.error
        appScreensCollected = $screensCollected
        appScreens = $screens
        appScreensError = $screensError
        target = $targetBlock
        targetSelectionReason = $(if ($targetInfo) { $targetInfo.reason } else { $null })
        targetCandidates = $(if ($targetInfo) { $targetInfo.candidates } else { $null })
        targetUnknownReason = $targetUnknownReason
        presentation = $presentationBlock
        presentationUnknownReason = $presentationUnknownReason
        presentationWindowsDevice = $presentationWindowsDevice
        # Round 3 (opus-blocker-1): the identity the smoke runner's result.json publishes and the
        # comparator consumes, from the SAME shared parser (ConvertFrom-GuiSmokeDisplayLog /
        # Get-GuiSmokeDisplayIdentity, embedded below) -- $null until the smoke log is available.
        # A pre-smoke block carries the parser's identity-UNKNOWN record (identityUnknownReason set),
        # not $null -- the third state a consumer keying on identityUnknownReason already understands.
        presentationIdentity = $(Get-GuiSmokeDisplayIdentity -Selection $AppSelection)
        # Round 2 (sol PRE-REVIEW #2 BLOCKER a): how the venue's preferred monitor name was
        # resolved to the device name handed to the app (mapped|ambiguous|absent|unknown|none).
        preferredWindowsMapping = $PreferredResolution
        placementVerified = $(if ($placement) { $placement.verified } else { 'unknown' })
        selectionFallback = $(if ($targetInfo) { $targetInfo.fallback } else { 'unknown' })
        # UM-DISPLAY-SELECT-AND-LOG-1 round 1c: recorded, never gated -- a Denon leg (real 4K,
        # just not the preferred ASUS PA329C) is still a valid measurement.
        preferredSubstring = $(if ($targetInfo) { $targetInfo.preferred } else { $null })
        preferredMatched = $(if ($targetInfo -and $targetInfo.preferredMatched) { $targetInfo.preferredMatched } else { 'unknown' })
        mode = $(if ($placement) { $placement.mode } else { 'unknown' })
        preview = $(if ($placement) { [ordered]@{ width = $placement.previewWidth; height = $placement.previewHeight } } else { $null })
        previewUnknownReason = $(if ($null -eq $placement) { $placementError } else { $null })
        venue = $Venue
        expected = $(if ($null -ne $ExpectedWidth -and $null -ne $ExpectedHeight) { [ordered]@{ width = $ExpectedWidth; height = $ExpectedHeight } } else { $null })
        displayDegraded = $degraded
    }
}

function Get-AttrCudaDisplayResultTail([object]$DisplayBlock) {
    # UM-DISPLAY-SELECT-AND-LOG-1 item 2d: the shared RESULT-line tail --
    # "DISPLAY=<name> RES=<w>x<h>@<hz> DEGRADED=<0|1|unknown> PREVIEW=<w>x<h>" -- appended to every
    # RESULT= line from the point the display block is fully known onward (once the smoke log has
    # been parsed). Third state (item e): a $null target/preview reads 'unknown', never a guessed
    # value and never folded into a passing/zero reading.
    # Round 1c (sol BLOCKER 3 job-side gap): DISPLAY=/RES= report the ACTUAL presentation
    # screen once known, and NOTHING ELSE: an ambiguous, unmapped, "none" or absent (legacy log)
    # presentation reads unknown, never the intended target (UM-DISPLAY-QT-WINDOWS-MAPPING-2 --
    # sol's r1/r2 blockers). The reverse is exactly the failure sol flagged: a rejected move whose
    # RESULT line still named the 4K target.
    $presented = $DisplayBlock.presentation
    $displayName = if ($presented) { $presented.name } else { 'unknown' }
    $res = if ($presented) {
        "$($presented.width)x$($presented.height)@$($presented.refreshHz)"
    } else { 'unknown' }
    $degradedField =
        if ($DisplayBlock.displayDegraded -eq $true) { '1' }
        elseif ($DisplayBlock.displayDegraded -eq $false) { '0' }
        else { 'unknown' }
    $previewField = if ($DisplayBlock.preview) { "$($DisplayBlock.preview.width)x$($DisplayBlock.preview.height)" } else { 'unknown' }
    # UM-DISPLAY-SELECT-AND-LOG-1 round 1c: recorded, never gated -- matched|absent|not_max|none,
    # or 'unknown' when the app never logged it (a legacy binary/log).
    $preferredField = if ($DisplayBlock.preferredMatched) { $DisplayBlock.preferredMatched } else { 'unknown' }
    "DISPLAY=$displayName RES=$res DEGRADED=$degradedField PREVIEW=$previewField PREFERRED=$preferredField"
}

foreach ($item in @(
    @{ path=(Join-Path $Cache $PresentMonName); sha=$PresentMonSha }
)) {
    if (-not (Test-Path -LiteralPath $item.path)) { throw "cache missing $($item.path)" }
    if ((Get-Sha $item.path 'presentmon-hash') -ne $item.sha) { throw "hash mismatch $($item.path)" }
}
Write-JobTrace 'step presentmon-verified'
# Non-transactional publish fix (BLOCKER): existence of the exe/DLL/pkg alone does not
# prove they belong together -- a compile job's publish could have been interrupted
# between renames. The compile job's cache manifest (holding all three lowercase
# sha256s, written LAST after the atomic rename) is REQUIRED, and every one of the
# three cached files' sha256 is verified against it before anything is trusted.
$buildManifestName = "playback-attr-3-cuda-$($SourceCommit.Substring(0,12))-build.json"
$buildManifestPath = Join-Path $Cache $buildManifestName
# AUTHENTICATE THE MANIFEST BEFORE READING A SINGLE FIELD OF IT (sol, PR #133 r2). The cache is
# mutable and this job does not own it; a same-named build.json with matching artifacts would
# otherwise forge pendingSymbolPresence and the whole DLL association. $BuildManifestSha256 was
# baked in by the generator from the sha the assembler/staging step printed, and the check runs
# BEFORE ConvertFrom-Json -- a parsed field is already a trusted field. The same call also
# requires sourceCommit to equal the pinned commit, dllPairManifestSha256 to be present (so the
# exe's DLL pair is chained back to the Ultra-Magnus manifest rather than merely asserted), and
# pendingSymbolPresence to be a real boolean.
$buildManifest = Assert-AttrCudaBuildManifest -Path $buildManifestPath -ExpectedSha256 $BuildManifestSha256 -ExpectedSourceCommit $SourceCommit
# pendingSymbolPresence is READ, never re-derived here (swarm ruling
# .claude-state/fleet-runs/swarm-attr3-buildhost-20260916T2150Z/SYNTHESIS.md): this host has no
# VC tools at all, so the old on-Bachelor MSVC export-inspection probe could only ever throw.
# The symbol test runs on the host that built the DLL
# (tools/profiling/ultramagnus/playback-attr-3-cuda-dll-job.ps1) and is carried in the build
# manifest, whose bytes are now authenticated above.
$pendingSymbolPresence = [bool]$buildManifest.pendingSymbolPresence
$dllPairManifestSha256 = ([string]$buildManifest.dllPairManifestSha256).ToLowerInvariant()
# VENUE-STAGE-CLAIM-SHAPE-1 >>>
# VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3 (adversary A1 on ce5a0380): each digest is read through the ONE claim-shape predicate (embedded
# above), never by member access: member enumeration turned a nested [["<hex>"]] into a digest here while the stage job's guard refused it.
# A claim of any other shape is '' and refused below as a missing sha256.
$manifestChecks = @(
    @{ label = 'packageZip'; path = (Join-Path $Cache $BasePackageZip); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'packageZip') },
    @{ label = 'exe'; path = (Join-Path $Cache $ExeName); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'exe') },
    @{ label = 'dll'; path = (Join-Path $Cache $ReconName); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'dll') }
)
# VENUE-STAGE-CLAIM-SHAPE-1 <<<
# BACHELOR-OWNER-CLIP-STAGE-STALL-1: each cached artifact is hashed ONCE per job. The digest that
# just matched the authenticated manifest is kept and reused below as the expected value for the
# deployed copies -- the deployed-copy comparison further down still catches any change since.
$manifestHashes = @{}
foreach ($check in $manifestChecks) {
    if (-not (Test-Path -LiteralPath $check.path)) { throw "cache missing $($check.path)" }
    if ([string]::IsNullOrWhiteSpace($check.expectedSha)) { throw "build manifest $buildManifestName is missing a sha256 for $($check.label)" }
    $manifestHashes[$check.label] = Get-Sha $check.path "manifest-$($check.label)-hash"
    if ($manifestHashes[$check.label] -ne $check.expectedSha.ToUpperInvariant()) { throw "hash mismatch (vs build manifest $buildManifestName) for $($check.path)" }
}
# VENUE-STAGE-CLAIM-SHAPE-1 >>>
# VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r27 (adversary pass-29 A1 on 7f1886f1): the manifest is re-authenticated LAST, after every artifact hash. A stager
# repairing this sha retires build.json first, renames the repaired artifacts in, and publishes the new manifest last, so a read that authenticated M0 and then
# hashed artifacts mid-repair finds no build.json (or other bytes) here and is refused, never recorded as verified (VenueChain's reader already checks last).
[void](Assert-AttrCudaBuildManifest -Path $buildManifestPath -ExpectedSha256 $BuildManifestSha256 -ExpectedSourceCommit $SourceCommit)
# VENUE-STAGE-CLAIM-SHAPE-1 <<<
Write-JobTrace 'step build-manifest-artifacts-verified'
if (-not (Test-Path -LiteralPath (Join-Path $Cache $PresentMonName))) { throw "cache missing $PresentMonName" }
# ATTR3-SMOKE-RUNNER-DEPS-1 round 3 (NARROW BY REDESIGN): the runner alone is not launchable --
# it is one file in an explicitly pinned six-file manifest (four dot-sourced siblings and one
# imported module besides the runner itself), all resolved via $PSScriptRoot, and staging
# only the runner (ATTR3-SMOKE-RUNNER-PIN-1) left Bachelor unable to reach line 1 of playback,
# which PRESENTMON_TIMEOUT then mis-reported as a PresentMon problem. Round 1/2 checked the
# closure directory with an inline exact-set loop DUPLICATED between this job and the stager's
# own "already staged" check -- exactly the shape that lets the two silently drift apart. Both
# jobs now embed the SAME Get-AttrCudaClosureDirectoryMismatch function text
# (Get-AttrCudaEmbeddedFunctionSource), so there is only ever one definition of "matches exactly"
# to drift from. Checked HERE -- before PresentMon starts, before the app launches, before any
# run is spent -- naming the failing file so a refusal says WHICH dependency is stale or missing.
$smokeRunnerClosureDir = Join-Path $Cache $SmokeRunnerClosureDirName
$smokeRunnerClosureMismatch = Get-AttrCudaClosureDirectoryMismatch -Dir $smokeRunnerClosureDir -Entries $SmokeRunnerClosure
if ($null -ne $smokeRunnerClosureMismatch) {
    throw "ATTRCUDA_SMOKE_RUNNER_STALE $smokeRunnerClosureMismatch"
}
# Fixture runs open the cached clip named at generation time, checked for residence in the
# agent cache -- unchanged from before ATTR3-FOOTAGE-BIND-1. An owner run has no single
# authorized path to check here at all: its parts are verified below, after $Pub exists, and
# $clipPath is set only once every part has PASSed (never composed from $Cache/$ClipId).
if ($FixtureRehearsal) {
    $clipPath = $AuthorizedClipPath
    # Injection guard (sol PR #131 r4): the path is later embedded in a nested pwsh -Command string.
    if ($clipPath -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.\\-]+$') { throw "authorized clip path contains characters outside the allowlist" }
    if ((Split-Path -Parent $clipPath) -ine $Cache) { throw "authorized clip path is not directly inside the agent cache" }
    if ([IO.Path]::GetFileNameWithoutExtension($clipPath) -cne $ClipId) { throw "authorized clip path does not name clip id $ClipId" }
    if (-not (Test-Path -LiteralPath $clipPath -PathType Leaf)) { throw "authorized clip path is missing on this host" }
}

# $Work and $Pub already exist (created at job start, alongside the TEMP/TMP scratch
# dir under $Work) -- do not remove/recreate $Work here, which would delete the live
# $env:TEMP/$env:TMP scratch dir out from under this process.
New-Item -ItemType Directory -Path (Join-Path $Work 'out') -Force | Out-Null
# The outbox is created explicitly (never as a side effect of -Force on a deeper path), so its
# parent is checked for links like every other directory this job creates.
[void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
[void](New-AttrCudaDirectory -Path $Pub)

# ATTR3-FIXTURE-STAGE-1: a fixture run authenticates the cached clip's CONTENT before it is
# ever opened -- a cache file name proves nothing about its bytes. Hashed and checked before any
# package is deployed or playback launched.
Write-JobTrace 'step footage-verify start'
if ($FixtureRehearsal) {
    $actualClipSha256 = (Get-AttrCudaFileSha256Blocks -Path $clipPath -TracePath $Trace -Label 'fixture-identity-hash').sha256
    if ($actualClipSha256 -ne $FixtureSha256) {
        $mismatch = [ordered]@{
            schema='playback-attr-3-cuda-venue.v1'; result='FIXTURE_CONTENT_MISMATCH'
            fixtureRehearsal=$FixtureRehearsal
            displayWake=$displayWake
            clipPath=$clipPath; expectedSha256=$FixtureSha256; actualSha256=$actualClipSha256
            sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
        }
        Save-Json $mismatch (Join-Path $Pub 'summary.json')
        Write-Output "RESULT=FIXTURE_CONTENT_MISMATCH EXPECTED=$FixtureSha256 ACTUAL=$actualClipSha256 ARTIFACTS=$Pub"
        exit 17
    }
} else {
    # ATTR3-FOOTAGE-BIND-1 PR-B: an owner run authenticates EVERY part's CONTENT -- exists,
    # readable, length, sha256, via the SAME Test-AttrCudaFootagePart the presence-probe job
    # uses -- before anything is deployed, before PresentMon starts, and before the smoke
    # child runs. The resolver's cross-check baked these parts in; this is the live-filesystem
    # re-check that never just takes the resolver's word for it.
    $ownerRawParts = @($OwnerPartsJson | ConvertFrom-Json)
    $ownerPartResults = [System.Collections.Generic.List[object]]::new()
    $ownerDecodedParts = [System.Collections.Generic.List[object]]::new()
    foreach ($rawPart in ($ownerRawParts | Sort-Object { [int]$_.index })) {
        # The path never travels as a literal: decoded from base64 IN THIS PROCESS, on this
        # host, and used only through -LiteralPath calls -- never re-embedded into a string
        # PowerShell parses as code.
        $decoded = Read-AttrCudaBase64Payload -Base64 $rawPart.pathBase64
        $partPath = ConvertTo-AttrCudaUtf8String -Bytes $decoded.bytes
        # BACHELOR-OWNER-CLIP-STAGE-STALL-1: this is the CHEAP screen -- existence, readability
        # and length, no content read. The clip is read in full exactly ONCE per job, further
        # down, through the link this job holds open (the identity hash that doubles as the
        # cache pre-warm); it used to be hashed here AND again there, then read by the smoke
        # runner and by the app -- three to four cold reads at ~2.3 MB/s.
        $status = Test-AttrCudaFootagePart -Path $partPath -ExpectedLength ([int64]$rawPart.length) -ExpectedSha256 ([string]$rawPart.sha256) -LengthOnly
        Write-JobTrace "footage part=$($rawPart.index) screen status=$status length=$($rawPart.length)"
        [void]$ownerPartResults.Add([ordered]@{ index = [int]$rawPart.index; status = $status })
        [void]$ownerDecodedParts.Add([ordered]@{ index = [int]$rawPart.index; path = $partPath; length = [int64]$rawPart.length; sha256 = [string]$rawPart.sha256 })
    }
    $ownerFailingParts = @($ownerPartResults | Where-Object { $_.status -ne 'PASS' })
    if ($ownerFailingParts.Count -gt 0) {
        # Per-part index and status only -- never a path -- in every reader-facing output below.
        $notVerified = [ordered]@{
            schema='playback-attr-3-cuda-venue.v1'; result='OWNER_FOOTAGE_NOT_VERIFIED'
            fixtureRehearsal=$FixtureRehearsal
            displayWake=$displayWake
            parts=@($ownerPartResults)
            sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
        }
        Save-Json $notVerified (Join-Path $Pub 'summary.json')
        $partsSummary = (($ownerPartResults | ForEach-Object { "$($_.index)=$($_.status)" }) -join ',')
        Write-Output "RESULT=OWNER_FOOTAGE_NOT_VERIFIED PARTS=$partsSummary ARTIFACTS=$Pub"
        exit 19
    }

    # ATTR3-FOOTAGE-BIND-1 PR-B round 4 (STRUCTURAL, closes B1/B2). The parts just verified on
    # the owner's OWN directory never travel any further: a PRIVATE, neutrally-named directory is
    # built under this job's own $Work -- one VIEW per verified part -- so the smoke runner's own
    # sibling glob and the app's own continuation-part walk / sidecar file see ONLY the parts this
    # job verified, and every path this job hands to the smoke child or writes into $Pub from here
    # on names only an entry under $OwnerClipDir (never the owner's real directory).
    # OWNER-FOOTAGE-NO-HARDLINK-1: a view is a FILE SYMBOLIC LINK to the original where this venue
    # can create one (probed now, typed), else a VERIFIED BYTE COPY -- never a hard link, which
    # would be a second name of the owner's bytes for any delete, sweep or write to destroy.
    try {
        $ownerAssertedParts = Assert-AttrCudaOwnerPartsNaming -Parts $ownerDecodedParts
    } catch {
        $notContiguous = [ordered]@{
            schema='playback-attr-3-cuda-venue.v1'; result='OWNER_PARTS_NOT_CONTIGUOUS'
            fixtureRehearsal=$FixtureRehearsal
            displayWake=$displayWake
            partCount=$ownerDecodedParts.Count
            sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
        }
        Save-Json $notContiguous (Join-Path $Pub 'summary.json')
        Write-Output "RESULT=OWNER_PARTS_NOT_CONTIGUOUS ARTIFACTS=$Pub"
        exit 20
    }

    $OwnerClipDir = New-AttrCudaDirectory -Path (Join-Path $Work 'owner-clip')
    $ownerVerifiedParts = [System.Collections.Generic.List[object]]::new()
    $ownerViewCapability = Test-AttrCudaSymlinkCapability -Directory $OwnerClipDir -Journal $OwnerJournal
    $ownerViewMode = if ($ownerViewCapability.Capable) { 'symlink' } else { 'copy' }
    Write-JobTrace "footage view mode=$ownerViewMode capability=$($ownerViewCapability.Result)"
    $part = $null
    # ATTR3-FOOTAGE-BIND-1 PR-B round 5 (astra major): the cleanup `try` wraps this ENTIRE loop --
    # pinning every original, building every view, opening every held handle, and re-verifying
    # every view's content -- not just the code from a view's successful creation onward. One catch
    # below handles every failure shape (no room for a copy, a pin or view that could not be
    # built, a post-view content mismatch, a view that changed before launch): $part still holds
    # the failing iteration's value here (a PowerShell `foreach` variable is not iteration-scoped,
    # so it survives the loop being broken out of by an exception), which is enough to report the
    # affected index without re-deriving it from the exception text.
    try {
        if ($ownerViewMode -eq 'copy') {
            Assert-AttrCudaOwnerFootageCopySpace -Directory $OwnerClipDir -Parts @($ownerAssertedParts)
        }
        foreach ($part in $ownerAssertedParts) {
            # THE PIN: the ORIGINAL part opened read-only with FileShare.Read, held until the smoke
            # child has exited (see the `finally` at the end of this job). FileShare.Read grants
            # neither write nor delete, so no other process can truncate, replace, rename or delete
            # the original while a measurement reads its view.
            $pin = Open-AttrCudaReadOnlyHandle -Path $part.path
            [void]$ownerViewHandles.Add($pin)
            $view = New-AttrCudaOwnerFootageView -Directory $OwnerClipDir -Index $part.index -SourcePath $part.path -PinStream $pin -Mode $ownerViewMode -Journal $OwnerJournal
            [void]$ownerViews.Add($view)
            [void]$ownerViewHandles.Add($view.ViewStream)
            $linkPath = $view.Path
            Write-JobTrace "footage part=$($part.index) viewed ($ownerViewMode) and pinned; identity hash start"
            # THE one full read of this part's bytes for the identity check: length, then a
            # large-block sha256 of the view (a symlink to the pinned original, or the verified
            # copy), traced with its size and rate. Never skipped -- it is the identity/consent
            # check -- and never repeated: the app that follows reads the pages this pass warmed.
            $relinkStatus = Test-AttrCudaFootagePart -Path $linkPath -ExpectedLength $part.length -ExpectedSha256 $part.sha256 -TracePath $Trace -TraceLabel "footage-part$($part.index)-identity-hash"
            Write-JobTrace "footage part=$($part.index) identity status=$relinkStatus"
            if ($relinkStatus -ne 'PASS') {
                throw "OWNER_FOOTAGE_NOT_VERIFIED status=$relinkStatus"
            }
            if ($part.index -eq 0) { $clipPath = $linkPath }
            [void]$ownerVerifiedParts.Add([ordered]@{ path = $linkPath; length = $part.length; sha256 = $part.sha256 })
        }
        Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews)
    } catch {
        # Closes whatever handles were acquired before the failure and removes only the view
        # entries this job recorded (by identity) -- never throws, so the refusal below is always
        # reached.
        Close-AttrCudaOwnerFootageWorkspace -Handles $ownerViewHandles -Views @($ownerViews)
        $message = $_.Exception.Message
        $failedIndex = if ($message -match '\bpart (\d+)\b') { [int]$Matches[1] } elseif ($null -ne $part) { $part.index } else { -1 }
        if ($message -match '^OWNER_FOOTAGE_NOT_VERIFIED status=(\S+)$') {
            $relinkRefusal = [ordered]@{
                schema='playback-attr-3-cuda-venue.v1'; result='OWNER_FOOTAGE_NOT_VERIFIED'
                fixtureRehearsal=$FixtureRehearsal
                displayWake=$displayWake
                parts=@(@{ index = $failedIndex; status = $Matches[1] })
                sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
            }
            Save-Json $relinkRefusal (Join-Path $Pub 'summary.json')
            Write-Output "RESULT=OWNER_FOOTAGE_NOT_VERIFIED PARTS=$failedIndex=$($relinkRefusal.parts[0].status) ARTIFACTS=$Pub"
            exit 19
        }
        # Any other failure in this block is reported by a fixed token and the part index only,
        # never a path or the raw exception text.
        $viewToken = ($message -split '\s+')[0]
        if ($viewToken -ne 'OWNER_FOOTAGE_VIEW_NO_SPACE' -and $viewToken -ne 'OWNER_FOOTAGE_VIEW_CHANGED') { $viewToken = 'OWNER_FOOTAGE_VIEW_FAILED' }
        $viewExitCode = switch ($viewToken) { 'OWNER_FOOTAGE_VIEW_NO_SPACE' { 21 } 'OWNER_FOOTAGE_VIEW_CHANGED' { 24 } default { 22 } }
        $viewRefusal = [ordered]@{
            schema='playback-attr-3-cuda-venue.v1'; result=$viewToken
            fixtureRehearsal=$FixtureRehearsal
            displayWake=$displayWake
            viewMode=$ownerViewMode
            partIndex=$failedIndex
            sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
        }
        Save-Json $viewRefusal (Join-Path $Pub 'summary.json')
        Write-Output "RESULT=$viewToken PART=$failedIndex ARTIFACTS=$Pub"
        exit $viewExitCode
    }

    # BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f (sol BLOCKER): the smoke runner used to hash every
    # part again, in small blocks, before it launched anything (0.55 MB/s on the measurement host;
    # untraced; outside its own process timeout). Every part was just verified above, in full, on a
    # handle this job STILL HOLDS through the smoke run, so that verified identity is handed to the
    # runner instead: it records it, and honours an entry only while the file keeps the bound length
    # and stays pinned by that handle -- so the file the app opens is the file that was hashed.
    if ($RunnerAcceptsVerifiedClipBinding) {
        $VerifiedClipBindingPath = Join-Path $Work 'verified-clip-binding.json'
        [void](Publish-AttrCudaText -Path $VerifiedClipBindingPath -Value (New-AttrCudaVerifiedClipBinding -Parts @($ownerVerifiedParts)))
        Write-JobTrace "footage verified identity handed to the smoke runner parts=$($ownerVerifiedParts.Count)"
    } else {
        Write-JobTrace 'WARNING smoke runner at this SourceCommit takes no verified clip binding: it will read the clip again itself'
    }
}

# ATTR3-FOOTAGE-BIND-1 PR-B round 4: everything from here to the end of the job runs inside the
# same outer `try`/`finally` (opened at Start-AttrCudaDisplayWake, above -- CUDA-PERF-
# DISPLAY-WAKE-3 round 1b) so the private directory's read-share handles (opened above, owner runs
# only) are always closed and its neutrally-named links are always cleaned up -- on every exit
# path below, including an early `exit N` (PowerShell still runs a pending `finally` on `exit`,
# proven by CI before this shipped) and an uncaught terminating error. $OwnerClipDir stays $null
# for a fixture run, so the `finally` is a no-op there.
Write-JobTrace 'step footage-verify done'
Write-JobTrace 'step package-expand start'
Expand-Archive -LiteralPath (Join-Path $Cache $BasePackageZip) -DestinationPath (Join-Path $Work 'pkg') -Force
Write-JobTrace 'step package-expand done'
# CUDA-PERF-DISPLAY-WAKE-1/2. OWNER (2026-09-25): "if display is asleep just wake it. its just the
# blank screensaver". $displayWake/$displayWakeKeepAlive were already started at the very top of
# this job (round 1c -- see that block's own comment for why: closing the gap between job claim
# and the keep-alive's first nudge), so nothing further is needed here; both are released in the
# `finally` below, on every exit path.
$baseExe = Get-ChildItem -LiteralPath (Join-Path $Work 'pkg') -Recurse -Filter $BasePackageExeName | Select-Object -First 1
if (-not $baseExe) { throw "base package executable not found: $BasePackageExeName" }
$pkgDir = $baseExe.Directory.FullName
$exePath = Join-Path $pkgDir $ExeName
$reconDll = Join-Path $pkgDir 'igpu_recon_cuda.dll'
# The cached exe/DLL were hashed once, in the manifest check above; that digest (already equal to
# the authenticated manifest's) is the expected value for the deployed copies. Re-hashing the
# cache here again would only re-read the same bytes.
$cacheExeSha = $manifestHashes['exe']
$cacheReconSha = $manifestHashes['dll']
Write-JobTrace 'step deploy start'
[void](Publish-AttrCudaFileCopy -Source (Join-Path $Cache $ExeName) -Destination $exePath)
[void](Publish-AttrCudaFileCopy -Source (Join-Path $Cache $ReconName) -Destination $reconDll)
if ((Get-Sha $exePath 'deployed-exe-hash') -ne $cacheExeSha -or (Get-Sha $reconDll 'deployed-dll-hash') -ne $cacheReconSha) {
    throw 'deployed artifact hash verification failed (copy from cache did not round-trip)'
}
Write-JobTrace 'step deploy done'

# GPU-PREF-REGISTRY-STOP-AND-PRUNE-1 (NA-8): this job used to write one per-app GPU-preference value per staged exe
# path into the venue's DirectX user key -- a new value on every build, never pruned, and the owner's graphics
# state is never an agent's to change. MLVApp.exe requests the discrete GPU itself (NvOptimusEnablement and
# AmdPowerXpressRequestHighPerformance, platform/qt/main.cpp); the adapter it actually got is recorded from its
# own GL_RENDERER log lines in the smoke evidence.
# PLAYBACK-CLIP-LENGTH-ENFORCE-4 (ATTR3-DEAD-REGISTRY-SEED-1): this job used to seed seven app settings under the
# venue's HKCU app key. An automation run (the smoke the job launches) reads a RUN-SCOPED settings store and never
# that key, so the seeds changed nothing but the venue's own saved settings. Every value it wrote is what the app
# already uses: processing subset (the runner/app option default is Subset), zebras and caching off, QualityMode 1
# (HighQuality), PreviewMode 0 (SharpSmooth), ScaleFactorOverride 0 (auto), PreviewResolution 0 (Auto) -- pinned in
# tools/repo_hygiene/test_playback_evidence_completeness.py against the app's compiled defaults.

# UM-DISPLAY-SELECT-AND-LOG-1 item 2/2a: the Windows view of every active display, captured before
# any measurement (the CPU quiescence sample below, then the smoke run) -- independent of Qt, and
# published in every summary.json this leg writes from here on, including a refusal that never
# reaches the smoke run. $measurementVenue/-Expected* are resolved here too: only 'ultra-magnus'
# carries a known expected resolution (Get-AttrCudaMeasurementVenue's own header explains why
# Bachelor does not).
$windowsDisplayInventory = Get-AttrCudaWindowsDisplayInventory
$measurementVenue = Get-AttrCudaMeasurementVenue
$expectedDisplayWidth = $null
$expectedDisplayHeight = $null
# UM-DISPLAY-SELECT-AND-LOG-1 round 1c (measured topology): kept next to the expected
# resolution in this one venue table. Tie-break only -- real resolution always wins first.
$displayPreferSubstring = ''
if ($measurementVenue -eq 'ultra-magnus') {
    $expectedDisplayWidth = 3840
    $expectedDisplayHeight = 2160
    $displayPreferSubstring = 'PA329C'
}
# Round 2 (sol PRE-REVIEW #2 BLOCKER a): the substring names the MONITOR as Windows reports it;
# Resolve monitorName -> GDI deviceName here (from the same independent inventory) and hand the
# app THAT; the app matches it against the device it derives per QScreen (display_screen device=),
# because QScreen::name() is the EDID friendly name on a monitor that has one, not the GDI name
# (UM-DISPLAY-QT-WINDOWS-MAPPING-PROOF-1). Non-mapped outcomes keep the substring.
$displayPreferResolution = Resolve-AttrCudaPreferredDisplay -WindowsInventory $windowsDisplayInventory -Substring $displayPreferSubstring
$displayPreferArgument = $displayPreferResolution.argument
# -AppSelection $null until the smoke log is parsed further down -- appScreens/target/mode/
# preview read 'unknown' with their own reason until then (Build-AttrCudaDisplayBlock's header).
$displayBlock = Build-AttrCudaDisplayBlock -WindowsInventory $windowsDisplayInventory `
    -Venue $measurementVenue -ExpectedWidth $expectedDisplayWidth -ExpectedHeight $expectedDisplayHeight `
    -AppSelection $null -PreferredResolution $displayPreferResolution

# UM-DISPLAY-SELECT-AND-LOG-1 round 2b: LoadPercentage is frequency-scaled processor UTILITY,
# not busy time -- a hub probe on Ultra-Magnus (2026-09-26T15:51Z, same ~26s window) read
# LoadPercentage at 73/82/83 while \Processor(_Total)\% Processor Time read 21.4/43.2/37 on the
# same i9-13900KS, so gating on utility alone refused three legs at 58-83% while real busy time
# was ~15-40%. The gate below reads TIME; utility is still recorded for continuity, never for the
# decision. Both metrics and the top 10 CPU-seconds consumers are published in summary.json on
# BOTH this refusal path and the pass path (see the cpuQuiescence block in the evidence
# manifest written further down).
Write-JobTrace 'step quiescence-check start'
$cpuProcessBefore = Get-AttrCudaProcessCpuSnapshot
$cpuUtilitySamples = @()
$cpuTimeSamples = @()
$cpuTimeUnknownReason = $null
for ($i = 0; $i -lt 3; $i++) {
    $sample = Get-AttrCudaQuiescenceSample
    $cpuUtilitySamples += $sample.utilityPercent
    if ($null -eq $sample.timePercent) {
        if ($null -eq $cpuTimeUnknownReason) { $cpuTimeUnknownReason = $sample.timePercentError }
    } else {
        $cpuTimeSamples += $sample.timePercent
    }
    if ($i -lt 2) { Start-Sleep -Seconds 12 }
}
$cpuProcessAfter = Get-AttrCudaProcessCpuSnapshot
$topCpuProcesses = @(Get-AttrCudaTopCpuProcesses -Before $cpuProcessBefore -After $cpuProcessAfter -Count 10)

$avgUtility = Get-Mean ($cpuUtilitySamples | Where-Object { $null -ne $_ })
# Third state: a sample count short of every requested reading (one or more counter reads
# failed) makes the WHOLE gate unknown and REFUSES -- never averaged over whatever did read,
# which would silently treat "could not measure" as "measured low".
$cpuTimeUnknown = $cpuTimeSamples.Count -lt 3
$avgTime = if ($cpuTimeUnknown) { $null } else { Get-Mean $cpuTimeSamples }
$cpuThresholdPercent = __CPU_QUIESCENCE_THRESHOLD_PERCENT__
Write-JobTrace "step quiescence-check done cpuTimeMean=$avgTime cpuUtilityMean=$avgUtility cpuTimeUnknown=$cpuTimeUnknown"
# UM-DISPLAY-SELECT-AND-LOG-1 round 1c (opus design-review hardening item 4): written
# fail-closed as "-not (<= threshold)", not "-gt threshold" -- a stray NaN that ever reached
# this point (Get-AttrCudaQuiescenceSample now refuses one before averaging) would compare
# false against BOTH -gt and -le, so only the negated -le form refuses it; -gt alone would
# silently pass.
if ($cpuTimeUnknown -or -not ($avgTime -le $cpuThresholdPercent)) {
    $venue = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'
        result='VENUE_NOT_QUIESCENT'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        cpuUtilitySamples=$cpuUtilitySamples
        cpuUtilityMean=$avgUtility
        cpuTimeSamples=$cpuTimeSamples
        cpuTimeMean=$avgTime
        cpuTimeUnknown=$cpuTimeUnknown
        cpuTimeUnknownReason=$cpuTimeUnknownReason
        cpuThresholdPercent=$cpuThresholdPercent
        topCpuProcesses=$topCpuProcesses
        display=$displayBlock
        sourceCommit=$SourceCommit
        clipId=$ClipId
        executableSha256=$cacheExeSha
        artifactRoot=$Pub
    }
    Save-Json $venue (Join-Path $Pub 'summary.json')
    $cpuTimeField = if ($cpuTimeUnknown) { 'unknown' } else { $avgTime }
    Write-Output "RESULT=VENUE_NOT_QUIESCENT CPU_TIME=$cpuTimeField CPU_UTILITY=$avgUtility ARTIFACTS=$Pub"
    exit 12
}
# BACHELOR-QUIET-PRELOAD-UNKNOWN-1 >>>
# BACHELOR-QUIET-PRELOAD-UNKNOWN-1: the pre-load sample above has passed the gate. The PRESENTMON_UNAVAILABLE terminals below that the runner can still turn into a
# PASS/FAIL receipt (the wait failure with its counters, the display report's PRESENTMON_UNAVAILABLE) carry it as this record -- the same keys and values the evidence
# manifest publishes on the pass path (test_attr_cuda_cpu_quiescence pins them equal) -- so the batch classes such a leg by its sample, not QUIET_PRELOAD_UNKNOWN, and
# counts it only when its receipt is PASS/FAIL. The spawn failure (no counters: always INVALID), DISPLAY_ASLEEP (VENUE_UNHEALTHY) and every summary written before the
# gate never carry it.
$cpuQuiescenceRecord = [ordered]@{
    utilitySamples=$cpuUtilitySamples; utilityMeanPercent=$avgUtility
    timeSamples=$cpuTimeSamples; timeMeanPercent=$avgTime; timeUnknown=$cpuTimeUnknown
    thresholdPercent=$cpuThresholdPercent
    pass=(-not $cpuTimeUnknown -and $avgTime -le $cpuThresholdPercent)
    topCpuProcesses=$topCpuProcesses
}
Write-JobTrace "step quiescence-record timeMean=$avgTime"
# BACHELOR-QUIET-PRELOAD-UNKNOWN-1 <<<

$legOut = Join-Path $Work 'out\diagnostic'
New-Item -ItemType Directory -Path $legOut -Force | Out-Null
$resultPath = Join-Path $legOut 'result.json'
$presentMonPath = Join-Path $legOut 'presentmon.csv'
# DVE-PRESENTMON-EVIDENCE-1 item 1: PresentMon's own console output, captured beside its CSV (it used to run hidden with no streams, so a clean stop with no CSV
# could not say why); published, bounded, by Publish-AttrCudaPresentMonCaptureEvidence once the capture is over.
$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'
$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'
$smoke = Join-Path $smokeRunnerClosureDir $SmokeRunnerName
$telemetryArmEnvs = if ($TelemetryArm -eq 'LIGHT') {
    # Only what MLVAPP_GPU_PLAYBACK_RECON_ELIGIBILITY_DIAG and the gpu_window swap
    # counters/summary need, plus the opt-out that suppresses the per-frame/per-swap/
    # per-superseded-frame qInfo() lines MLVAPP_PLAYBACK_SMOKE_TELEMETRY alone still gates.
    @(
        'MLVAPP_PLAYBACK_SMOKE_TELEMETRY=1',
        'MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG=1',
        'MLVAPP_GPU_PLAYBACK_RECON_ELIGIBILITY_DIAG=1'
    )
} else {
    @(
        'MLVAPP_PLAYBACK_SMOKE_TELEMETRY=1',
        # HEAVY-FRAME-LOG-1 >>>
        # PROCESSED8-MEASURED-BRANCH-HEAVY-LEG-SPEC-1 r2: HEAVY names the per-frame opt-out at its OFF value. The runner builds the app's environment from its own
        # process environment plus this list, and the app suppresses the playback_smoke.frame rows for any value it does not read as off, so an inherited
        # MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG=1 (a shell, a Scheduled Task env block) would turn a HEAVY leg into a LIGHT one and Get-FrameRows
        # would throw 'only 0 high-resolution frame rows' before the leg publishes. LIGHT is unchanged.
        'MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG=0',
        # HEAVY-FRAME-LOG-1 <<<
        'MLVAPP_PLAYBACK_SMOKE_TIMELINE_TELEMETRY=1',
        'MLVAPP_PLAYBACK_DETAILED_TIMELINE_TELEMETRY=1',
        'MLVAPP_GPU_PLAYBACK_RECON_ELIGIBILITY_DIAG=1',
        'MLVAPP_STAGE_TIMING=1',
        'MLVAPP_PERF_FIELD_LOG=1'
    )
}
$envs = @(
    'MLVAPP_PLAYBACK_QUALITY_MODE=phase3_hq',
    'MLVAPP_PLAYBACK_AGGRESSIVE_PREVIEW=0',
    'MLVAPP_PLAYBACK_PREVIEW_MODE=sharp_smooth'
) + $telemetryArmEnvs + @(
    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
    'MLVAPP_GPU_PLAYBACK_RECON=1',
    'MLVAPP_GPU_PLAYBACK_RECON_BACKEND=cuda',
    ('MLVAPP_GPU_PLAYBACK_RECON_DLL=' + $reconDll),
    'MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D=0',
    'MLVAPP_EXPERIMENTAL_GPU_PROCESSING=1',
    'MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER=1',
    'MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT=1',
    'MLVAPP_VIEWPORT_PRESENT_DIAG=1',
    'MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT=1',
    'MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT=1',
    'MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT=1',
    ('QT_PLUGIN_PATH=' + $pkgDir),
    ('QT_QPA_PLATFORM_PLUGIN_PATH=' + (Join-Path $pkgDir 'platforms')),
    'QT_OPENGL=desktop',
    'QT_FORCE_STDERR_LOGGING=1'
) + $(if ($DisablePaintPerSubmit) { @('MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0') } else { @() })
# Shipping default: scale factor 4. Unlike PLAYBACK-ATTR-2, no
# MLVAPP_PLAYBACK_SCALE_FACTOR override is emitted; -ScaleFactor 4 is explicit
# below for self-documentation even though it is run-release-gui-smoke.ps1's own
# default.
$envList = "'" + ($envs -join "','") + "'"
function ConvertTo-PsSingleQuoted([string]$Value) { "'" + $Value.Replace("'", "''") + "'" }
$cmd = "& $(ConvertTo-PsSingleQuoted $smoke) -ExePath $(ConvertTo-PsSingleQuoted $exePath) -Input $(ConvertTo-PsSingleQuoted $clipPath) -Output $(ConvertTo-PsSingleQuoted $resultPath) -Seconds $PlaySeconds -StartFrame 0 -SettleMs 2500 -ProcessTimeoutMs $SmokeProcessTimeoutMs__LEG_HARD_LIMIT_ARGS__ -ScaleFactor __SCALE_FACTOR__ __EXPECTED_SCALE_ARGS__-UsePersistedPlaybackSettings -RequireLookAssist:`$false -Scope none -FrameTelemetry -PreserveExperimentalEnvironment -ExtraEnvironment @($envList)"
if ($RunnerAcceptsVerifiedClipBinding) {
    # BACHELOR-OWNER-CLIP-STAGE-STALL-1 round 1f: the runner's own remaining reads are traced into
    # this job's trace file, and (owner run) it takes the identity verified above instead of re-reading.
    $cmd += " -TracePath $(ConvertTo-PsSingleQuoted $Trace)"
    if (-not [string]::IsNullOrWhiteSpace($VerifiedClipBindingPath)) {
        $cmd += " -VerifiedClipBindingPath $(ConvertTo-PsSingleQuoted $VerifiedClipBindingPath)"
    }
}
if (-not [string]::IsNullOrWhiteSpace($displayPreferArgument)) {
    # UM-DISPLAY-SELECT-AND-LOG-1 round 1c: the runner itself feature-probes the target
    # binary's --help before forwarding -display-prefer to it, so a legacy "before" binary in
    # an A/B is never killed by an unrecognized option.
    $cmd += " -DisplayPrefer $(ConvertTo-PsSingleQuoted $displayPreferArgument)"
}
# CUDA-PLAYBACK-CONTACT-SHEET-1: appended, never baked into the base $cmd string above, so a
# disabled run's $cmd (and therefore this job's emitted text) is byte-identical to before this
# card. Passed through -AdditionalArgs (run-release-gui-smoke.ps1's own generic extra-args
# passthrough) rather than adding new named parameters to that runner -- smallest possible touch
# to a file another concurrent lane (UM-CUDA-BENCH-VENUE-1) also edits.
$contactSheetDir = $null
if ($ContactSheetEnabled) {
    $contactSheetDir = Join-Path $Work 'contact-sheet'
    New-Item -ItemType Directory -Path $contactSheetDir -Force | Out-Null
    # PLAYBACK-CLIP-LENGTH-ENFORCE-2 (owner rule 2026-09-30): ALWAYS seek mode. The app's default
    # playback-mode contact sheet is a second Play of the measured span (a replay) and is refused
    # (REPLAY_REFUSED); the seek capture never plays. Its sidecars record playback_path=false.
    $contactSheetAdditionalArgs = "@('--contact-sheet-dir', $(ConvertTo-PsSingleQuoted $contactSheetDir), '--contact-sheet-frames', '$ContactSheetFrameCount', '--contact-sheet-seek-mode')"
    # CONTACT-SHEET-PLAYBACK-PARITY-1 >>>
    # Supersedes the line above: the app's default capture now grabs the frames DURING the measured
    # Play (in-pass, playback_path=true, no replay; its readback cost is recorded per frame), so the
    # sheet shows what played. A seek sheet (playback_path=false: a seeked frame takes a different
    # render path and can look different) is added only when -ContactSheetPairedSeek asks for it.
    $contactSheetAdditionalArgs = "@('--contact-sheet-dir', $(ConvertTo-PsSingleQuoted $contactSheetDir), '--contact-sheet-frames', '$ContactSheetFrameCount')"
    if ($ContactSheetPairedSeek) {
        $contactSheetSeekDir = Join-Path $Work 'contact-sheet-seek'
        $contactSheetAdditionalArgs = "@('--contact-sheet-dir', $(ConvertTo-PsSingleQuoted $contactSheetDir), '--contact-sheet-frames', '$ContactSheetFrameCount', '--contact-sheet-seek-dir', $(ConvertTo-PsSingleQuoted $contactSheetSeekDir))"
    }
    # CONTACT-SHEET-PLAYBACK-PARITY-1 <<<
    $cmd = "$cmd -AdditionalArgs $contactSheetAdditionalArgs"
}
# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-1/2/3 (sol BLOCKER 2 / fable HARDENING, direction corrected
# HARNESS-3): PresentMon's own TimeInMs=0 origin is its internal trace-session start, which lands
# somewhere between process creation and the instant its trace readiness is observed (UM-PRESENTMON-STOP-2 r2:
# Start-PresentMonCapture waits, bounded, for it and records that instant; before r2 it slept 3 s and checked
# only that the process was alive, which bounded nothing) -- neither endpoint of that interval IS the true origin, so
# the interval is bracketed instead of guessed at as a single instant. $presentMonProc.StartTime
# is the OS's own report of when the child process itself began (available without any extra
# probing); HARNESS-2 anchored windowing on it alone and claimed here that doing so "never
# excludes a row that truly falls inside the playback window" because it can only be at or before
# PresentMon's true trace-session start. That direction argument was inverted (fable, HARNESS-2
# review): an anchor AT OR BEFORE the true origin makes every row's own TimeInMs read SMALLER than
# it would under the true origin, which shifts the window's comparison threshold LATER and CAN
# exclude a genuine front-edge row -- the opposite of what was claimed, and exactly the failure
# direction that would silently under-report a real display rate. Neither endpoint of the bracket
# is asserted exact in either direction any more:
# Get-AttrCudaPresentMonDisplayReport instead windows the rows under BOTH endpoints --
# $presentMonCaptureStartUtc (process creation, or the pre-spawn wall clock below when the OS
# reported none) and $presentMonPostSpawnUtc (Start-PresentMonCapture returning) -- and reports
# counts/rates for both plus how many rows disagree on window membership between them, heading the
# report with whichever endpoint admits more DISPLAYED rows, then presented rows (see .clockBracket on
# $displayReport below). The full bracket (pre-spawn wall clock, the OS-reported process start,
# post-spawn wall clock) and the residual uncertainty it implies are all persisted below, before
# parsing, so a consumer needing a tighter join than this one can see exactly how much slack to
# allow rather than trusting a single unbracketed stamp.

# CUDA-PERF-DISPLAY-WAKE-3 round 1: first of three keep-alive health checkpoints (the second is
# right before the smoke launch below, bracketing the PresentMon spawn gap between them; round 1b
# adds a third, right after PresentMon is waited on, bracketing the measured interval itself --
# see that checkpoint's own comment further down). The
# periodic keep-alive ticks on its own timer with no secure-screensaver check of its own (see
# Start-AttrCudaDisplayWakeKeepAlive's own header) and never throws on a failed nudge (see its
# loop's own try/catch) -- so its health (did it ever start, has a nudge failed, did its
# background pipeline die) is never assumed from "no exception happened" and is instead read
# explicitly, here at the start of the measured interval (PresentMon's own capture window, about
# to begin).
# CUDA-PERF-DISPLAY-WAKE-3 round 1b: -RequireSuccessSoFar only at this FIRST checkpoint -- see
# Get-AttrCudaDisplayWakeKeepAliveHealth's own .PARAMETER doc for why only here.
$keepAliveHealthAtMeasurementStart = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $displayWakeKeepAlive -RequireSuccessSoFar
# VENUE-SESSION-LOCKED-REFUSAL-1 >>>
# r2 (sol blocker 2): a keep-alive tick refused because the console locked mid-leg (or its lock
# state could not be read) is the same owner-only condition as a lock at claim time: the leg ends
# SESSION_LOCKED_OWNER_ONLY with exit 30, never the generic KEEPALIVE_FAILED. .sessionLockReason is
# the keep-alive's own classification; any other keep-alive failure still exits 26 below.
if ($keepAliveHealthAtMeasurementStart.sessionLockReason) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthAtMeasurementStart
    $sessionLockedRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SESSION_LOCKED_OWNER_ONLY'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='start_of_measured_interval'
        sessionLockReason=$keepAliveHealthAtMeasurementStart.sessionLockReason
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $sessionLockedRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SESSION_LOCKED_OWNER_ONLY CHECKPOINT=start_of_measured_interval REASON=$($keepAliveHealthAtMeasurementStart.sessionLockReason) ARTIFACTS=$Pub"
    exit 30
}
# VENUE-SESSION-LOCKED-REFUSAL-1 <<<
if (-not $keepAliveHealthAtMeasurementStart.healthy) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthAtMeasurementStart
    $keepAliveRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='KEEPALIVE_FAILED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='start_of_measured_interval'
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $keepAliveRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=KEEPALIVE_FAILED CHECKPOINT=start_of_measured_interval REASON=$($keepAliveHealthAtMeasurementStart.reason) ARTIFACTS=$Pub"
    exit 26
}
# OWNER-FOOTAGE-NO-HARDLINK-1: the last look before the app can read anything. Every view must still be
# the entry this job built (name identity, one name, reparse-point state) and must still lead to the
# pinned original -- the held handles already refuse a write or replace, this DETECTS anything that
# slipped in earlier. A view that changed ends the run here, before PresentMon and before the smoke
# child, with a typed refusal that names only the part index. A fixture run has no views.
if ($ownerViews.Count -gt 0) {
    try {
        Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews)
    } catch {
        $changedIndex = if ($_.Exception.Message -match '\bpart (\d+)\b') { [int]$Matches[1] } else { -1 }
        $viewChanged = [ordered]@{
            schema='playback-attr-3-cuda-venue.v1'; result='OWNER_FOOTAGE_VIEW_CHANGED'
            fixtureRehearsal=$FixtureRehearsal
            displayWake=$displayWake
            partIndex=$changedIndex
            sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
        }
        Save-Json $viewChanged (Join-Path $Pub 'summary.json')
        Write-Output "RESULT=OWNER_FOOTAGE_VIEW_CHANGED PART=$changedIndex ARTIFACTS=$Pub"
        exit 24
    }
}
$PresentMonSessionName = Get-PresentMonSessionName $JobId
$presentMonPreSpawnUtc = (Get-Date).ToUniversalTime()
# PRESENTMON-HARNESS-ROBUSTNESS-1: Start-PresentMonCapture throws -- a pre-existing output file,
# or a PresentMon process that exited nonzero within its own 3s startup check (rc=6 is ETW access
# denied) -- and this call site sat inside the outer try/finally with NO catch of its own, so
# either throw would terminate the whole job with a raw PowerShell error and publish nothing, one
# step before the smoke run (and therefore any app-side measurement) had even started. Typed the
# same way every other PresentMon failure already is: PRESENTMON_UNAVAILABLE, exit 23.
$presentMonSpawnError = $null
# UM-PRESENTMON-STOP-2 r2: Start-PresentMonCapture records its trace-readiness observation here (see below).
$presentMonTraceReadiness = [ordered]@{ verified = $false; readyUtc = $null; waitedMs = $null; timeoutSeconds = $null; reason = 'Start-PresentMonCapture did not record a readiness observation' }
# DVE-PRESENTMON-EVIDENCE-1 item 1: Start-PresentMonCapture notes here (index assignment only) that it saw the CSV while waiting for readiness.
$presentMonStreams = [ordered]@{ csvSeenDuringReadiness = $false }
# UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
# UM-PRESENTMON-ORPHAN-SWEEP-1 item 1: Start-PresentMonCapture records its pre-spawn orphan sweep here (index assignment only); the table is also what enables the sweep.
$presentMonOrphanSweep = [ordered]@{ ran = $false; skippedReason = 'Start-PresentMonCapture did not record a sweep' }
# UM-SWEEP-LOGMAN-BOUND-1: the logman executable the sweep's wrappers run ('' = the system's logman.exe, bounded by a deadline); the venue leaves it empty, a test points it at a stub.
$presentMonLogmanPath = ''
$presentMonLogmanTimeoutSeconds = 15
$presentMonOwnPhaseBudgetSeconds = 30
# UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
Write-JobTrace "step presentmon-spawn start session=$PresentMonSessionName"
try {
    $presentMonProc = Start-PresentMonCapture $presentMonPath
} catch {
    $presentMonSpawnError = $_.Exception.Message
}
Write-JobTrace 'step presentmon-spawn done'
if ($null -ne $presentMonSpawnError) {
    # DVE-PRESENTMON-EVIDENCE-1 item 1: a PresentMon that exited at startup (rc=6, ETW access denied) said why on its own streams.
    $presentMonSpawnEvidence = Publish-AttrCudaPresentMonCaptureEvidence -CsvPath $presentMonPath -CsvSeenDuringReadiness ([bool]$presentMonStreams['csvSeenDuringReadiness']) -StdoutPath $presentMonStdoutPath -StderrPath $presentMonStderrPath -PubRoot $Pub
    $displayFailure = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='PRESENTMON_UNAVAILABLE'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        reason="PresentMon failed to start: $presentMonSpawnError"
        presentMonStatus='unavailable'
        presentMonStreams=$presentMonSpawnEvidence.streams
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        presentMonOrphanSweep=$presentMonOrphanSweep
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
        chains=@()
        display=$displayBlock
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $displayFailure (Join-Path $Pub 'summary.json')
    # PRESENTMON-HARNESS-ROBUSTNESS-2 (fable note): the raw exception message could itself contain
    # a '"', which would garble a naive parser reading this stdout line's quoted REASON="..." field.
    Write-Output "RESULT=PRESENTMON_UNAVAILABLE REASON=`"PresentMon failed to start: $(ConvertTo-AttrCudaResultLineSafeText $presentMonSpawnError)`" $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 23
}
$presentMonPostSpawnUtc = (Get-Date).ToUniversalTime()
# UM-PRESENTMON-STOP-2 r2 (sol blocker): the bracket's LATE end is the instant PresentMon's trace readiness was
# OBSERVED (Start-PresentMonCapture, Test-PresentMonTraceReady), which is after its TimeInMs origin was set --
# not the instant Start-PresentMonCapture returned after a liveness check, which the origin could still follow.
# The app is launched below, after it. When readiness was not observed the late end stays the return instant
# (it bounds nothing) and $presentMonTraceReadyVerified is false: a stop this job caused can then only read
# degraded (the job-stop readiness arm in the presentMonStatus block).
$presentMonTraceReadyVerified = [bool]$presentMonTraceReadiness['verified'] -and ($null -ne $presentMonTraceReadiness['readyUtc'])
if ($presentMonTraceReadyVerified) {
    $presentMonPostSpawnUtc = $presentMonTraceReadiness['readyUtc']
}
Write-JobTrace "step presentmon-trace-ready verified=$presentMonTraceReadyVerified waitedMs=$($presentMonTraceReadiness['waitedMs']) reason=$($presentMonTraceReadiness['reason'])"
$presentMonProcessStartUtc = $null
try { $presentMonProcessStartUtc = $presentMonProc.StartTime.ToUniversalTime() } catch { $presentMonProcessStartUtc = $null }
$presentMonCaptureStartUtc = if ($null -ne $presentMonProcessStartUtc) { $presentMonProcessStartUtc } else { $presentMonPreSpawnUtc }
$presentMonCaptureStartUncertaintyMs = ($presentMonPostSpawnUtc - $presentMonCaptureStartUtc).TotalMilliseconds
# ATTR3-SMOKE-RUNNER-DEPS-1 (sol, PR #144 major 3): the smoke-failure ordering fix only covered a
# NORMAL child return -- a terminating exception while starting or running the nested pwsh (the
# executable missing, launch redirection throwing under ErrorActionPreference Stop) used to skip
# $smokeRc and the whole SMOKE_RUN_FAILED branch below, bypassing PresentMon cleanup entirely.
# Caught here instead, so every path -- normal failure, normal success, or a launch exception --
# reaches the same Stop-PresentMonCapture call before this job decides anything else.

# CUDA-PERF-DISPLAY-WAKE-3 round 1: second keep-alive health checkpoint -- see the first one's own
# comment above, right before Start-PresentMonCapture. This one brackets the PresentMon spawn gap:
# a keep-alive that failed only after PresentMon started must still stop the leg before MLVApp
# ever launches, rather than being discovered only after a full measured run. PresentMon is
# already running at this point, so it is stopped (never left orphaned) before this exits, the
# same way SMOKE_RUN_FAILED already does below.
$keepAliveHealthBeforeSmokeLaunch = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $displayWakeKeepAlive
# VENUE-SESSION-LOCKED-REFUSAL-1 >>>
# r2 (sol blocker 2): a lock refusal is owner-only here too; PresentMon is already running, so it
# is stopped first, exactly as the KEEPALIVE_FAILED branch below does.
if ($keepAliveHealthBeforeSmokeLaunch.sessionLockReason) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthBeforeSmokeLaunch
    $presentMonStopOnSessionLocked = Stop-PresentMonCapture -Proc $presentMonProc -SessionName $PresentMonSessionName
    Write-JobTrace "step presentmon-stop site=session-locked confirmedExited=$($presentMonStopOnSessionLocked.confirmedExited) postKillTerminate=$(Format-PresentMonSessionTerminateText $presentMonStopOnSessionLocked.postKillSessionTerminate)"
    $sessionLockedRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SESSION_LOCKED_OWNER_ONLY'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='before_smoke_launch'
        sessionLockReason=$keepAliveHealthBeforeSmokeLaunch.sessionLockReason
        presentMonConfirmedExited=$presentMonStopOnSessionLocked.confirmedExited
        presentMonKillError=$presentMonStopOnSessionLocked.killError
        presentMonWaitError=$presentMonStopOnSessionLocked.waitError
        presentMonPostKillSessionTerminate=$presentMonStopOnSessionLocked.postKillSessionTerminate
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $sessionLockedRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SESSION_LOCKED_OWNER_ONLY CHECKPOINT=before_smoke_launch REASON=$($keepAliveHealthBeforeSmokeLaunch.sessionLockReason) ARTIFACTS=$Pub"
    exit 30
}
# VENUE-SESSION-LOCKED-REFUSAL-1 <<<
if (-not $keepAliveHealthBeforeSmokeLaunch.healthy) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthBeforeSmokeLaunch
    $presentMonStopOnKeepAliveFailure = Stop-PresentMonCapture -Proc $presentMonProc -SessionName $PresentMonSessionName
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    Write-JobTrace "step presentmon-stop site=keepalive confirmedExited=$($presentMonStopOnKeepAliveFailure.confirmedExited) postKillTerminate=$(Format-PresentMonSessionTerminateText $presentMonStopOnKeepAliveFailure.postKillSessionTerminate)"
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    $keepAliveRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='KEEPALIVE_FAILED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='before_smoke_launch'
        presentMonConfirmedExited=$presentMonStopOnKeepAliveFailure.confirmedExited
        presentMonKillError=$presentMonStopOnKeepAliveFailure.killError
        presentMonWaitError=$presentMonStopOnKeepAliveFailure.waitError
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        presentMonPostKillSessionTerminate=$presentMonStopOnKeepAliveFailure.postKillSessionTerminate
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $keepAliveRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=KEEPALIVE_FAILED CHECKPOINT=before_smoke_launch REASON=$($keepAliveHealthBeforeSmokeLaunch.reason) ARTIFACTS=$Pub"
    exit 26
}
$smokeRc = $null
$smokeLaunchException = $null
# DISPLAY-SMOKE-FAILED-LOG-PRESERVE-1: the launch instant bounds which run-log directory and lines
# Find-AttrCudaFailedSmokeDisplayLog may consider if this run fails before writing result.json.
$smokeLaunchedAtUtc = (Get-Date).ToUniversalTime()
Write-JobTrace 'step smoke-launch start (app launch + load + playback)'
try {
    & "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $cmd 1> (Join-Path $legOut 'smoke-stdout.txt') 2> (Join-Path $legOut 'smoke-stderr.txt')
    $smokeRc = $LASTEXITCODE
} catch {
    $smokeLaunchException = $_
}
Write-JobTrace "step smoke-launch done rc=$smokeRc"

# ATTR3-SMOKE-RUNNER-DEPS-1 (D, round 1 BLOCKER): the smoke run's own outcome is checked BEFORE
# PresentMon is waited on. The previous order waited up to 35s for PresentMon to exit even when
# the smoke run itself never launched the app (the round-1 failure: the runner died at its own
# dot-source line before MLVApp.exe ever started) -- PresentMon then timed out waiting for a
# process that was never going to appear, and PRESENTMON_TIMEOUT was true but not the cause.
# PresentMon is stopped (never waited out) the moment the smoke run is known to have failed;
# PRESENTMON_TIMEOUT is reserved for the one case it actually means: the smoke run succeeded and
# PresentMon still would not exit.
if ($null -ne $smokeLaunchException -or $smokeRc -ne 0 -or -not (Test-Path -LiteralPath $resultPath)) {
    $presentMonStop = Stop-PresentMonCapture -Proc $presentMonProc -SessionName $PresentMonSessionName
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    Write-JobTrace "step presentmon-stop site=smoke-run-failed confirmedExited=$($presentMonStop.confirmedExited) postKillTerminate=$(Format-PresentMonSessionTerminateText $presentMonStop.postKillSessionTerminate)"
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    $smokeStderrPath = Join-Path $legOut 'smoke-stderr.txt'
    $smokeStderrTail = ''
    if (Test-Path -LiteralPath $smokeStderrPath) {
        $smokeStderrLines = @(Get-Content -LiteralPath $smokeStderrPath -Tail 40)
        $smokeStderrTail = ($smokeStderrLines -join "`r`n")
    }
    $MaxSmokeStderrTailChars = 4000
    if ($smokeStderrTail.Length -gt $MaxSmokeStderrTailChars) {
        $smokeStderrTail = $smokeStderrTail.Substring($smokeStderrTail.Length - $MaxSmokeStderrTailChars)
    }
    # Capped the same way as the stderr tail above: an exception TYPE name is normally short, but
    # this is untrusted-shaped data (a .NET type name from whatever failed to launch) and gets the
    # same defensive cap before it is written into an artifact.
    # CategoryInfo.Reason (never .Exception.GetType()): PowerShell's own ErrorRecord machinery
    # already stamps the short exception type name there when an ErrorRecord is built from a
    # thrown exception, so the type name is read as a plain property instead of an instance
    # method call -- the attr3_publish_write_scan.ps1 R4 lint does not allowlist .GetType().
    $MaxSmokeLaunchExceptionChars = 500
    $smokeLaunchExceptionType = $null
    $smokeLaunchExceptionMessage = $null
    if ($null -ne $smokeLaunchException) {
        $smokeLaunchExceptionType = [string]$smokeLaunchException.CategoryInfo.Reason
        if ($smokeLaunchExceptionType.Length -gt $MaxSmokeLaunchExceptionChars) {
            $smokeLaunchExceptionType = $smokeLaunchExceptionType.Substring(0, $MaxSmokeLaunchExceptionChars)
        }
        $smokeLaunchExceptionMessage = [string]$smokeLaunchException.Exception.Message
        if ($smokeLaunchExceptionMessage.Length -gt $MaxSmokeLaunchExceptionChars) {
            $smokeLaunchExceptionMessage = $smokeLaunchExceptionMessage.Substring(0, $MaxSmokeLaunchExceptionChars)
        }
    }
    # DISPLAY-SMOKE-FAILED-LOG-PRESERVE-1 (origin PR #191): $displayBlock here is the PRE-smoke block
    # (phase=pre-smoke, measured=false). If the failed run DID leave the app's display log -- the
    # runner writes it before result.json -- parse it with the same shared parser and publish the
    # post-smoke/measured block instead. Not located unambiguously => the pre-smoke block stays,
    # never a guess; displayLogRecovery says which and why.
    $failedSmokeDisplayLog = Find-AttrCudaFailedSmokeDisplayLog -LegOut $legOut -LaunchedAtUtc $smokeLaunchedAtUtc
    if ($failedSmokeDisplayLog.found) {
        $displayBlock = Build-AttrCudaDisplayBlock -WindowsInventory $windowsDisplayInventory `
            -Venue $measurementVenue -ExpectedWidth $expectedDisplayWidth -ExpectedHeight $expectedDisplayHeight `
            -AppSelection $failedSmokeDisplayLog.selection -PreferredResolution $displayPreferResolution
    }
    # PLAYBACK-CLIP-LENGTH-ENFORCE-2: the TYPED reason a clip-length / loop / replay gate refused (or
    # invalidated) the run, as its own summary field -- not only a substring of the stderr tail. Exit codes:
    # 41 CLIP_TOO_SHORT / PLAY_WINDOW_TOO_SHORT, 42 CLIP_LENGTH_UNKNOWN, 43 INVALID_LOOPED, 44
    # PASS_THROUGH_REFUSED, 14 the app's own play gate (CLIP_TOO_SHORT or REPLAY_REFUSED); NONE otherwise.
    $smokeRefusalReason = 'NONE'
    if (@(14, 41, 42, 43, 44) -contains [int]$smokeRc) {
        $smokeRefusalReason = if ($smokeStderrTail -match '(PLAY_WINDOW_TOO_SHORT|PLAY_DURATION_TOO_SHORT|PLAY_PACE_TOO_SLOW|CLIP_TOO_SHORT|CLIP_LENGTH_UNKNOWN|INVALID_SOURCE_FRAMES|INVALID_LOOPED|SOURCE_FRAMES_SHORT|PLAY_SAFETY_TIMEOUT|REPLAY_REFUSED|PASS_THROUGH_REFUSED)') { $Matches[1] }
                                else { "EXIT_$([int]$smokeRc)" }
    }
    # DVE-LEG-TERMINALS-1 >>> (the only text this card adds to the default job; test_dual_venue_evidence strips these regions to prove the rest is byte-identical to master's)
    # DVE-LEG-TERMINALS-1 item 3: a failed smoke run used to publish only the typed tail above (40 lines / 4000 chars of stderr) -- Ultra-Magnus attempt 2
    # failed with an EMPTY tail and published no result.json and no run log, so nothing said why. The runner's full stdout and stderr, the launcher's result.json (its
    # validation block lists every failed check) and the run log are published now; each copy is its own try so one that cannot be published never costs another one or the
    # summary below, and smokeEvidence says exactly which pieces exist and why one does not.
    $smokeStderrPublished = $false; $smokeStderrBytes = $null; $smokeStdoutPublished = $false; $smokeStdoutBytes = $null
    $smokeResultJsonPublished = $false; $smokeRunLogPublished = $false; $smokeRunLogSource = 'none'; $smokeRunLogReason = $null
    $smokeStdoutPath = Join-Path $legOut 'smoke-stdout.txt'
    try {
        if (Test-Path -LiteralPath $smokeStderrPath -PathType Leaf) {
            [void](Publish-AttrCudaFileCopy -Source $smokeStderrPath -Destination (Join-Path $Pub 'smoke-stderr.txt'))
            $smokeStderrPublished = $true
            $smokeStderrBytes = [int64](Get-ChildItem -LiteralPath $smokeStderrPath -File).Length
        }
    } catch { }
    try {
        if (Test-Path -LiteralPath $smokeStdoutPath -PathType Leaf) {
            [void](Publish-AttrCudaFileCopy -Source $smokeStdoutPath -Destination (Join-Path $Pub 'smoke-stdout.txt'))
            $smokeStdoutPublished = $true
            $smokeStdoutBytes = [int64](Get-ChildItem -LiteralPath $smokeStdoutPath -File).Length
        }
    } catch { }
    try {
        if (Test-Path -LiteralPath $resultPath -PathType Leaf) {
            [void](Publish-AttrCudaFileCopy -Source $resultPath -Destination (Join-Path $Pub 'result.json'))
            $smokeResultJsonPublished = $true
            try {
                $failedRunLog = Resolve-AttrCudaSmokeRunLog -ResultJsonPath $resultPath -ContainingRoot $Work
                [void](New-AttrCudaDirectory -Path (Join-Path $Pub 'logs'))
                [void](Publish-AttrCudaFileCopy -Source $failedRunLog.path -Destination (Join-Path $Pub 'logs\smoke-run.log'))
                $smokeRunLogPublished = $true
                $smokeRunLogSource = $failedRunLog.source
            } catch {
                $smokeRunLogReason = ConvertTo-AttrCudaResultLineSafeText $_.Exception.Message
            }
        } else {
            $smokeRunLogReason = 'the smoke run wrote no result.json, so no run-log snapshot was bound'
        }
    } catch {
        $smokeRunLogReason = ConvertTo-AttrCudaResultLineSafeText ('publishing the failed smoke run''s result.json stopped: ' + $_.Exception.Message)
    }
    try {
        if (-not $smokeRunLogPublished -and $failedSmokeDisplayLog.found) {
            # the located app log is NOT the bound snapshot, so it never takes the smoke-run.log name
            [void](New-AttrCudaDirectory -Path (Join-Path $Pub 'logs'))
            [void](Publish-AttrCudaFileCopy -Source $failedSmokeDisplayLog.logPath -Destination (Join-Path $Pub 'logs\smoke-failed-app.log'))
            $smokeRunLogPublished = $true
            $smokeRunLogSource = 'failed-run app log (display recovery)'
        }
    } catch {
        $smokeRunLogReason = ConvertTo-AttrCudaResultLineSafeText ('publishing the failed smoke run''s app log stopped: ' + $_.Exception.Message)
    }
    # DVE-LEG-TERMINALS-1 <<<
    $smokeFailure = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SMOKE_RUN_FAILED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        smokeExitCode=$smokeRc; smokeResultPresent=(Test-Path -LiteralPath $resultPath)
        smokeRefusalReason=$smokeRefusalReason
        smokeStderrTail=$smokeStderrTail
        smokeLaunchExceptionType=$smokeLaunchExceptionType
        smokeLaunchExceptionMessage=$smokeLaunchExceptionMessage
        presentMonConfirmedExited=$presentMonStop.confirmedExited
        presentMonKillError=$presentMonStop.killError
        presentMonWaitError=$presentMonStop.waitError
        display=$displayBlock
        displayLogRecovery=[ordered]@{ found=$failedSmokeDisplayLog.found; logPath=$failedSmokeDisplayLog.logPath; reason=$failedSmokeDisplayLog.reason }
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        presentMonPostKillSessionTerminate=$presentMonStop.postKillSessionTerminate
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
        # DVE-LEG-TERMINALS-1 >>>
        smokeEvidence=[ordered]@{
            stderrPublished = $smokeStderrPublished; stderrBytes = $smokeStderrBytes; stdoutPublished = $smokeStdoutPublished; stdoutBytes = $smokeStdoutBytes
            resultJsonPublished = $smokeResultJsonPublished; runLogPublished = $smokeRunLogPublished; runLogSource = $smokeRunLogSource; runLogReason = $smokeRunLogReason
        }
        # DVE-LEG-TERMINALS-1 <<<
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $smokeFailure (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SMOKE_RUN_FAILED EXIT=$smokeRc EXCEPTION=$smokeLaunchExceptionType PRESENTMON_EXITED=$($presentMonStop.confirmedExited) ARTIFACTS=$Pub"
    exit 18
}

# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-2 (sol BLOCKER 1 / fable HARDENING): the smoke run's own
# result and log are read and published BEFORE PresentMon is ever waited on, so a PresentMon that
# hangs past its wait timeout or exits nonzero can no longer destroy a passed smoke run's
# evidence -- only a PresentMon PARSING failure was covered before this round; a WAIT failure
# was not.
$rawResult = [IO.File]::ReadAllText($resultPath)
$resultJson = $rawResult | ConvertFrom-Json -Depth 100
if ($rawResult -notmatch [regex]::Escape($SourceCommit)) { throw "result does not report pinned source commit $SourceCommit" }

# THE LOG COMES FROM THE RESULT, NOT FROM A GLOB (sol, PR #133 r2). The previous
# `out\diagnostic\logs\mlvapp-*.log` search could never match: run-release-gui-smoke.ps1 writes
# into a GUID-nonced `logs-<stem>-<nonce>` directory and publishes the authoritative per-run
# snapshot separately --
#
#     $runNonce = [Guid]::NewGuid().ToString("N")
#     $logRoot = Join-Path $outputDir ("logs-{0}-{1}" -f $outputStem, $runNonce)
#     # Preserve the exact lines consumed by this result in a per-run immutable
#     # snapshot.  The aggregate rotating app log is allowed to grow later and is
#     # therefore diagnostic only; comparison authority comes from this snapshot.
#     $runLogSnapshotPath = "$outputPath.run.log"
#     log = [pscustomobject]@{ path = $runLogSnapshotPath; aggregateSourcePath = ... }
#     evidence = [pscustomobject]@{ runNonce = $runNonce; runLogSnapshot = $runLogSnapshotBinding }
#
# so the job threw "MLVApp log missing" before it could ever reach the eligibility gate below.
# Resolve-AttrCudaSmokeRunLog reads log.path, requires it to sit inside this job's own work tree
# and to hash to evidence.runLogSnapshot.sha256, and fails closed at exit 16 otherwise -- absent
# evidence is never treated as passing evidence.
try {
    $runLog = Resolve-AttrCudaSmokeRunLog -ResultJsonPath $resultPath -ContainingRoot $Work
} catch {
    # PresentMon has not been waited on yet at this point (that now happens further down, after
    # smoke evidence publishes) -- stopped here exactly like the SMOKE_RUN_FAILED branch above,
    # never left to run out its own --timed budget for a run this job is about to fail anyway.
    $presentMonStop = Stop-PresentMonCapture -Proc $presentMonProc -SessionName $PresentMonSessionName
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    Write-JobTrace "step presentmon-stop site=smoke-log-unavailable confirmedExited=$($presentMonStop.confirmedExited) postKillTerminate=$(Format-PresentMonSessionTerminateText $presentMonStop.postKillSessionTerminate)"
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    $unavailable = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SMOKE_LOG_UNAVAILABLE'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        message=$_.Exception.Message; smokeExitCode=$smokeRc; resultJson=$resultPath
        presentMonConfirmedExited=$presentMonStop.confirmedExited
        presentMonKillError=$presentMonStop.killError
        presentMonWaitError=$presentMonStop.waitError
        display=$displayBlock
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        presentMonPostKillSessionTerminate=$presentMonStop.postKillSessionTerminate
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $unavailable (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SMOKE_LOG_UNAVAILABLE MESSAGE=`"$($_.Exception.Message)`" ARTIFACTS=$Pub"
    exit 16
}
$logPath = $runLog.path
$rawLog = [IO.File]::ReadAllText($logPath)
$measuredSmokeSessionId = Get-MeasuredSmokeSessionId $rawLog
# UM-DISPLAY-SELECT-AND-LOG-1 item 2b: the app's own gui_smoke.display_screen/display_target/
# window_placement lines are only ever knowable once the smoke log itself is in hand -- recomputed
# here, once, and reused for every summary.json/evidence-manifest/RESULT line from this point
# to the end of the leg (item 2c/2d). A parse failure (missing line, unexpected shape) is the
# function's own third state -- 'unknown' with a reason -- never folded into "not degraded".
$appDisplaySelection = Get-AttrCudaGuiSmokeDisplaySelection -LogText $rawLog
$displayBlock = Build-AttrCudaDisplayBlock -WindowsInventory $windowsDisplayInventory `
    -Venue $measurementVenue -ExpectedWidth $expectedDisplayWidth -ExpectedHeight $expectedDisplayHeight `
    -AppSelection $appDisplaySelection -PreferredResolution $displayPreferResolution
$rows = Get-FrameRows $rawLog $measuredSmokeSessionId -AllowFewRows:($TelemetryArm -eq 'LIGHT')
$rows | Export-Csv -LiteralPath (Join-Path $legOut 'probe-timeline.csv') -NoTypeInformation
# CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: an EARLY, separately-named read (before the
# PresentMon display-report gate below) purely for the DISPLAY_ASLEEP override -- the
# sufficiency-arm status block further down (PRESENTMON-HARNESS-ROBUSTNESS-2's status_source,
# an isolated, self-contained slice the test suite executes verbatim) still computes its own
# $appSwapTelemetry at its original call site, unchanged, so that slice keeps working with no
# variables assumed set before it.
$earlyAppSwapTelemetry = Get-AttrCudaAppSwapTelemetry -LogText $rawLog

# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-1/2: publish the smoke artifacts BEFORE any PresentMon
# parsing, AND before PresentMon is even waited on. They are already known-good the moment the
# run log and frame rows are resolved -- a PresentMon post-step failure (a hang past the wait
# timeout, a nonzero exit, a missing csv, zero displayed samples in the playback window) must
# never destroy evidence that a smoke run already passed. Previously these were only published at
# the very end of a fully successful run, interleaved with the PresentMon wait and parse
# themselves, so an uncaught failure in either (the old unguarded Wait throw; Import-Csv on a
# missing file; the old unguarded "no positive samples" throw) left nothing published at all --
# exactly the 3-of-8 baseline failure this closes.
[void](Publish-AttrCudaFileCopy -Source $resultPath -Destination (Join-Path $Pub 'result.json'))
[void](Publish-AttrCudaFileCopy -Source (Join-Path $legOut 'smoke-stdout.txt') -Destination (Join-Path $Pub 'smoke-stdout.txt'))
[void](Publish-AttrCudaFileCopy -Source (Join-Path $legOut 'smoke-stderr.txt') -Destination (Join-Path $Pub 'smoke-stderr.txt'))
[void](Publish-AttrCudaFileCopy -Source (Join-Path $legOut 'probe-timeline.csv') -Destination (Join-Path $Pub 'probe-timeline.csv'))
[void](New-AttrCudaDirectory -Path (Join-Path $Pub 'logs'))
[void](Publish-AttrCudaFileCopy -Source $logPath -Destination (Join-Path $Pub 'logs\smoke-run.log'))

# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-2 (sol BLOCKER 1 / fable HARDENING): PresentMon is waited on
# only now, AFTER every smoke artifact above is already on disk. A wait failure -- a hang past
# TimeoutSeconds or a nonzero exit code -- is now a typed PRESENTMON_UNAVAILABLE terminal (the
# same outcome and exit code Get-AttrCudaPresentMonDisplayReport already returns for a PresentMon
# that fails during parsing), never an uncaught throw that would have destroyed everything just
# published. Wait-PresentMonCapture still throws PRESENTMON_TIMEOUT internally when PresentMon
# survives even the kill fallback -- only this call site's handling of that throw changed.
# UM-PRESENTMON-STOP-1: the capture is stopped HERE by the job (named-session terminate, kill only as
# the fallback), because the smoke run has already confirmed the app exited.
$presentMonWaitError = $null
$presentMonCleanStop = $null
$presentMonTailTrim = $null
$presentMonRawCsvPath = $presentMonPath
Write-JobTrace 'step presentmon-stop start'
try {
    $presentMonDoneResult = Wait-PresentMonCapture $presentMonProc -SessionName $PresentMonSessionName
    $presentMonCleanStop = $presentMonDoneResult
    # UM-PRESENTMON-STOP-1: a nonzero exit is a failed capture only when PresentMon ended on its own
    # (timed ceiling or process exit); an exit this job caused -- the named session terminated by a
    # SUCCESSFUL helper, or the kill fallback -- is the end of the capture. A failed terminate helper
    # followed by an exit is NOT job-caused (stopMethod exited_after_failed_terminate), so a crash there
    # is still a failed capture. After a job-caused stop the capture must also PROVE it covers the
    # measured playback window (job-stop sufficiency arms in the presentMonStatus block below).
    $presentMonStoppedByJob = [bool]$presentMonDoneResult.stopCausedByJob
    if ($presentMonDoneResult.status -ne 'done' -or (-not $presentMonStoppedByJob -and [int]$presentMonDoneResult.exitCode -ne 0)) {
        throw "PresentMon capture invalid status=$($presentMonDoneResult.status) rc=$($presentMonDoneResult.exitCode)"
    }
    # The CSV is final once PresentMon has exited: a cut-off last row is dropped before it is published
    # or parsed. The raw capture is published as presentmon.raw.csv; presentmon.csv is the repaired copy.
    if (Test-Path -LiteralPath $presentMonPath -PathType Leaf) {
        $presentMonTailTrim = Repair-PresentMonCsvTail $presentMonPath
        if ($presentMonTailTrim.trimmed) {
            [void](Publish-AttrCudaFileCopy -Source $presentMonPath -Destination (Join-Path $Pub 'presentmon.raw.csv'))
            $presentMonPath = $presentMonTailTrim.repairedPath
        }
    }
} catch {
    $presentMonWaitError = $_.Exception.Message
}
Write-JobTrace "step presentmon-stop done method=$($presentMonCleanStop.stopMethod) exitedBeforeStop=$($presentMonCleanStop.exitedBeforeStop) exitCode=$($presentMonCleanStop.exitCode) terminateExitCode=$($presentMonCleanStop.terminateExitCode) killUsed=$($presentMonCleanStop.killUsed) terminateSucceeded=$($presentMonCleanStop.terminateSucceeded) stopCausedByJob=$($presentMonCleanStop.stopCausedByJob) csvTailTrimmed=$($presentMonTailTrim.trimmed) unterminatedTail=$($presentMonTailTrim.unterminatedTail) error=$presentMonWaitError"
# DVE-PRESENTMON-EVIDENCE-1 item 1: however the stop ended (a clean stop with no CSV -- Ultra-Magnus, 2026-10-03 -- included), PresentMon's own stdout and stderr
# are published (bounded) and the CSV's existence is recorded: a failure that says nothing is the failure this closes. Raw capture path: never the repaired copy.
$presentMonCaptureEvidence = Publish-AttrCudaPresentMonCaptureEvidence -CsvPath $presentMonRawCsvPath -CsvSeenDuringReadiness ([bool]$presentMonStreams['csvSeenDuringReadiness']) -StdoutPath $presentMonStdoutPath -StderrPath $presentMonStderrPath -PubRoot $Pub
Write-JobTrace "step presentmon-capture-evidence csvEverExisted=$($presentMonCaptureEvidence.csvEverExisted) csvSizeAtStop=$($presentMonCaptureEvidence.csvSizeAtStop) stdoutBytes=$($presentMonCaptureEvidence.streams.stdout.bytes) stderrBytes=$($presentMonCaptureEvidence.streams.stderr.bytes)"
# UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
# UM-PRESENTMON-ORPHAN-SWEEP-1 item 3: a capture whose stderr reports lost trace events (Ultra-Magnus, 2026-10-03: 15-17k per 12 s, no CSV) is a typed fact here, not an unexplained
# "output does not exist": it goes into presentmon-capture.json and into the PresentMon reason of the failure terminals below.
$presentMonEventsLost = Get-AttrCudaPresentMonEventsLost -StderrPath $presentMonStderrPath
Write-JobTrace "step presentmon-events-lost detected=$($presentMonEventsLost.detected) messages=$($presentMonEventsLost.messages) maxReported=$($presentMonEventsLost.maxReported)"
# UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
if ($null -ne $presentMonWaitError) {
    # CUDA-PERF-DISPLAY-IDENTITY-HARNESS-3 (fable HARDENING): a wait failure used to publish
    # neither the partial presentmon.csv (stable here -- Wait-PresentMonCapture kills the process
    # before throwing) nor the capture-start bracket sidecar, leaving an operator diagnosing a
    # PresentMon hang with strictly less evidence than a parse failure below already leaves. Both
    # are published here too, before the typed terminal, mirroring the parse-failure path exactly.
    if (Test-Path -LiteralPath $presentMonPath -PathType Leaf) {
        [void](Publish-AttrCudaFileCopy -Source $presentMonPath -Destination (Join-Path $Pub 'presentmon.csv'))
    }
    Save-Json ([ordered]@{
        schema='playback-attr-3-cuda-presentmon-capture.v2'
        captureStartUtc=$presentMonCaptureStartUtc.ToString('o')
        preSpawnUtc=$presentMonPreSpawnUtc.ToString('o')
        postSpawnUtc=$presentMonPostSpawnUtc.ToString('o')
        processStartUtc=$(if ($null -ne $presentMonProcessStartUtc) { $presentMonProcessStartUtc.ToString('o') } else { $null })
        captureStartUncertaintyMs=$presentMonCaptureStartUncertaintyMs
        traceReadyVerified=$presentMonTraceReadyVerified
        traceReadiness=$presentMonTraceReadiness
        stop=$presentMonCleanStop
        csvTailTrim=$presentMonTailTrim
        csvEverExisted=$presentMonCaptureEvidence.csvEverExisted
        csvSizeAtStop=$presentMonCaptureEvidence.csvSizeAtStop
        streams=$presentMonCaptureEvidence.streams
        # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
        eventsLost=$presentMonEventsLost
        orphanSweep=$presentMonOrphanSweep
        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    }) (Join-Path $Pub 'presentmon-capture.json')
    # DVE-LEG-TERMINALS-1 >>> (the only text this card adds to the default job; test_dual_venue_evidence strips these regions to prove the rest is byte-identical to master's)
    # DVE-LEG-TERMINALS-1 item 1 (hardening DVE-PRESENTMON-WAIT-FAILURE-UNRECEIPTABLE-1): the smoke run's own gpu summary is already in the run log
    # published above, so this terminal carries the same counters every other failure terminal does (gpuSummary, and the gpuFramesTotal the display-report
    # branch sums below). Without them a receipt could not derive which backend ran, and the runner wrote NO receipt for a leg that had played (Ultra-Magnus,
    # 2026-10-02: 478 gpu frames, no cpu fallback, the runner exited 2 with DVE_RECEIPT_WRITE_FAILED). Counters that are genuinely unavailable (no gpu_summary line for the
    # measured session) stay null here -- never a throw that would publish nothing -- and the runner maps a counter-less terminal to a typed no-signal receipt.
    $waitFailureGpuSummary = $null
    $waitFailureGpuFramesTotal = $null
    try {
        $waitFailureGpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId
        $waitFailureGpuFramesTotal = $waitFailureGpuSummary.gpuReconReadbackFrames + $waitFailureGpuSummary.gpuTextureReadbackFrames + $waitFailureGpuSummary.gpuTextureNoReadbackFrames
    } catch {
        $waitFailureGpuSummary = $null
        $waitFailureGpuFramesTotal = $null
    }
    # DVE-LEG-TERMINALS-1 item 4: the app's contact-sheet capture is a SEEK pass inside the smoke child, run after the measured session's own summary line
    # (--contact-sheet-seek-mode: it never plays), and PresentMon is only waited on once that child has returned -- so a wait failure leaves the captured
    # frames in $contactSheetDir and nothing to re-run. They are published here (this branch never did, so the leg had no frame at all). Nothing measured can
    # change: this runs after the smoke child, after the run log and the counters above are read, and writes only under contact-sheet\. The sheet itself is not
    # composed here (its labels need the eligibility verdict, which this branch exits before); the marker below says so and makes the runner keep the frames.
    # (its own try: a frame that cannot be published must never cost the typed summary below)
    # DVE-WAIT-FAILURE-FRAMES-BACKEND-GATE-1: the frames are published only when the run's OWN counters say they are the leg's backend's frames -- a cuda leg
    # needs gpu frames and no cpu frame (master keeps no frame for CPU_FALLBACK_DETECTED, and none for an all-cpu run here); the cpu variant swaps in its inverse.
    # Counters that are unavailable do not contradict the leg (the receipt is then a typed INVALID, never a labelled PASS/FAIL).
    $waitFailureCountersContradictLeg = $false
    if ($null -ne $waitFailureGpuSummary -and $null -ne $waitFailureGpuFramesTotal) {
        $waitFailureCountersContradictLeg = -not ($waitFailureGpuFramesTotal -gt 0 -and [int64]$waitFailureGpuSummary.cpuFrames -le 0)
    }
    try {
        if (-not $waitFailureCountersContradictLeg) {
            $waitFailureRawFrames = Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub
            if ($null -ne $waitFailureRawFrames -and @(Get-ChildItem -LiteralPath $waitFailureRawFrames -File).Count -gt 0) {
                [void](Publish-AttrCudaText -Path (Join-Path $Pub 'contact-sheet\compose-status.txt') -Value 'CONTACT_SHEET_COMPOSE_UNAVAILABLE the PresentMon wait failed after the measured playback; the raw frames are published, the sheet was not composed on this venue')
            }
        }
    } catch {
        $waitFailureRawFrames = $null
    }
    # DVE-LEG-TERMINALS-1 <<<
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    # UM-PRESENTMON-ORPHAN-SWEEP-1 item 3: the typed lost-events detail joins the PresentMon reason (this branch ends the job, so nothing later reads the bare text).
    $presentMonWaitError = Add-AttrCudaPresentMonEventsLostDetail -Reason $presentMonWaitError -EventsLost $presentMonEventsLost
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    $displayFailure = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='PRESENTMON_UNAVAILABLE'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        reason=$presentMonWaitError
        presentMonStatus='unavailable'
        chains=@()
        presentMonCaptureStartUtc=$presentMonCaptureStartUtc.ToString('o')
        display=$displayBlock
        # PRESENTMON-HARNESS-ROBUSTNESS-1: the smoke run's own frame rows are already parsed and
        # published (above, before PresentMon was ever waited on) by the time a wait failure can
        # happen here -- carried into this typed refusal too, so a reader is not left guessing
        # whether the app-side run produced any frame telemetry at all.
        frameRows=$rows.Count
        # DVE-LEG-TERMINALS-1 >>>
        gpuSummary=$waitFailureGpuSummary
        gpuFramesTotal=$waitFailureGpuFramesTotal
        # DVE-LEG-TERMINALS-1 <<<
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 >>>
    # the sample rides only where the runner can still write a PASS/FAIL receipt: the counters are present (adversary A1 on c42da8ac); without them the receipt is a
    # typed INVALID (backend not derivable) and the leg keeps today's QUIET_PRELOAD_UNKNOWN. A receipt downgraded later is never counted either (the batch and the chain
    # count a PRESENTMON_UNAVAILABLE leg only with a PASS/FAIL outcome: VenueChain.psm1 Test-VenueLegTerminalSampleCountable). r2 (adversary A3 on 682bf7e7): present
    # counters are not enough -- they must derive this leg's cuda backend (gpu frames > 0, the validator's rule: DualVenueRunner.psm1 Get-DvDerivedBackend); all-zero
    # counters derive none (INVALID) and cpu-only counters derive cpu (a contradicted receipt), so neither carries the sample.
    if ($null -ne $waitFailureGpuSummary -and $null -ne $waitFailureGpuFramesTotal -and $waitFailureGpuFramesTotal -gt 0) { $displayFailure['cpuQuiescence'] = $cpuQuiescenceRecord }
    # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 <<<
    Save-Json $displayFailure (Join-Path $Pub 'summary.json')
    # PRESENTMON-HARNESS-ROBUSTNESS-2 (fable note, applied here too -- identical convention to the
    # spawn-guard branch above): sanitized so an exception message containing a '"' cannot garble a
    # naive parser reading this stdout line's quoted REASON="..." field.
    Write-Output "RESULT=PRESENTMON_UNAVAILABLE REASON=`"$(ConvertTo-AttrCudaResultLineSafeText $presentMonWaitError)`" FRAME_ROWS=$($rows.Count) $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 23
}

# CUDA-PERF-DISPLAY-WAKE-3 round 1b (sol BLOCKER): the two existing checkpoints above only
# bracket the PresentMon SPAWN gap (before it starts, and again before the smoke launch) -- both
# run before the ~40s synchronous smoke run even begins. A tick that fails DURING that measured
# interval (or a background pipeline that dies mid-run) was recorded by the keep-alive's own
# nudgeState, but nothing downstream ever read it again: if PresentMon still displayed at least
# one frame, $displayReport.status reads OK regardless, and the leg would publish
# MEASUREMENT_CAPTURED over a run whose wake mechanism had already stopped working. Read a third
# time, right here -- PresentMon has just been waited on and confirmed done, so the measured
# interval is unambiguously over and this is the earliest point that is true. A failure here ends
# the leg the same typed way the earlier two checkpoints already do (never silently, and never
# read as a clean measurement), rather than continuing on to a report that would call it OK.
$keepAliveHealthAfterMeasuredInterval = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $displayWakeKeepAlive
# VENUE-SESSION-LOCKED-REFUSAL-1 >>>
# r2 (sol blocker 2): a lock refusal during the measured interval is owner-only, never a
# measurement and never KEEPALIVE_FAILED. The PresentMon CSV is kept as evidence, as below.
if ($keepAliveHealthAfterMeasuredInterval.sessionLockReason) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthAfterMeasuredInterval
    if (Test-Path -LiteralPath $presentMonPath -PathType Leaf) {
        [void](Publish-AttrCudaFileCopy -Source $presentMonPath -Destination (Join-Path $Pub 'presentmon.csv'))
    }
    $sessionLockedRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SESSION_LOCKED_OWNER_ONLY'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='after_measured_interval'
        sessionLockReason=$keepAliveHealthAfterMeasuredInterval.sessionLockReason
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $sessionLockedRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SESSION_LOCKED_OWNER_ONLY CHECKPOINT=after_measured_interval REASON=$($keepAliveHealthAfterMeasuredInterval.sessionLockReason) ARTIFACTS=$Pub"
    exit 30
}
# VENUE-SESSION-LOCKED-REFUSAL-1 <<<
if (-not $keepAliveHealthAfterMeasuredInterval.healthy) {
    $displayWake['keepAliveHealth'] = $keepAliveHealthAfterMeasuredInterval
    if (Test-Path -LiteralPath $presentMonPath -PathType Leaf) {
        [void](Publish-AttrCudaFileCopy -Source $presentMonPath -Destination (Join-Path $Pub 'presentmon.csv'))
    }
    $keepAliveRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='KEEPALIVE_FAILED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        keepAliveCheckpoint='after_measured_interval'
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $keepAliveRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=KEEPALIVE_FAILED CHECKPOINT=after_measured_interval REASON=$($keepAliveHealthAfterMeasuredInterval.reason) ARTIFACTS=$Pub"
    exit 26
}

# Backend-availability gate (swarm ruling, 2026-09-16): parse the run's own diagnostic
# fields BEFORE any verdict. A run where the CUDA backend never loaded, or where the R16
# texture path was not admitted, cannot produce a CUDA attribution -- the frame counters
# alone would happily describe some other path. Both fields and r16_reason are recorded
# either way, so a refusal says WHY.
$verdict = Get-AttrCudaEligibilityVerdict -LogText $rawLog
$diagnostics = [ordered]@{
    source = $verdict.source
    linePresent = $verdict.linePresent
    cudaBackendAvailable = $verdict.cudaBackendAvailable
    r16Available = $verdict.r16Available
    r16Reason = $verdict.r16Reason
    cudaBackendAttempted = $verdict.cudaBackendAttempted
    cudaBackendResolved = $verdict.cudaBackendResolved
    r16ProbeRan = $verdict.r16ProbeRan
    admitted = $verdict.admitted
    # Which bytes the verdict was read from, and the binding that proves they are this run's.
    log = [ordered]@{ path = $runLog.path; sha256 = $runLog.sha256; bytes = $runLog.bytes; runNonce = $runLog.runNonce; source = $runLog.source; aggregateSourcePath = $runLog.aggregateSourcePath }
}
if (-not $verdict.admitted) {
    # NOTE fix (fable): publish raw contact-sheet captures even on this early refusal -- see
    # Publish-AttrCudaContactSheetRawCaptures's own header.
    [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub)
    $refusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='BACKEND_NOT_AVAILABLE'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        diagnostics=$diagnostics; display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $refusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=BACKEND_NOT_AVAILABLE CUDA_BACKEND_AVAILABLE=$($verdict.cudaBackendAvailable) R16_AVAILABLE=$($verdict.r16Available) R16_REASON=`"$($verdict.r16Reason)`" $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit $verdict.exitCode
}

# PLAYBACK-CLIP-LENGTH-ENFORCE-3 RECEIPT ORACLE: "20 s of real footage" is a SOURCE-FRAME quantity. The measured
# session's own playback_smoke.summary says how many distinct source frames the engine advanced and how many
# the admitted Play had to; a receipt with fewer (or none, or a run paced by a persisted fps override, or a
# wrapped timeline) is INVALID, never MEASUREMENT_CAPTURED -- whatever the smoke runner's exit code said.
$sourceFramesSummaryLine = $null
foreach ($candidateLine in ($rawLog -split "`r?`n")) {
    if ($candidateLine -match ('playback_smoke\.summary session=' + [regex]::Escape([string]$measuredSmokeSessionId) + '(\s|$)')) {
        $sourceFramesSummaryLine = $candidateLine
    }
}
# SESSION-ANCHOR-1 >>>
# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r5 (Grok G5 sibling): the summary and conform records count only where they START the record
# body (the $script:DvRecordStart rule, as Get-MeasuredSmokeSessionId), never as text inside another record; this re-pick replaces the substring
# pick above (kept verbatim for the default job's byte-identity pin)
$sourceFramesRecordStart = '^(?:\[[^\]]*\] ){0,3}'
$sourceFramesSummaryLine = $null
foreach ($candidateLine in ($rawLog -split "`r?`n")) {
    # r13 (r12 adversary A1 sibling): culture-invariant, so a tr-TR upper-case summary record is read as every other culture reads it
    # r14 (hosted CI, scan R4): [regex]::Matches(...).Count, the allowlisted member, not regex::IsMatch
    if ([regex]::Matches($candidateLine, ($sourceFramesRecordStart + 'playback_smoke\.summary session=' + [regex]::Escape([string]$measuredSmokeSessionId) + '(\s|$)'), 'IgnoreCase, CultureInvariant').Count -gt 0) {
        $sourceFramesSummaryLine = $candidateLine
    }
}
# r19 (r18 adversary A1 on 1d2d2850, its input: a summary whose Qt location `(C:/build source_advanced=600 x/MainWindow.cpp:1)` outvoted the record's own
# source_advanced=1): each picked record is reduced to its BODY by DualVenueRunner.psm1's Get-DvLogRecordBody rule before any field is read. The first ` (`
# that is not the summary's in-place conform group (`gui_fps_status_text="Playback: <n> fps (<a> -> <b>)"`) starts the location; a readable
# ` (<path>:<digits>)` / `:%2)` tail is cut, and any other tail makes the record unreadable ($null: no pick, so the oracle refuses)
function Get-SourceFramesRecordBody([string]$x) { $p = [regex]::Matches($x, ' \('); $o = $(if ($p.Count -gt 0) { $p[0].Index } else { -1 }); if ($o -ge 0 -and $x.Substring($o) -cmatch '^ \([0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)? -> [0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)?\)"' -and $x.Substring(0, $o) -cmatch '(?:^(?=.{0,96}$)| (?=.{0,95}$))gui_fps_status_text="Playback: [0-9]+(?:\.[0-9])? fps$') { $o = $(if ($p.Count -gt 1) { $p[1].Index } else { -1 }) }; if ($o -lt 0) { return $x }; if ($x.Substring($o) -cnotmatch '^ \(.+:(?:[0-9]+|%2)\)$') { return $null }; $x.Substring(0, $o) }
if ($null -ne $sourceFramesSummaryLine) { $sourceFramesSummaryLine = Get-SourceFramesRecordBody $sourceFramesSummaryLine }
# SESSION-ANCHOR-1 <<<
$sourceFramesVerdict = Get-AttrCudaSourceFramesVerdict -SummaryLine $sourceFramesSummaryLine -ExpectedRunNonce $runLog.runNonce
# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 >>>
# The measured session's playback_smoke.conform line (the last one wins). Only a conform line the oracle can PROVE (active, this session, rates
# consistent with the summary) moves the PACE rule off the native fps; absent = the verdict above stands. The 20 s floor is never relaxed.
$sourceFramesConformLine = $null
foreach ($candidateLine in ($rawLog -split "`r?`n")) {
    # r13 (r12 adversary A1 sibling): culture-invariant, as the summary pick above
    if ([regex]::Matches($candidateLine, ($sourceFramesRecordStart + 'playback_smoke\.conform session=' + [regex]::Escape([string]$measuredSmokeSessionId) + '(\s|$)'), 'IgnoreCase, CultureInvariant').Count -gt 0) {
        $sourceFramesConformLine = $candidateLine
    }
}
# r19 (r18 adversary A1 sibling :3829): the conform record is read as its body too, so a location that says conform_active=1 never proves a conform
if ($null -ne $sourceFramesConformLine) { $sourceFramesConformLine = Get-SourceFramesRecordBody $sourceFramesConformLine }
$sourceFramesVerdict = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine $sourceFramesSummaryLine -ExpectedRunNonce $runLog.runNonce -ConformLine $sourceFramesConformLine
# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 <<<
$sourceFramesWrapped = [bool]$sourceFramesVerdict.wrapped
$sourceFramesBlock = [ordered]@{
    oracle = 'source_advanced >= required_source_frames, wrapped=0, native pace, no fps override'
    sourceAdvanced = $sourceFramesVerdict.sourceAdvanced
    requiredSourceFrames = $sourceFramesVerdict.requiredSourceFrames
    # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 >>>
    # which rule judged the pace (native | conform: the oracle above is native-pace UNLESS the run proved it was conformed) and the conform line's rates
    paceRule = $sourceFramesVerdict.paceRule
    conformPlaybackFps = $sourceFramesVerdict.conformPlaybackFps
    conformClipFps = $sourceFramesVerdict.conformSourceFps
    # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1 <<<
    wrapped = $sourceFramesWrapped
    failures = @($sourceFramesVerdict.failures)
}
if ($sourceFramesVerdict.invalid) {
    [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub)
    $sourceFramesRefusal = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='SOURCE_FRAMES_INVALID'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        smokeRefusalReason=$(if ($sourceFramesWrapped) { 'INVALID_LOOPED' } else { 'INVALID_SOURCE_FRAMES' })
        sourceFrames=$sourceFramesBlock
        display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $sourceFramesRefusal (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=SOURCE_FRAMES_INVALID SOURCE_ADVANCED=$($sourceFramesVerdict.sourceAdvanced) REQUIRED_SOURCE_FRAMES=$($sourceFramesVerdict.requiredSourceFrames) WRAPPED=$sourceFramesWrapped ARTIFACTS=$Pub"
    exit 29
}

$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId
# CUDA gate fix (MAJOR): gpu_preview_frames is not CUDA reconstruction -- a run with
# only preview frames and zero recon/readback/texture frames must not pass as CUDA-
# exercised. Only recon/texture readback and no-readback frames count toward the gate.
$gpuFramesTotal = $gpuSummary.gpuReconReadbackFrames + $gpuSummary.gpuTextureReadbackFrames + $gpuSummary.gpuTextureNoReadbackFrames
if ($gpuFramesTotal -le 0) {
    # NOTE fix (fable): publish raw contact-sheet captures even on this early refusal -- see
    # Publish-AttrCudaContactSheetRawCaptures's own header.
    [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub)
    $fallback = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='GPU_RECON_FRAMES_ZERO'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        gpuSummary=$gpuSummary; display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $fallback (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=GPU_RECON_FRAMES_ZERO $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 13
}
if ($gpuSummary.cpuFrames -gt 0) {
    $fallback = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='CPU_FALLBACK_DETECTED'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        gpuSummary=$gpuSummary; display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $fallback (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=CPU_FALLBACK_DETECTED CPU_FRAMES=$($gpuSummary.cpuFrames) $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 14
}

$stats = [ordered]@{}
foreach ($name in @('prep_region_setup','prep_region_gpu','prep_region_image','prep_region_present','prep_region_finish','prep_region_total','prep_region_unattributed')) {
    $values = @($rows | ForEach-Object { [double]$_.$($name + '_ms') })
    $stats[$name] = Get-Stats $values
}

# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-1: the raw capture is published (if it exists) BEFORE it is
# ever parsed, so a typed refusal below still leaves it behind for diagnosis -- the previous
# unguarded Import-Csv threw straight past this file's own existence check when it was missing,
# and "no positive MsBetweenDisplayChange samples" threw AFTER the smoke run had already passed,
# both destroying every artifact already produced instead of reporting a typed outcome.
if (Test-Path -LiteralPath $presentMonPath -PathType Leaf) {
    [void](Publish-AttrCudaFileCopy -Source $presentMonPath -Destination (Join-Path $Pub 'presentmon.csv'))
}
# hub (sol step-0 key): persist the PresentMon clock anchor BEFORE parsing, so a later join of app swap timestamps
# (gpu_window.swap utc=) against PresentMon TimeInMs never has to re-derive the origin -- step 0 got it wrong.
# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-2 (sol BLOCKER 2 / fable HARDENING): captureStartUtc alone was
# a single guessed instant with no stated error bar. The full bracket -- the wall clock sampled
# immediately before/after Start-PresentMonCapture, the OS-reported process start time, and the
# uncertainty this implies -- is persisted alongside it, so a consumer needing a tighter join than
# this job's own 2500ms settle time can see exactly how much slack to allow instead of trusting an
# unbracketed stamp as exact.
Save-Json ([ordered]@{
    schema='playback-attr-3-cuda-presentmon-capture.v2'
    captureStartUtc=$presentMonCaptureStartUtc.ToString('o')
    preSpawnUtc=$presentMonPreSpawnUtc.ToString('o')
    postSpawnUtc=$presentMonPostSpawnUtc.ToString('o')
    processStartUtc=$(if ($null -ne $presentMonProcessStartUtc) { $presentMonProcessStartUtc.ToString('o') } else { $null })
    captureStartUncertaintyMs=$presentMonCaptureStartUncertaintyMs
    traceReadyVerified=$presentMonTraceReadyVerified
    traceReadiness=$presentMonTraceReadiness
    stop=$presentMonCleanStop
    csvTailTrim=$presentMonTailTrim
    csvEverExisted=$presentMonCaptureEvidence.csvEverExisted
    csvSizeAtStop=$presentMonCaptureEvidence.csvSizeAtStop
    streams=$presentMonCaptureEvidence.streams
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    eventsLost=$presentMonEventsLost
    orphanSweep=$presentMonOrphanSweep
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
}) (Join-Path $Pub 'presentmon-capture.json')
# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-3 (sol+fable HARDENING, direction-corrected anchor -- see
# the bracket comment above): windowed under BOTH endpoints of the capture-start bracket, never
# just the earlier one. $displayReport.clockBracket carries both endpoints' presented/displayed
# counts and rates, the headline endpoint actually used for chains/selectedChain/selectedChainRows
# below, and why -- persisted verbatim into every outcome's summary.json so a reader never has to
# take the headline number's clock origin on faith.
$displayReport = Get-AttrCudaPresentMonDisplayReport -CsvPath $presentMonPath -ResultJson $resultJson -EarliestCaptureStartUtc $presentMonCaptureStartUtc -LatestCaptureStartUtc $presentMonPostSpawnUtc

# CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: DISPLAY_ASLEEP override. PresentMon is not trusted
# on Optimus fullscreen GL (docs/playback-attr-3-cuda.md venue notes) -- a real fullscreen CUDA-
# playback leg can present zero PresentMon-visible frames while the app itself, verified
# fullscreen and foregrounded throughout, genuinely displayed many. Rather than fail this leg
# closed on PresentMon's own (unreliable, on this venue) verdict, fall through to the OK path
# when the app's OWN evidence says otherwise: new_frame_swaps (a real swap displaying content
# the owner has not already seen -- GpuWindowSwapTelemetryCounters::newFrameSwapCount) is
# greater than zero, AND the app's foreground/fullscreen telemetry independently confirms the
# leg never lost fullscreen or foreground. Both conditions together, not new_frame_swaps alone:
# a leg that lost fullscreen mid-run could still swap frames without those swaps being what a
# viewer would call "the display". Design review, item 4 ("VERDICT FIX"): never report
# DISPLAY_ASLEEP when new_frame_swaps>0 and fullscreen/foreground are verified; record
# PresentMon as unavailable (not a verified negative) on this venue instead -- see the
# presentMonStatus override further down, where $displayAsleepOverride is consumed.
$displayAsleepForegroundVerification = Get-AttrCudaForegroundVerification -LogText $rawLog
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2: both reads above take the LAST matching line of the WHOLE log, so a warm-up or earlier session's new-frame swap or foreground line could
# overrule PresentMon's verified zero. The two inputs the override consumes are re-read here from the MEASURED session's own records only (the session= field of the record
# equals $measuredSmokeSessionId); a record from any other session never counts, and an unknown session id reads nothing. The baseline expression below then consumes them unchanged.
$earlyAppSwapTelemetry = Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $rawLog -MeasuredSessionId $measuredSmokeSessionId
$displayAsleepForegroundVerification = Get-AttrCudaMeasuredSessionForegroundVerification -LogText $rawLog -MeasuredSessionId $measuredSmokeSessionId
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
$displayAsleepOverridden =
    ($displayReport.status -eq 'DISPLAY_ASLEEP') -and
    ($null -ne $earlyAppSwapTelemetry.newFrameSwapCount) -and
    ($earlyAppSwapTelemetry.newFrameSwapCount -gt 0) -and
    $displayAsleepForegroundVerification.verified
$displayAsleepOverride = [ordered]@{
    triggered = $displayAsleepOverridden
    presentMonReportedStatus = $displayReport.status
    presentMonReportedReason = $displayReport.reason
    newFrameSwapCount = $earlyAppSwapTelemetry.newFrameSwapCount
    foregroundVerified = $displayAsleepForegroundVerification.verified
    foregroundVerificationReason = $displayAsleepForegroundVerification.reason
}
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2: a PresentMon DISPLAY_ASLEEP that the app's own evidence could not overrule BECAUSE the measured session left no record is a typed refusal, never a silent
# pass: refusal=OVERRIDE_REFUSED_NO_SESSION_EVIDENCE names every missing piece. The leg's result, exit code and every existing field are unchanged (this only adds fields to the override record).
$displayAsleepOverride['sessionId'] = $measuredSmokeSessionId
$displayAsleepOverride['measuredSessionSwapLinePresent'] = $earlyAppSwapTelemetry.sessionLinePresent
$displayAsleepOverride['measuredSessionForegroundLinePresent'] = $displayAsleepForegroundVerification.sessionLinePresent
$displayAsleepOverrideRefusal = $null
$displayAsleepOverrideRefusalReason = $null
if ($displayReport.status -eq 'DISPLAY_ASLEEP' -and -not $displayAsleepOverridden) {
    $displayAsleepOverrideMissing = @()
    if ($measuredSmokeSessionId -cnotmatch '^[0-9]+\z') { $displayAsleepOverrideMissing += 'the measured playback_smoke session id is unknown' }
    if (-not [bool]$earlyAppSwapTelemetry.sessionLinePresent) { $displayAsleepOverrideMissing += 'no playback_smoke.gpu_window_swaps record for the measured session' }
    if (-not [bool]$displayAsleepForegroundVerification.sessionLinePresent) { $displayAsleepOverrideMissing += 'no playback_smoke.foreground record for the measured session' }
    if ($displayAsleepOverrideMissing.Count -gt 0) {
        $displayAsleepOverrideRefusal = 'OVERRIDE_REFUSED_NO_SESSION_EVIDENCE'
        $displayAsleepOverrideRefusalReason = ($displayAsleepOverrideMissing -join '; ')
    }
}
$displayAsleepOverride['refusal'] = $displayAsleepOverrideRefusal
$displayAsleepOverride['refusalReason'] = $displayAsleepOverrideRefusalReason
# ATTR3-OVERRIDE-NULL-CADENCE-FIELDS-1: the app's own cadence of the measured session, only on a leg whose override fired (PresentMon's own numbers stay empty there; none are made up).
$displayAsleepAppCadence = if ($displayAsleepOverridden) { $earlyAppSwapTelemetry.appCadence } else { $null }
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
if ($displayReport.status -ne 'OK' -and -not $displayAsleepOverridden) {
    # PRESENTMON-HARNESS-ROBUSTNESS-1: the backend-eligibility gate, the GPU-frames gate and the
    # region timing stats above have ALL already run and already succeeded by this point in the
    # script -- $diagnostics/$gpuSummary/$gpuFramesTotal/$stats/$rows are real, computed evidence
    # that this leg's own app-side measurement worked, not placeholders. Discarding them here,
    # only because PresentMon itself could not verify the display side, used to throw away a leg
    # whose measurement was fine; they are published alongside the typed refusal now, tagged with
    # presentMonStatus so nothing downstream mistakes this for a display-verified result.
    # PRESENTMON-HARNESS-ROBUSTNESS-2 (fable note): DISPLAY_ASLEEP is PresentMon AFFIRMATIVELY
    # measuring zero displayed frames -- a verified negative -- not PresentMon being unable to
    # measure at all (PRESENTMON_UNAVAILABLE). The old blanket 'unavailable' under-described the
    # DISPLAY_ASLEEP case; tagged distinctly here so a coarse-field reader is not told PresentMon
    # had nothing to say when it actually said "zero, confirmed". $displayReport.status itself
    # (and the typed `result`/exit code above/below) stays authoritative either way.
    $displayFailurePresentMonStatus = if ($displayReport.status -eq 'DISPLAY_ASLEEP') { 'verified_zero_displayed' } else { 'unavailable' }
    # DVE-PRESENTMON-EVIDENCE-1 >>> (the only text this card adds to the default job's decision flow; test_dual_venue_evidence strips these regions to prove the rest is byte-identical to the pinned baseline)
    # DVE-PRESENTMON-EVIDENCE-1 item 2: a PresentMon display report that could not be produced (Ultra-Magnus, 2026-10-03: "PresentMon output does not exist" after a clean
    # stop) used to end here with the six contact-sheet frames the app had already written left on the venue, published by nothing. The wait-failure branch above publishes
    # its frames; this one now does too, under the SAME counter gate (a cuda leg needs gpu frames and no cpu frame; the cpu variant swaps in the inverse) -- by this point the
    # job's own backend gates have already passed, so the gate holds by construction and is stated again here only so the two branches cannot drift apart. Only the typed
    # PRESENTMON_UNAVAILABLE terminal publishes (DISPLAY_ASLEEP is a verified-zero display result with its own receipt shape). Nothing measured can change: the frames were
    # captured by the app's seek pass before PresentMon was waited on, this runs after the counters are read, and it writes only under contact-sheet\. (its own try: a frame that
    # cannot be published must never cost the typed summary below)
    $parseFailureCountersContradictLeg = -not ($gpuFramesTotal -gt 0 -and [int64]$gpuSummary.cpuFrames -le 0)
    try {
        if (-not $parseFailureCountersContradictLeg -and $displayReport.status -eq 'PRESENTMON_UNAVAILABLE') {
            $parseFailureRawFrames = Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub
            if ($null -ne $parseFailureRawFrames -and @(Get-ChildItem -LiteralPath $parseFailureRawFrames -File).Count -gt 0) {
                [void](Publish-AttrCudaText -Path (Join-Path $Pub 'contact-sheet\compose-status.txt') -Value 'CONTACT_SHEET_COMPOSE_UNAVAILABLE PresentMon produced no usable display report after the measured playback; the raw frames are published, the sheet was not composed on this venue')
            }
        }
    } catch {
        $parseFailureRawFrames = $null
    }
    # DVE-PRESENTMON-EVIDENCE-1 <<<
    # UM-PRESENTMON-ORPHAN-SWEEP-1 >>>
    # UM-PRESENTMON-ORPHAN-SWEEP-1 item 3: a capture that lost its events reads as that cause in the PresentMon reason, not only as "output does not exist" (this branch ends the job).
    $displayReport = Add-AttrCudaPresentMonEventsLostDetailToReport -Report $displayReport -EventsLost $presentMonEventsLost
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: a pre-capture sweep that did not leave the host clean (skipped, aborted, a session remaining or deferred) is named in the reason, never a bare "does not exist"
    $displayReport = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $displayReport -Sweep $presentMonOrphanSweep
    # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<
    $displayFailure = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result=$displayReport.status
        fixtureRehearsal=$FixtureRehearsal
        # CUDA-PERF-DISPLAY-WAKE-1: if this leg still ends DISPLAY_ASLEEP, the wake attempt that
        # ran before MLVApp ever launched is right here -- never omitted on this path.
        displayWake=$displayWake
        reason=$displayReport.reason
        presentMonStatus=$displayFailurePresentMonStatus
        chains=$displayReport.chains
        presentMonCaptureStartUtc=$presentMonCaptureStartUtc.ToString('o')
        clockBracket=$displayReport.clockBracket
        display=$displayBlock
        diagnostics=$diagnostics
        gpuSummary=$gpuSummary
        gpuFramesTotal=$gpuFramesTotal
        frameRows=$rows.Count
        regions=$stats
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
    # the override record (with its typed refusal, when the measured session left no evidence) rides on the terminal too: a field added, result and exit code unchanged
    $displayFailure['displayAsleepOverride'] = $displayAsleepOverride
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
    # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 >>>
    # PRESENTMON_UNAVAILABLE only (a product FAIL receipt); DISPLAY_ASLEEP is a venue condition (VENUE_UNHEALTHY) and keeps today's QUIET_PRELOAD_UNKNOWN (adversary A1 on c42da8ac)
    if ($displayReport.status -eq 'PRESENTMON_UNAVAILABLE') { $displayFailure['cpuQuiescence'] = $cpuQuiescenceRecord }
    # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 <<<
    Save-Json $displayFailure (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=$($displayReport.status) REASON=`"$(ConvertTo-AttrCudaResultLineSafeText $displayReport.reason)`" FRAME_ROWS=$($rows.Count) GPU_FRAMES=$gpuFramesTotal $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    $displayExitCode = if ($displayReport.status -eq 'DISPLAY_ASLEEP') { 24 } else { 23 }
    exit $displayExitCode
}
$pmRows = @($displayReport.selectedChainRows)
$pmRows | Export-Csv -LiteralPath (Join-Path $legOut 'presentmon-series.csv') -NoTypeInformation
[void](Publish-AttrCudaFileCopy -Source (Join-Path $legOut 'presentmon-series.csv') -Destination (Join-Path $Pub 'presentmon-series.csv'))
# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-3 (sol BLOCKER): a row displayed only via MsUntilDisplayed
# (MsBetweenDisplayChange reads NA -- the first present of a capture, before any prior display
# change exists to measure from) carries msBetweenDisplayChange=$null in $pmRows. [double]$null
# coerces to 0.0 in PowerShell, so feeding it straight into Get-Stats turned a row with NO
# interval into a spuriously fast (0ms) one, inflating presentMonStats.meanMs/fpsEquivalentMean
# downward/upward respectively and counting a non-interval row as a positive sample. Filtered out
# here, before Get-Stats ever sees the array -- every other consumer of this same interval either
# already tolerates the null (selectedChainRows/presentmon-series.csv itself: the module leaves
# msBetweenDisplayChange and displayFpsEquivalent both $null for that row, which Export-Csv writes
# as an empty cell) or already filters it independently (refresh_period_histogram.py skips blank
# and non-positive msBetweenDisplayChange cells reading the csv this exports).
$pmIntervalRows = @($pmRows | Where-Object { $null -ne $_.msBetweenDisplayChange -and $_.msBetweenDisplayChange -gt 0 })
$pmStats = Get-Stats @($pmIntervalRows | ForEach-Object { [double]$_.msBetweenDisplayChange })
# PRESENTMON-HARNESS-ROBUSTNESS-1: $displayReport.status is 'OK' here (the typed refusal above
# already returned on anything else), meaning PresentMon confirmed at least one genuine display
# change for MLVApp -- but that alone does not mean presentMonStats above is a real cadence
# measurement. A leg admitting only NA-first-present row(s) (displayed via MsUntilDisplayed, no
# prior display change to diff against) has $pmIntervalRows.Count -eq 0: pmStats.count reads 0
# and every stat reads $null, silently, while the rest of this leg still reports
# RESULT=MEASUREMENT_CAPTURED as if PresentMon had fully corroborated it -- exactly the "very
# thin admitted-row count" gap disclosed on CUDA-PLAYBACK-FULLSCREEN-UI-1 r2b (a real full-screen
# leg with presentedCount=1 displayedCount=1). Typed here as 'degraded': display is genuinely
# confirmed, but cadence cannot be, and the reason says why -- never silent.
#
# PRESENTMON-HARNESS-ROBUSTNESS-2 (sol BLOCKER, PR #174 r1): the check above ($pmIntervalRows.Count
# -gt 0) was itself too weak -- a SINGLE positive interval still read fully 'ok', so a leg that
# could not establish cadence over the whole 25-40s playback (the disclosed full-screen leg had
# presentedCount=1) still read as display-cadence corroborated, and the histogram consumer turned
# that one interval into a 100% one-refresh bucket. 'ok' requires a minimum absolute COUNT of
# positive-interval samples (below) -- an order of magnitude below the low end of the real windowed
# range on record (~150-240 displayed rows over 25-40s), so a genuinely thin/full-screen-style leg
# (0-2 samples) still reads degraded while a healthy leg clears it with wide margin.
#
# PRESENTMON-HARNESS-ROBUSTNESS-2 r1b (sol BLOCKER, pre-review): r1's coverage arm divided
# positiveSamples by $displayReport.selectedChain.presentedCount -- both numerator and denominator
# came from the SAME PresentMon csv, so a capture that lost the tail of a 25-40s leg after a short
# healthy prefix still read coverage=1.0 over its own truncated rows. 'ok' now requires THREE
# independent arms, cleared together, each named in the reason on failure:
#   (1) COUNT: unchanged from r1, above.
#   (2) APP-SWAP COVERAGE: positiveSamples over an app-side swap count PresentMon never produced --
#       Get-AttrCudaAppSwapTelemetry reads the MLVApp log's own swap/frame telemetry (never this
#       csv). A log carrying neither line leaves coverage unavailable, which fails this arm rather
#       than dividing by zero or by a PresentMon-derived count again.
#   (3) TEMPORAL: no gap between positive-interval rows -- including the head/tail gaps to the
#       playback window's own bounds -- exceeds $presentMonSufficiencyMaxGapMs. (1) and (2) alone
#       cannot catch a captured PREFIX followed by silence: a leg that captures
#       >= $presentMonSufficiencyMinIntervalCount rows in the first couple of seconds of a 25-40s
#       leg then loses the rest can still clear a count floor and a swap-count-based coverage ratio
#       while having measured almost none of the actual leg. maxGapMs is an order of magnitude
#       above the real windowed range's typical inter-sample spacing (~150-240 rows over 25-40s).
$presentMonSufficiencyMinIntervalCount = 30
$presentMonSufficiencyMinCoverageFraction = 0.5
$presentMonSufficiencyMaxGapMs = 5000.0
$presentMonPresentedCount = [int]$displayReport.selectedChain.presentedCount
$appSwapTelemetry = Get-AttrCudaAppSwapTelemetry -LogText $rawLog
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2: this read is the receipt's newFrameSwapCount, the override note's count and the coverage arm's denominator. On a leg whose override FIRED it takes the
# measured session's record only, so the receipt reports the number the override decided on, never a later or earlier session's. On every other leg it stays the whole-log read above:
# the window reader the sufficiency arms pair it with (Get-AttrCudaSwapWindowRecord) is unchanged and also takes the log's last record, and a count from one session beside a window from another
# would publish a false 'degraded' (adversary pass 2 A1).
if ($displayAsleepOverridden) { $appSwapTelemetry = Get-AttrCudaMeasuredSessionSwapTelemetry -LogText $rawLog -MeasuredSessionId $measuredSmokeSessionId }
# ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
$presentMonAppSwapCount = $appSwapTelemetry.swapCount
$presentMonAppSwapSource = $appSwapTelemetry.source
$presentMonCoverageAvailable = ($null -ne $presentMonAppSwapCount) -and ($presentMonAppSwapCount -gt 0)
$presentMonCoverageFraction = if ($presentMonCoverageAvailable) { $pmIntervalRows.Count / [double]$presentMonAppSwapCount } else { 0.0 }
$presentMonTemporal = Get-AttrCudaTemporalCoverage -TimeInMsValues @($pmIntervalRows | ForEach-Object { [double]$_.timeInMs }) -WindowStartMs $displayReport.windowStartMs -WindowEndMs $displayReport.windowEndMs -MaxGapMs $presentMonSufficiencyMaxGapMs
# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>
$presentMonCaptureTemporal = $presentMonTemporal
# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1: the display report's window above is the whole MLVApp process lifetime, so the seconds the app
# presents nothing while it loads, runs the Look Assist baseline and idles after Stop read as PresentMon gaps (r4 stalled leg: a 12.7 s
# "internal" gap that was the Look Assist baseline, with 96.5 ms the longest gap inside playback). The temporal arm is judged over the app's
# own swap window (playback_smoke.gpu_window_swaps first_swap_utc..last_swap_utc) under both ends of the capture-start bracket. Without
# that window or a trusted bracket it falls back to the process lifetime, and presentMonTemporalWindowSource says which one was used.
# The whole-capture result is published beside it (presentMonCaptureTemporal*), so a pre-roll gap is still named, never silent.
$presentMonPlaybackTemporal = Get-AttrCudaPlaybackTemporalCoverage -TimeInMsValues @($displayReport.targetPositiveIntervalTimesMs) -LogText $rawLog -EarliestAnchorUtc $presentMonCaptureStartUtc -LatestAnchorUtc $presentMonPostSpawnUtc -LatestAnchorTrusted $presentMonTraceReadyVerified -MaxGapMs $presentMonSufficiencyMaxGapMs -PresentTimesMs @($displayReport.selectedPresentTimesMs)
$presentMonTemporalWindowSource = if ($presentMonPlaybackTemporal.windowSource -ceq 'app_swap_window') { 'app_swap_window' } else { 'process_lifetime' }
if ($presentMonTemporalWindowSource -ceq 'app_swap_window') { $presentMonTemporal = $presentMonPlaybackTemporal }
# PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<
$presentMonCountSufficient = ($pmIntervalRows.Count -ge $presentMonSufficiencyMinIntervalCount)
$presentMonCoverageSufficient = ($presentMonCoverageAvailable -and ($presentMonCoverageFraction -ge $presentMonSufficiencyMinCoverageFraction))
$presentMonTemporalSufficient = [bool]$presentMonTemporal.sufficient
# UM-PRESENTMON-STOP-2 (sol r2 blockers + fable r2 hardening 1-2): when THIS JOB ended the capture (a
# successful named terminate, or its own Kill()) the loose arms above (>= 50% coverage, <= 5 s gaps) are
# not enough -- a stop can lose measured data that still clears them. So after a job-caused stop the
# capture must PROVE it covers the app's own measured swap window (playback_smoke.gpu_window_swaps
# first_swap_utc..last_swap_utc) BY POSITION, not by comparing lengths (rows before the first swap used to
# cancel an equal length of lost tail):
#   ANCHOR: PresentMon's TimeInMs is relative to its trace origin, which this job never observes. It is
#       only known to lie inside the bracket [$presentMonCaptureStartUtc (the OS-reported process start,
#       or the pre-spawn clock), $presentMonPostSpawnUtc (the instant PresentMon's trace readiness was OBSERVED,
#       before the app was launched -- see Test-PresentMonTraceReady)] -- the same bracket
#       Get-AttrCudaPresentMonDisplayReport windows under. The late end is an upper bound for the origin only
#       when readiness WAS observed ($presentMonTraceReadyVerified); otherwise the bracket is untrusted and a
#       job-caused stop reads degraded whatever the position arms say. The bracket is as wide as PresentMon's
#       startup took, so no single UTC conversion is trustworthy to better than that. Every row is therefore
#       converted under BOTH ends and a coverage claim is made only when it holds under the WORST end:
#   (4) HEAD: some retained MLVApp present row lies at or before first_swap + $presentMonJobStopMaxEdgeGapMs
#       even when the origin is the LATE end of the bracket.
#   (5) TAIL: some retained row lies at or after last_swap - $presentMonJobStopMaxEdgeGapMs even when the
#       origin is the EARLY end. Both are sufficient certificates: they can only turn a covered capture
#       into degraded (needing rows at least as far past the swap window as the bracket is wide, which a
#       real leg has: the app presents for seconds before playback and after it), never a lost tail into ok.
#   (6) COUNT: retained presents inside [first_swap, last_swap] against the app's swap count for that same
#       window (the old count compared the whole PROCESS lifetime to it). The in-window present count is
#       itself only known to within the rows the bracket makes ambiguous, so it is a range [min, max];
#       the arm fails only when the count is certainly wrong: max below the swap count (rows lost), or min
#       above it, by more than $presentMonJobStopMaxCountDeviation.
# Missing evidence (no swap-window timestamps, no swap count, an inverted bracket) fails the arm: an
# untrustworthy conversion NEVER yields ok. A capture that ended on its own is unaffected. The bounds are
# NOT calibrated on a venue capture yet; every measured value is traced (presentmon-job-stop-sufficiency)
# so the post-merge falsifier can tighten or relax them on evidence.
$presentMonJobStopMaxEdgeGapMs = 250.0
$presentMonJobStopMaxCountDeviation = 0.02
$presentMonJobStopFailedArms = @()
$presentMonJobStopAnchorUncertaintyMs = $null
$presentMonJobStopHeadGapMs = $null
$presentMonJobStopTailGapMs = $null
$presentMonJobStopPresentsMin = $null
$presentMonJobStopPresentsMax = $null
$presentMonJobStopWindowSwaps = $null
$presentMonJobStopCountDeviation = $null
if ($presentMonStoppedByJob) {
    $swapWindowMatches = if ($appSwapTelemetry.source -eq 'gpu_window_swaps') { @([regex]::Matches($rawLog, 'playback_smoke\.gpu_window_swaps [^\r\n]*?first_swap_utc=(?<first>\S+) last_swap_utc=(?<last>\S+)')) } else { @() }
    $swapFirstUtc = $null
    $swapLastUtc = $null
    $swapWindowParsed = $false
    if ($swapWindowMatches.Count -gt 0) {
        try {
            $swapFirstUtc = ([datetime]$swapWindowMatches[$swapWindowMatches.Count - 1].Groups['first'].Value).ToUniversalTime()
            $swapLastUtc = ([datetime]$swapWindowMatches[$swapWindowMatches.Count - 1].Groups['last'].Value).ToUniversalTime()
            $swapWindowParsed = ($swapLastUtc -gt $swapFirstUtc)
        } catch {
            $swapWindowParsed = $false
        }
    }
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 (PR #788 r1 sol B1, catalogue P-02; r2 sol B1): the matcher above is unanchored and takes the last
    # STAMP-BEARING record, so a stampless final record reused an earlier session's stamps and a " (C:/build first_swap_utc=...)" location suffix
    # supplied them; the [datetime] casts accept a truncated, zone-less or date-only stamp. The window is re-selected here by the SAME reader the
    # temporal arm uses (Get-AttrCudaSwapWindowRecord: the LAST line-anchored record, its own key=value fields only, strict writer-shape stamps).
    # A last record without usable stamps is unparsed, so the position arm below refuses: never an earlier record's window.
    $swapWindowRecord = Get-AttrCudaSwapWindowRecord -LogText $(if ($appSwapTelemetry.source -eq 'gpu_window_swaps') { $rawLog } else { '' })
    $swapFirstUtc = $swapWindowRecord.firstUtc
    $swapLastUtc = $swapWindowRecord.lastUtc
    $swapWindowParsed = ($null -eq $swapWindowRecord.why -and $null -ne $swapFirstUtc -and $null -ne $swapLastUtc -and $swapLastUtc -gt $swapFirstUtc)
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<
    $presentMonJobStopAnchorUncertaintyMs = ($presentMonPostSpawnUtc - $presentMonCaptureStartUtc).TotalMilliseconds
    $pmPresentTimes = @($displayReport.selectedPresentTimesMs | ForEach-Object { [double]$_ } | Sort-Object)
    # UM-PRESENTMON-STOP-2 r2 (sol blocker): the late end of the bracket is an upper bound for PresentMon's origin
    # ONLY when its trace readiness was observed before the app was launched. Otherwise the origin may lie after
    # it, a lost head can read covered, and the position arms below prove nothing: never ok. Unknown (the variable
    # absent) is not verified.
    if (-not $presentMonTraceReadyVerified) {
        $presentMonJobStopFailedArms += "job-stop readiness: the capture was ended by this job and PresentMon's trace readiness was not verified before the app was launched ($(if ($null -ne $presentMonTraceReadiness -and $null -ne $presentMonTraceReadiness['reason']) { $presentMonTraceReadiness['reason'] } else { 'no readiness record' })), so its TimeInMs origin is not bounded by the capture-start bracket and coverage of the measured playback cannot be proven"
    }
    if (-not $swapWindowParsed) {
        $presentMonJobStopFailedArms += 'job-stop position: the capture was ended by this job and the run log carries no usable playback_smoke.gpu_window_swaps first_swap_utc/last_swap_utc, so coverage of the measured playback cannot be proven'
    } elseif ($presentMonJobStopAnchorUncertaintyMs -lt 0) {
        $presentMonJobStopFailedArms += "job-stop anchor: the capture was ended by this job and the capture-start bracket is inverted (post-spawn $($presentMonPostSpawnUtc.ToString('o')) is before capture start $($presentMonCaptureStartUtc.ToString('o'))), so PresentMon's TimeInMs cannot be placed in time and coverage of the measured playback cannot be proven"
    } elseif ($pmPresentTimes.Count -eq 0) {
        $presentMonJobStopFailedArms += 'job-stop position: the capture was ended by this job and no retained MLVApp present row is available to place against the measured swap window, so coverage cannot be proven'
    } else {
        $pmFirstTimeMs = $pmPresentTimes[0]
        $pmLastTimeMs = $pmPresentTimes[$pmPresentTimes.Count - 1]
        # Worst case for the head is the late end of the bracket (the row is as LATE as it can be); worst
        # case for the tail is the early end (the last row is as EARLY as it can be).
        $presentMonJobStopHeadGapMs = $pmFirstTimeMs - ($swapFirstUtc - $presentMonPostSpawnUtc).TotalMilliseconds
        $presentMonJobStopTailGapMs = ($swapLastUtc - $presentMonCaptureStartUtc).TotalMilliseconds - $pmLastTimeMs
        if ($presentMonJobStopHeadGapMs -gt $presentMonJobStopMaxEdgeGapMs) {
            $presentMonJobStopFailedArms += "job-stop head: the capture was ended by this job and its earliest retained present cannot be shown to be at or before the app's first swap (it may be $([math]::Round($presentMonJobStopHeadGapMs, 0)) ms after it, above the $([math]::Round($presentMonJobStopMaxEdgeGapMs, 0)) ms bound, with the capture-start bracket $([math]::Round($presentMonJobStopAnchorUncertaintyMs, 0)) ms wide), so the start of the measured swap window is not shown to be covered"
        }
        if ($presentMonJobStopTailGapMs -gt $presentMonJobStopMaxEdgeGapMs) {
            $presentMonJobStopFailedArms += "job-stop tail: the capture was ended by this job and its last retained present cannot be shown to be at or after the app's last swap (it may be $([math]::Round($presentMonJobStopTailGapMs, 0)) ms before it, above the $([math]::Round($presentMonJobStopMaxEdgeGapMs, 0)) ms bound, with the capture-start bracket $([math]::Round($presentMonJobStopAnchorUncertaintyMs, 0)) ms wide), so measured data was lost or is not shown to be covered"
        }
        if (-not $presentMonCoverageAvailable) {
            $presentMonJobStopFailedArms += 'job-stop count: the capture was ended by this job and the run log carries no app-side swap count to match the retained presents against'
        } else {
            # Present t is inside the swap window under origin a iff first - a <= t <= last - a. Certainly
            # inside: under every origin in the bracket. Possibly inside: under at least one.
            $pmCertainFromMs = ($swapFirstUtc - $presentMonCaptureStartUtc).TotalMilliseconds
            $pmCertainToMs = ($swapLastUtc - $presentMonPostSpawnUtc).TotalMilliseconds
            $pmPossibleFromMs = ($swapFirstUtc - $presentMonPostSpawnUtc).TotalMilliseconds
            $pmPossibleToMs = ($swapLastUtc - $presentMonCaptureStartUtc).TotalMilliseconds
            $presentMonJobStopPresentsMin = @($pmPresentTimes | Where-Object { $_ -ge $pmCertainFromMs -and $_ -le $pmCertainToMs }).Count
            $presentMonJobStopPresentsMax = @($pmPresentTimes | Where-Object { $_ -ge $pmPossibleFromMs -and $_ -le $pmPossibleToMs }).Count
            $presentMonJobStopWindowSwaps = $presentMonAppSwapCount
            $presentMonCountDeficit = if ($presentMonJobStopPresentsMax -lt $presentMonAppSwapCount) { ($presentMonAppSwapCount - $presentMonJobStopPresentsMax) / [double]$presentMonAppSwapCount } else { 0.0 }
            $presentMonCountExcess = if ($presentMonJobStopPresentsMin -gt $presentMonAppSwapCount) { ($presentMonJobStopPresentsMin - $presentMonAppSwapCount) / [double]$presentMonAppSwapCount } else { 0.0 }
            $presentMonJobStopCountDeviation = if ($presentMonCountDeficit -gt $presentMonCountExcess) { $presentMonCountDeficit } else { $presentMonCountExcess }
            if ($presentMonJobStopCountDeviation -gt $presentMonJobStopMaxCountDeviation) {
                $presentMonJobStopFailedArms += "job-stop count: the capture was ended by this job and retained $($presentMonJobStopPresentsMin)..$($presentMonJobStopPresentsMax) present(s) inside the app's swap window against the app's own $presentMonAppSwapCount $presentMonAppSwapSource for that window ($([math]::Round($presentMonJobStopCountDeviation * 100, 1))% apart, above the $([math]::Round($presentMonJobStopMaxCountDeviation * 100, 1))% bound)"
            }
        }
    }
}
$presentMonJobStopSufficient = ($presentMonJobStopFailedArms.Count -eq 0)
$presentMonSufficient = $presentMonCountSufficient -and $presentMonCoverageSufficient -and $presentMonTemporalSufficient -and $presentMonJobStopSufficient
$presentMonStatus = if ($presentMonSufficient) { 'ok' } else { 'degraded' }
$presentMonStatusReason = if ($presentMonSufficient) {
    $null
} elseif ($pmIntervalRows.Count -eq 0) {
    "PresentMon confirmed $($pmRows.Count) displayed MLVApp row(s) in the playback window, but none carried a positive MsBetweenDisplayChange interval -- every displayed sample came from MsUntilDisplayed on what PresentMon reports as an NA-first-present row, so presentMonStats has no interval to compute cadence from; display itself is still confirmed, cadence is not"
} else {
    $presentMonFailedArms = @()
    if (-not $presentMonCountSufficient) {
        $presentMonFailedArms += "count: only $($pmIntervalRows.Count) positive-interval row(s), below the minimum of $presentMonSufficiencyMinIntervalCount"
    }
    if (-not $presentMonCoverageSufficient) {
        if ($presentMonCoverageAvailable) {
            $presentMonFailedArms += "app-swap coverage: only $($pmIntervalRows.Count) positive-interval row(s) out of $presentMonAppSwapCount app-side $presentMonAppSwapSource ($([math]::Round($presentMonCoverageFraction * 100, 1))%), below the minimum of $([math]::Round($presentMonSufficiencyMinCoverageFraction * 100, 1))%"
        } else {
            $presentMonFailedArms += 'app-swap coverage: no independent app-side swap or frame telemetry found in the run log (neither playback_smoke.gpu_window_swaps nor playback_smoke.gate)'
        }
    }
    if (-not $presentMonTemporalSufficient) {
        $presentMonFailedArms += "temporal: a $([math]::Round($presentMonTemporal.maxGapMs / 1000.0, 1))s $($presentMonTemporal.gapKind) gap between positive-interval rows exceeds the $([math]::Round($presentMonSufficiencyMaxGapMs / 1000.0, 1))s ceiling"
        # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>
        $presentMonFailedArms[$presentMonFailedArms.Count - 1] += " (window: $presentMonTemporalWindowSource)"
        # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<
    }
    $presentMonFailedArms += $presentMonJobStopFailedArms
    "PresentMon's display-cadence evidence is too thin to corroborate as measured -- $($presentMonFailedArms -join '; ') -- display itself is still confirmed, cadence is not"
}
# CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: the DISPLAY_ASLEEP override above (see
# $displayAsleepOverride) means $pmRows/$pmIntervalRows are empty here -- PresentMon reported
# zero displayed rows on this venue, not a genuine cadence gap -- so the sufficiency arithmetic
# just computed would otherwise read 'degraded' with a misleading "too thin" reason. Overridden
# to 'unavailable', distinct from both 'ok' and 'degraded': PresentMon had nothing usable to say
# on this venue at all, never a verified negative and never a real-but-thin measurement.
if ($displayAsleepOverridden) {
    $presentMonStatus = 'unavailable'
    $presentMonStatusReason =
        "PresentMon reported DISPLAY_ASLEEP (reason: $($displayReport.reason)) -- not trusted " +
        "on Optimus fullscreen GL (docs/playback-attr-3-cuda.md venue notes). Overridden: the " +
        "app's own new_frame_swaps=$($appSwapTelemetry.newFrameSwapCount) and verified " +
        "foreground/fullscreen telemetry (fullscreen_lost_count=0, foreground_lost_count=0 " +
        "throughout) confirm real on-screen display that PresentMon could not observe on this venue."
}

$dllSha256Lower = (Get-Sha $reconDll).ToLowerInvariant()
# $pendingSymbolPresence came from the build manifest above, whose dll.sha256 was verified
# against this exact DLL before it was deployed -- so the export claim is bound to these bytes.
$provenance = [ordered]@{
    rangeHeadSha = $RangeHeadSha
    llrawprocBlobId = $LlrawprocBlobId
    dllSha256 = $dllSha256Lower
    pendingSymbolPresence = $pendingSymbolPresence
    # A rehearsal is carried by the provenance sidecar too: a reader who consults only this file
    # must still be told that these numbers are a plumbing proof (sol, PR #137 r1).
    fixtureRehearsal = $FixtureRehearsal
    # CUDA-PLAYBACK-PRESENT-CADENCE-1 round 2: which telemetry arm this leg ran, so a reader of
    # provenance.json alone (never cross-referencing the launch command) can still tell a LIGHT
    # counters-only leg apart from a HEAVY fully-verbose one.
    telemetryArm = $TelemetryArm
}
Save-Json $provenance (Join-Path $Pub 'provenance.json')
Write-JobTrace "step presentmon-job-stop-sufficiency stoppedByJob=$presentMonStoppedByJob sufficient=$presentMonJobStopSufficient anchorUncertaintyMs=$presentMonJobStopAnchorUncertaintyMs headGapMs=$presentMonJobStopHeadGapMs tailGapMs=$presentMonJobStopTailGapMs presentsInWindow=$($presentMonJobStopPresentsMin)..$($presentMonJobStopPresentsMax) windowSwaps=$presentMonJobStopWindowSwaps countDeviation=$presentMonJobStopCountDeviation status=$presentMonStatus"

# result.json, smoke-stdout.txt, smoke-stderr.txt, probe-timeline.csv and logs\smoke-run.log were
# already published above, before PresentMon was ever parsed; presentmon.csv and
# presentmon-series.csv were published above too, alongside/after the PresentMon parse itself.

$manifest = [ordered]@{
    schema = 'playback-attr-3-cuda-evidence-manifest.v1'
    presentMonCaptureStartUtc = $presentMonCaptureStartUtc.ToString('o')
    sourceCommit = $SourceCommit
    clipId = $ClipId
    fixtureRehearsal = $FixtureRehearsal
    # OWNER-FOOTAGE-NO-HARDLINK-1 round 2 (fable r1 hardening): whether the app read a verified COPY of the clip on the
    # scratch volume or the original through a symbolic link -- it matters when pairing runs across venues.
    ownerViewMode = $(if ($FixtureRehearsal) { $null } else { $ownerViewMode })
    # CUDA-PERF-DISPLAY-WAKE-1: the wake attempt made before MLVApp launched for this leg.
    displayWake = $displayWake
    telemetryArm = $TelemetryArm
    # A rehearsal cites no consent receipt: the fixtures are repository bytes, and recording the
    # owner-footage receipt here would be misleading provenance (sol, PR #137 r2 minor).
    consentReceipt = $(if ($FixtureRehearsal) { $null } else { $ConsentReceiptFileName })
    scaleFactor = __SCALE_FACTOR__
    # The authenticated chain, end to end: this manifest's own bytes, and the DLL-pair manifest
    # it names. Neither is a claim the measurement host had to take on trust.
    buildManifest = [ordered]@{ name=$buildManifestName; sha256=$BuildManifestSha256; dllPairManifestSha256=$dllPairManifestSha256 }
    executable = [ordered]@{ name=$ExeName; sha256=$cacheExeSha }
    reconDll = [ordered]@{ name=$ReconName; sha256=(Get-Sha $reconDll) }
    presentMon = [ordered]@{
        name=$PresentMonName; sha256=$PresentMonSha; launch='direct-child-inherits-job-temp'
        chains=$displayReport.chains
        selectedChain=$displayReport.selectedChain
        # positiveSamples: positive-interval rows (presentMonStats' own population); presentedCount
        # is PresentMon's own count, audit only -- coverage below divides by appSwapCount instead.
        positiveSamples=$pmIntervalRows.Count
        presentedCount=$presentMonPresentedCount
        appSwapCount=$presentMonAppSwapCount
        appSwapSource=$presentMonAppSwapSource
        coverageFraction=$presentMonCoverageFraction
        temporalMaxGapMs=$presentMonTemporal.maxGapMs
        temporalGapKind=$presentMonTemporal.gapKind
        # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>
        temporalWindowSource=$presentMonTemporalWindowSource
        playbackTemporal=$presentMonPlaybackTemporal
        captureTemporalMaxGapMs=$presentMonCaptureTemporal.maxGapMs
        captureTemporalGapKind=$presentMonCaptureTemporal.gapKind
        # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<
        clockBracket=$displayReport.clockBracket
        sufficiency=[ordered]@{ minIntervalCount=$presentMonSufficiencyMinIntervalCount; minCoverageFraction=$presentMonSufficiencyMinCoverageFraction; maxGapMs=$presentMonSufficiencyMaxGapMs; countSufficient=$presentMonCountSufficient; coverageSufficient=$presentMonCoverageSufficient; temporalSufficient=$presentMonTemporalSufficient; sufficient=$presentMonSufficient }
        status=$presentMonStatus
        statusReason=$presentMonStatusReason
    }
    appSwapTelemetry = $appSwapTelemetry
    displayAsleepOverride = $displayAsleepOverride
    environmentBoundary = [ordered]@{ jobTempDir=$Scratch; allChildrenInheritJobTemp=$true }
    # Round 2b: recorded on this PASS path too, not only on a VENUE_NOT_QUIESCENT refusal.
    cpuQuiescence = [ordered]@{
        utilitySamples=$cpuUtilitySamples; utilityMeanPercent=$avgUtility
        timeSamples=$cpuTimeSamples; timeMeanPercent=$avgTime; timeUnknown=$cpuTimeUnknown
        thresholdPercent=$cpuThresholdPercent
        pass=(-not $cpuTimeUnknown -and $avgTime -le $cpuThresholdPercent)
        topCpuProcesses=$topCpuProcesses
    }
    frameRows = $rows.Count
    sourceFrames = $sourceFramesBlock
    smokeRunLog = [ordered]@{ path=$runLog.path; sha256=$runLog.sha256; bytes=$runLog.bytes; runNonce=$runLog.runNonce; source=$runLog.source }
    diagnostics = $diagnostics
    gpuSummary = $gpuSummary
    gpuFramesTotal = $gpuFramesTotal
    regions = $stats
    presentMonStats = $pmStats
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
    # the app's own cadence on a leg whose PresentMon-blind override fired (presentMonStats above is empty there: PresentMon was blind); $null on every other leg
    appCadence = $displayAsleepAppCadence
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
    provenance = $provenance
    display = $displayBlock
    artifactRoot = $Pub
    capturedUtc = (Get-Date).ToUniversalTime().ToString('o')
}
Save-Json $manifest (Join-Path $Pub 'evidence-manifest.json')
# A SUCCESS summary.json, which the failure paths above all write but the success path did not:
# summary.json is the first file a reader opens, and its absence on the one path that produces
# numbers is exactly where a rehearsal could be mistaken for a measurement (sol, PR #137 r1).
Save-Json ([ordered]@{
    result = $(if ($FixtureRehearsal) { 'FIXTURE_REHEARSAL_CAPTURED' } else { 'MEASUREMENT_CAPTURED' })
    fixtureRehearsal = $FixtureRehearsal
    ownerViewMode = $(if ($FixtureRehearsal) { $null } else { $ownerViewMode })
    displayWake = $displayWake
    sourceCommit = $SourceCommit
    clipId = $ClipId
    rows = $rows.Count
    sourceFrames = $sourceFramesBlock
    gpuFramesTotal = $gpuFramesTotal
    cpuFrames = $gpuSummary.cpuFrames
    presentMonSamples = $pmRows.Count
    presentMonSelectedChain = $displayReport.selectedChain
    presentMonStatus = $presentMonStatus
    presentMonStatusReason = $presentMonStatusReason
    # PRESENTMON-HARNESS-ROBUSTNESS-2: the sufficiency gate's inputs and verdict, at top level
    # (not only nested under evidence-manifest.json's presentMon block) since summary.json is the
    # first file a reader opens -- see the manifest's own comment for the rule.
    presentMonPositiveSamples = $pmIntervalRows.Count
    presentMonPresentedCount = $presentMonPresentedCount
    presentMonAppSwapCount = $presentMonAppSwapCount
    presentMonAppSwapSource = $presentMonAppSwapSource
    newFrameSwapCount = $appSwapTelemetry.newFrameSwapCount
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 >>>
    # ATTR3-OVERRIDE-NULL-CADENCE-FIELDS-1: source="app-gpu_window_swaps" -- the app's own displayed cadence of the measured session, NOT PresentMon data (presentMonStats / presentMonSamples
    # stay as they are: empty means PresentMon was blind). A field the line lacks is $null with a <field>Reason, never 0. $null on a leg whose override did not fire.
    appCadence = $displayAsleepAppCadence
    # ATTR3-PRESENTMON-BLIND-OVERRIDE-2 <<<
    displayAsleepOverride = $displayAsleepOverride
    presentMonCoverageFraction = $presentMonCoverageFraction
    presentMonTemporalMaxGapMs = $presentMonTemporal.maxGapMs
    presentMonTemporalGapKind = $presentMonTemporal.gapKind
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 >>>
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1: which window the two fields above were judged over (app_swap_window | process_lifetime), and
    # the whole-capture gap beside them; Get-DvPresentMonGapVerdict (DualVenueRunner.psm1) reads all of them from the receipt's metrics.
    presentMonTemporalWindowSource = $presentMonTemporalWindowSource
    presentMonCaptureTemporalMaxGapMs = $presentMonCaptureTemporal.maxGapMs
    presentMonCaptureTemporalGapKind = $presentMonCaptureTemporal.gapKind
    # PR #788 r1 opus B3: the app's own max inter-swap gap from the same swap record, and the most over-ceiling gaps any permitted origin shows, so the
    # receipt guard tells an app stall (counted) from lost PresentMon rows (not counted). $null when the swap window was unavailable.
    presentMonTemporalAppSwapMaxGapMs = $presentMonPlaybackTemporal.appSwapMaxGapMs
    presentMonTemporalOverBoundGapCount = $presentMonPlaybackTemporal.overBoundGapCount
    # CoS G8: whether PresentMon's over-bound internal gap sits where the app's own longest gap is (by its max_gap_before_serial swap ordinal):
    # $true / $false, or $null when the record has no ordinal or there is no over-bound internal gap.
    presentMonTemporalOverBoundGapAtAppStall = $presentMonPlaybackTemporal.overBoundGapAtAppStall
    # PRESENTMON-BACHELOR-CUDA-INTERNAL-GAP-1 <<<
    presentMonSufficiency = [ordered]@{
        minIntervalCount=$presentMonSufficiencyMinIntervalCount
        minCoverageFraction=$presentMonSufficiencyMinCoverageFraction
        maxGapMs=$presentMonSufficiencyMaxGapMs
        countSufficient=$presentMonCountSufficient
        coverageSufficient=$presentMonCoverageSufficient
        temporalSufficient=$presentMonTemporalSufficient
        sufficient=$presentMonSufficient
    }
    clockBracket = $displayReport.clockBracket
    cpuQuiescence = $manifest.cpuQuiescence
    diagnostics = $diagnostics
    display = $displayBlock
    artifactRoot = $Pub
}) (Join-Path $Pub 'summary.json')
# CUDA-PLAYBACK-CONTACT-SHEET-1: publish the raw per-frame PNG+JSON pairs the app's own
# --contact-sheet-dir pass wrote (a no-op, touching nothing, when the switch was off -- see
# $contactSheetDir's declaration above). Composing them into one labelled sheet is left to a
# later step, off this job (see the -ContactSheet param's own comment). Published BEFORE the
# artifact index below so these land in it the same way every other published file does.
if ($ContactSheetEnabled -and $contactSheetDir -and (Test-Path -LiteralPath $contactSheetDir)) {
    $contactSheetPubDir = Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub
    # CONTACT-SHEET-PLAYBACK-PARITY-1 >>>
    # The paired seek capture, when asked for, publishes under its own labelled root
    # (paired-seek\contact-sheet\raw), never mixed into the in-pass frames above.
    if ($ContactSheetPairedSeek) {
        # CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 A1: nothing else creates $Pub\paired-seek, and the publisher's
        # New-AttrCudaDirectory refuses a missing parent; create it only when there are seek frames to publish.
        if (Test-Path -LiteralPath (Join-Path $Work 'contact-sheet-seek')) { [void](New-AttrCudaDirectory -Path (Join-Path $Pub 'paired-seek')) }
        [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir (Join-Path $Work 'contact-sheet-seek') -PubRoot (Join-Path $Pub 'paired-seek'))
    }
    # CONTACT-SHEET-PLAYBACK-PARITY-1 <<<
    # CUDA-PLAYBACK-CONTACT-SHEET-1 r1b: compose the raw captures into one labelled sheet +
    # stats sidecar right here, in the job's publish step, so a reader gets the composed
    # artifact without running make-contact-sheet.py by hand. Pillow/numpy (and Python
    # itself) are not guaranteed on every venue -- probe first and degrade to a typed,
    # non-fatal marker (never fail the whole job) when either is missing; the hub can
    # still compose locally from the published raw frames in that case.
    $contactSheetComposeMarker = $null
    $contactSheetPyExe = $null
    $contactSheetPyPrefixArgs = @()
    # HARDENING (r1d, sol pre-review #2): any deps-probe child that is still alive after a
    # timed-out Kill() attempt is recorded here, regardless of whether a LATER candidate goes
    # on to provide a usable interpreter -- published unconditionally below (never folded only
    # into the "no interpreter found" marker, which a later candidate's success would bypass).
    $contactSheetOrphanNotes = [System.Collections.Generic.List[object]]::new()
    # BLOCKER fix (r1c): a `-c 'import PIL, numpy'` -ArgumentList element does not survive
    # Start-Process's own argument-list-to-command-line join on every venue -- confirmed on
    # this host, where the direct `python -c "import PIL, numpy"` shell invocation exits 0
    # but the equivalent Start-Process -ArgumentList @('-c','import PIL, numpy') shape exits
    # 1, so a capable venue was falsely marked as lacking the dependency. A file path has no
    # such quoting/joining hazard: probe with one small script file instead of an inline -c
    # program string.
    $contactSheetDepsProbeScriptPath = Join-Path $Work 'contact-sheet-deps-probe.py'
    [void](Publish-AttrCudaText -Path $contactSheetDepsProbeScriptPath -Value "import PIL`nimport numpy")
    foreach ($candidate in @(
        [pscustomobject]@{ exe = 'python.exe'; prefix = @() },
        [pscustomobject]@{ exe = 'py.exe'; prefix = @('-3') }
    )) {
        if ($null -ne $contactSheetPyExe) { continue }
        try {
            $depsArgs = @($candidate.prefix) + @($contactSheetDepsProbeScriptPath)
            $depsProc = Start-Process -FilePath $candidate.exe -ArgumentList $depsArgs -PassThru -WindowStyle Hidden
            if (-not $depsProc.WaitForExit(20000)) {
                # HARDENING (r1d, sol pre-review #2): an empty catch around a bare Kill() left
                # no trace of a probe child that survived both the timeout and the kill attempt
                # -- mirror Stop-PresentMonCapture's own already-tested Kill()+bounded-
                # WaitForExit()+confirmedExited pattern instead of assuming Kill() succeeded.
                $depsStop = Stop-PresentMonCapture $depsProc
                if (-not $depsStop.confirmedExited) {
                    $contactSheetOrphanNotes.Add(
                        "dependency probe ($($candidate.exe)) did not exit after Kill() " +
                        "(killError=$($depsStop.killError) waitError=$($depsStop.waitError))")
                }
            } elseif ($depsProc.ExitCode -eq 0) {
                $contactSheetPyExe = $candidate.exe
                $contactSheetPyPrefixArgs = $candidate.prefix
            }
        } catch {
            continue
        }
    }
    if ($null -eq $contactSheetPyExe) {
        $contactSheetComposeMarker = 'CONTACT_SHEET_COMPOSE_UNAVAILABLE no Python 3 interpreter with Pillow+numpy was found on this venue'
    } else {
        $contactSheetComposerPayload = Read-AttrCudaBase64Payload -Base64 $ContactSheetComposerPyBase64
        if ($contactSheetComposerPayload.sha256 -ne $ContactSheetComposerSha256) {
            $contactSheetComposeMarker = 'CONTACT_SHEET_COMPOSE_UNAVAILABLE embedded composer sha256 mismatch'
        } else {
            $contactSheetComposerScriptPath = Join-Path $Work 'contact-sheet-composer.py'
            [void](Publish-AttrCudaBytes -Path $contactSheetComposerScriptPath -Bytes $contactSheetComposerPayload.bytes)
            $contactSheetSheetOut = Join-Path $Pub 'contact-sheet\sheet.png'
            $contactSheetStatsOut = Join-Path $Pub 'contact-sheet\stats.json'
            $contactSheetBackendLabel = if ($FixtureRehearsal) { 'fixture' } else { 'cuda' }
            # CUDA-PLAYBACK-CONTACT-SHEET-1 r1d (sol BLOCKER): without host/GPU/scale every
            # job-composed sheet's header reads host=unknown gpu=unknown scale=unknown,
            # defeating a side-by-side host/build/look comparison. Host is this job's own
            # venue -- the same $env:COMPUTERNAME value ultra-magnus-agent.ps1's own
            # result.json envelope records as its `host` field, captured independently here
            # since this job composes the sheet before that envelope is written. GPU and
            # scale are read from $verdict (the SAME gpu_playback_recon.eligibility line
            # already parsed above for the backend-availability gate), never re-probed --
            # [string] so an unset $verdict (e.g. this step run standalone in a test) yields
            # an empty string, never $null, which the composer renders as "unknown", never a
            # guessed real value.
            $contactSheetHostLabel = [string]$env:COMPUTERNAME
            $contactSheetGpuLabel = [string]$verdict.cudaBackendDescription
            $contactSheetScaleLabel = [string]$verdict.scale
            $composeArgs = @($contactSheetPyPrefixArgs) + @(
                $contactSheetComposerScriptPath,
                '--frames-dir', $contactSheetPubDir,
                '--sheet-out', $contactSheetSheetOut,
                '--stats-out', $contactSheetStatsOut,
                '--clip-id', $ClipId,
                '--host', $contactSheetHostLabel,
                '--gpu', $contactSheetGpuLabel,
                '--build-sha', $SourceCommit,
                '--backend', $contactSheetBackendLabel,
                '--scale', $contactSheetScaleLabel
            )
            # BLOCKER fix (r1d): quote every element -- see ConvertTo-AttrCudaQuotedProcessArgument's
            # own header for why an unquoted GPU description would silently split across argv.
            $composeArgs = @($composeArgs | ForEach-Object { ConvertTo-AttrCudaQuotedProcessArgument -Value $_ })
            try {
                $composeProc = Start-Process -FilePath $contactSheetPyExe -ArgumentList $composeArgs -PassThru -WindowStyle Hidden
                if (-not $composeProc.WaitForExit(60000)) {
                    # HARDENING (r1d, sol pre-review #2): same fix as the deps-probe above -- a
                    # bounded WaitForExit after Kill(), with the outcome folded into this leg's
                    # own marker rather than swallowed by an empty catch.
                    $composeStop = Stop-PresentMonCapture $composeProc
                    $contactSheetComposeMarker = 'CONTACT_SHEET_COMPOSE_UNAVAILABLE composer did not exit within 60s'
                    if (-not $composeStop.confirmedExited) {
                        $contactSheetComposeMarker += " (still running after Kill(): killError=$($composeStop.killError) waitError=$($composeStop.waitError))"
                    }
                } elseif ($composeProc.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $contactSheetSheetOut) -or -not (Test-Path -LiteralPath $contactSheetStatsOut)) {
                    $contactSheetComposeMarker = "CONTACT_SHEET_COMPOSE_UNAVAILABLE composer exited $($composeProc.ExitCode) or did not write its outputs"
                }
            } catch {
                $contactSheetComposeMarker = "CONTACT_SHEET_COMPOSE_UNAVAILABLE $($_.Exception.Message)"
            }
        }
    }
    if ($null -ne $contactSheetComposeMarker) {
        [void](Publish-AttrCudaText -Path (Join-Path $Pub 'contact-sheet\compose-status.txt') -Value $contactSheetComposeMarker)
    }
    if ($contactSheetOrphanNotes.Count -gt 0) {
        [void](Publish-AttrCudaText -Path (Join-Path $Pub 'contact-sheet\compose-warnings.txt') -Value ($contactSheetOrphanNotes -join "`n"))
    }
}
$files = Get-ChildItem -LiteralPath $Pub -Recurse -File | ForEach-Object { [ordered]@{ path=$_.FullName.Substring($Pub.Length + 1); sha256=(Get-Sha $_.FullName); bytes=$_.Length } }
Save-Json ([ordered]@{ schema='playback-attr-3-cuda-artifact-index.v1'; artifactRoot=$Pub; fixtureRehearsal=$FixtureRehearsal; files=$files }) (Join-Path $Pub 'artifact-index.json')
# The agent-visible result line says which kind of run this was, in the verb itself: the agent's
# outbox result.json carries stdout and nothing else, so a reader who never opens an artifact
# still cannot mistake a rehearsal for a measurement.
$resultVerb = if ($FixtureRehearsal) { 'FIXTURE_REHEARSAL_CAPTURED' } else { 'MEASUREMENT_CAPTURED' }
$cpuTimeResultField = if ($cpuTimeUnknown) { 'unknown' } else { $avgTime }
Write-Output "RESULT=$resultVerb FIXTURE_REHEARSAL=$FixtureRehearsal SOURCE=$SourceCommit CLIP=$ClipId ROWS=$($rows.Count) GPU_FRAMES=$gpuFramesTotal CPU_FRAMES=$($gpuSummary.cpuFrames) PRESENTMON_SAMPLES=$($pmRows.Count) CPU_TIME=$cpuTimeResultField CPU_UTILITY=$avgUtility PRESENTMON_STATUS=$presentMonStatus PRESENTMON_COVERAGE=$([math]::Round($presentMonCoverageFraction, 3)) NEW_FRAME_SWAPS=$($appSwapTelemetry.newFrameSwapCount) DISPLAY_ASLEEP_OVERRIDDEN=$displayAsleepOverridden $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
exit 0
} finally {
    if ($OwnerClipDir) {
        Close-AttrCudaOwnerFootageWorkspace -Handles $ownerViewHandles -Views @($ownerViews)
    }
    # CUDA-PERF-DISPLAY-WAKE-2: stop the periodic keep-alive first -- releases its background
    # Runspace -- before releasing the execution-state request itself, on every exit path from
    # the try above, including an early `exit N`. Stop-AttrCudaDisplayWakeKeepAlive tolerates a
    # $null handle, so this is safe even if the try above threw before Start- was reached.
    [void](Stop-AttrCudaDisplayWakeKeepAlive -Handle $displayWakeKeepAlive)
    # CUDA-PERF-DISPLAY-WAKE-1: released on every exit path from the try above, including an
    # early `exit N` -- never left held past this leg regardless of how it ended.
    [void](Stop-AttrCudaDisplayWake)
}
'@

# --- DUAL-VENUE-EVIDENCE-1: non-default variants of the template --------------------------------
# The DEFAULT arguments (bachelor / cuda / no Look Assist forcing) apply NO patch below and the
# only template differences are the tokens whose default expansion reproduces the text that was
# previously literal -- that is what keeps today's emitted job byte-identical (pinned by
# test_dual_venue_evidence.py). A variant (ultra-magnus, cpu backend, forced Look Assist) is the
# template with exact-text patches; every anchor must match EXACTLY ONCE, so a future edit to the
# template that moves one fails this generator loudly instead of silently emitting an unpatched job.
function Edit-DualVenueTemplate([string]$Text, [string]$Old, [string]$New) {
    $eol = if ($Text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $oldText = [regex]::Replace($Old, "\r?\n", $eol)
    $newText = [regex]::Replace($New, "\r?\n", $eol)
    $first = $Text.IndexOf($oldText, [StringComparison]::Ordinal)
    if ($first -lt 0) { throw "DUAL_VENUE_TEMPLATE_ANCHOR_MISSING the template no longer contains the variant anchor: $($Old.Split("`n")[0].Trim())" }
    if ($Text.IndexOf($oldText, $first + 1, [StringComparison]::Ordinal) -ge 0) { throw "DUAL_VENUE_TEMPLATE_ANCHOR_AMBIGUOUS the variant anchor occurs more than once: $($Old.Split("`n")[0].Trim())" }
    $Text.Substring(0, $first) + $newText + $Text.Substring($first + $oldText.Length)
}

# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 r2: an edit to the smoke runner's arguments is anchored on the ONE smoke command line (the `$cmd = "& ...` line), never on
# the whole expanded text. -AgentRoot (and any other substituted path) may spell an anchor text, so a whole-text match count changed with caller data and
# refused a legitimate leg. The refusals stay typed and fail closed: the line must exist exactly once, and $Old must occur exactly once on it.
function Edit-DualVenueSmokeCommand([string]$Text, [string]$Old, [string]$New, [string]$Code, [string]$Purpose) {
    $lines = [regex]::Matches($Text, '(?m)^[ \t]*\$cmd = "& [^\r\n]*')
    if ($lines.Count -ne 1) { throw "$Code the job template has no single smoke command line to $Purpose" }
    $line = $lines[0]
    $at = $line.Value.IndexOf($Old, [StringComparison]::Ordinal)
    if ($at -lt 0 -or $line.Value.IndexOf($Old, $at + 1, [StringComparison]::Ordinal) -ge 0) { throw "$Code the smoke command line has no single '$($Old.Trim())' site to $Purpose" }
    $edited = $line.Value.Substring(0, $at) + $New + $line.Value.Substring($at + $Old.Length)
    $Text.Substring(0, $line.Index) + $edited + $Text.Substring($line.Index + $line.Length)
}

# --- BACHELOR-CORE-PARTITION-AB-1: core-partition helpers ----------------------------------------
# The functions below are PURE except Get-CorePartitionTopology, Get-CorePartitionFeedHandleInfo and the two feed readers. The emitted
# job and its helper carry their source verbatim (Get-CorePartitionFunctionSource), so a test lifts
# the same definitions from this file by AST and feeds them fixtures.

# '0x' + 1..5 hex digits, non-zero -> [int64]. Throws CORE_PARTITION_MASK_FORMAT / CORE_PARTITION_MASK_ZERO.
# `\z`, not `$`: .NET `$` also matches before a final LF, and "0x00FFF`n" would then reach ToInt64's untyped FormatException (sol r2 A6).
function ConvertFrom-CorePartitionMask([string]$Mask, [string]$Label) {
    if ($Mask -notmatch '^0x[0-9A-Fa-f]{1,5}\z') { throw "CORE_PARTITION_MASK_FORMAT -$Label '$Mask' is not 0x followed by 1 to 5 hex digits" }
    $v = [Convert]::ToInt64($Mask.Substring(2), 16)
    if ($v -eq 0) { throw "CORE_PARTITION_MASK_ZERO -$Label is zero" }
    $v
}

# The generation-time rules, each a typed throw. Returns the parsed masks (0 = not given).
function Assert-CorePartitionArgs([string]$BenchMask, [string]$LoadMask, [int]$LoadThreads, [bool]$Telemetry, [string]$HelperMask) {
    $bench = if ($BenchMask) { ConvertFrom-CorePartitionMask $BenchMask 'BenchAffinityMask' } else { [int64]0 }
    $load = if ($LoadMask) { ConvertFrom-CorePartitionMask $LoadMask 'PartitionLoadMask' } else { [int64]0 }
    $helper = if ($HelperMask) { ConvertFrom-CorePartitionMask $HelperMask 'CorePartitionHelperMask' } else { [int64]0 }
    if ($load -ne 0 -and $bench -eq 0) { throw 'CORE_PARTITION_LOAD_NEEDS_BENCH -PartitionLoadMask needs -BenchAffinityMask (the load runs beside a pinned bench)' }
    if (($bench -band $load) -ne 0) { throw 'CORE_PARTITION_MASK_OVERLAP -BenchAffinityMask and -PartitionLoadMask share a CPU' }
    if ($load -ne 0 -and ($LoadThreads -lt 1 -or $LoadThreads -gt 16)) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads must be 1..16 with -PartitionLoadMask (got $LoadThreads)" }
    if ($load -eq 0 -and $LoadThreads -ne 0) { throw "CORE_PARTITION_LOAD_THREADS -PartitionLoadThreads $LoadThreads needs -PartitionLoadMask" }
    if (($bench -ne 0 -or $load -ne 0 -or $helper -ne 0) -and -not $Telemetry) { throw 'CORE_PARTITION_NEEDS_TELEMETRY -BenchAffinityMask/-PartitionLoadMask/-CorePartitionHelperMask need -CorePartitionTelemetry (an affinity nobody observes is never applied)' }
    if ($Telemetry -and $helper -eq 0) { throw 'CORE_PARTITION_NEEDS_HELPER_MASK -CorePartitionTelemetry needs -CorePartitionHelperMask (the helper must never run on the bench CPUs)' }
    if (($helper -band $bench) -ne 0) { throw 'CORE_PARTITION_HELPER_OVERLAP -CorePartitionHelperMask shares a CPU with -BenchAffinityMask' }
    [pscustomobject]@{ bench = $bench; load = $load; helper = $helper }
}

function Format-CorePartitionMask($Value) {
    if ($null -eq $Value) { return $null }
    '0x' + ([int64]$Value).ToString('X5')
}

# Copied (with attribution) from tools/profiling/dual-venue/Wait-VenueQuiet.ps1 Get-CoreTopology (:327-370), never imported:
# GetLogicalProcessorInformationEx(RelationAll) gives each physical core's EfficiencyClass and its logical processors. Map key 'a,b' is
# the \Processor Information instance name (NUMA node a, processor b when one group holds several nodes; group a, bit b otherwise).
function Get-CorePartitionTopology {
    $map = @{}
    try {
        if ([IntPtr]::Size -ne 8) { return @{ map = $map; reason = 'not a 64-bit process' } }
        Add-Type -Namespace MlvCorePartition -Name Cpu -MemberDefinition '[System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true)] public static extern bool GetLogicalProcessorInformationEx(int RelationshipType, System.IntPtr Buffer, ref uint ReturnedLength);'
        $len = [uint32]0
        [void][MlvCorePartition.Cpu]::GetLogicalProcessorInformationEx(0xFFFF, [IntPtr]::Zero, [ref]$len)
        if ($len -lt 40) { return @{ map = $map; reason = "GetLogicalProcessorInformationEx reported $len bytes" } }
        $m = [Runtime.InteropServices.Marshal]
        $buf = $m::AllocHGlobal([int]$len)
        try {
            if (-not [MlvCorePartition.Cpu]::GetLogicalProcessorInformationEx(0xFFFF, $buf, [ref]$len)) { return @{ map = $map; reason = 'GetLogicalProcessorInformationEx failed' } }
            $bg = @{}; $nd = @{}; $gs = @{}
            $o = 0
            while ($o + 8 -le $len) {
                $size = $m::ReadInt32($buf, $o + 4)
                if ($size -lt 8) { break }
                $rel = $m::ReadInt32($buf, $o)
                if (($rel -eq 0 -or $rel -eq 1) -and $size -ge 48) {
                    $gc = [int]$m::ReadInt16($buf, $o + 30); if ($gc -lt 1) { $gc = 1 }
                    for ($g = 0; $g -lt $gc; $g++) {
                        $at = $o + 32 + 16 * $g
                        $mask = $m::ReadInt64($buf, $at); $grp = [int]$m::ReadInt16($buf, $at + 8)
                        for ($bit = 0; $bit -lt 64; $bit++) {
                            if (-not (($mask -shr $bit) -band 1)) { continue }
                            if ($rel -eq 0) { $bg["$grp,$bit"] = [int]$m::ReadByte($buf, $o + 9); $gs[$grp] = $true }
                            else { $node = [int]$m::ReadInt32($buf, $o + 8); if (-not $nd.ContainsKey($node)) { $nd[$node] = @() }; $nd[$node] += ,@($grp, $bit) }
                        }
                    }
                }
                $o += $size
            }
            if ($bg.Count -eq 0) { return @{ map = $map; reason = 'GetLogicalProcessorInformationEx returned no cores' } }
            if ($nd.Count -gt 1 -and $gs.Count -eq 1) {
                foreach ($n in $nd.Keys) {
                    $ord = 0
                    foreach ($gb in @($nd[$n] | Sort-Object { $_[0] * 1000 + $_[1] })) { $map["$n,$ord"] = $bg["$($gb[0]),$($gb[1])"]; $ord++ }
                }
            } else { $map = $bg }
        } finally { $m::FreeHGlobal($buf) }
        return @{ map = $map; reason = $null }
    } catch { return @{ map = @{}; reason = [string]$_.Exception.Message } }
}

# PURE. $Map: 'g,b' -> EfficiencyClass (group-0 bits are mask bits). OK iff the host has two or more classes, every bench bit is a
# highest-class (P) CPU and every bit of each low mask is a lower-class (E) CPU. A bit the map does not hold fails it, never guessed.
function Test-CorePartitionMaskClass($Map, [int64]$BenchMask, [int64[]]$LowMasks) {
    $classes = @($Map.Values | ForEach-Object { [int]$_ } | Sort-Object -Unique)
    if ($classes.Count -lt 2) { return [pscustomobject]@{ ok = $false; reason = "topology-uniform ($($classes.Count) efficiency class(es))"; pMask = $null; eMask = $null } }
    $top = $classes[-1]
    $p = [int64]0; $e = [int64]0
    foreach ($k in $Map.Keys) {
        $parts = ([string]$k).Split(',')
        if ($parts.Count -ne 2 -or $parts[0] -ne '0') { continue }
        $bit = [int]$parts[1]
        if ($bit -ge 63) { continue }
        if ([int]$Map[$k] -eq $top) { $p = $p -bor ([int64]1 -shl $bit) } else { $e = $e -bor ([int64]1 -shl $bit) }
    }
    if ($BenchMask -ne 0 -and ($BenchMask -band (-bnot $p)) -ne 0) { return [pscustomobject]@{ ok = $false; reason = "bench-mask-not-all-p ($(Format-CorePartitionMask $BenchMask) vs P $(Format-CorePartitionMask $p))"; pMask = $p; eMask = $e } }
    foreach ($low in @($LowMasks)) {
        if ($low -ne 0 -and ($low -band (-bnot $e)) -ne 0) { return [pscustomobject]@{ ok = $false; reason = "low-mask-not-all-e ($(Format-CorePartitionMask $low) vs E $(Format-CorePartitionMask $e))"; pMask = $p; eMask = $e } }
    }
    [pscustomobject]@{ ok = $true; reason = $null; pMask = $p; eMask = $e }
}

# PURE. sol r6 CP-07: the ONE guarded parse for every number read from the helper's record or a feed mark. A JSON number (any .NET numeric type
# ConvertFrom-Json yields) or invariant-culture numeric text that fits $Kind ('int64': integral and in range; 'double': finite) is @{ ok = $true; value };
# $null is @{ ok = $true; value = $null }; anything else (other text, a flag, an object or array, a fraction for int64, out of range, NaN or infinite)
# is @{ ok = $false; value = $null }. It never throws.
function ConvertFrom-CorePartitionNumber($Value, [string]$Kind) {
    $no = @{ ok = $false; value = $null }
    if ($null -eq $Value) { return @{ ok = $true; value = $null } }
    try {
        $inv = [Globalization.CultureInfo]::InvariantCulture
        $isInt = ($Value -is [int] -or $Value -is [long] -or $Value -is [int16] -or $Value -is [byte] -or $Value -is [sbyte] -or $Value -is [uint16] -or $Value -is [uint32] -or $Value -is [uint64] -or $Value -is [decimal] -or $Value -is [Numerics.BigInteger])
        $isReal = ($Value -is [double] -or $Value -is [single])
        if ($Kind -eq 'int64') {
            $l = [int64]0
            if ($Value -is [string]) { if ([int64]::TryParse($Value, [Globalization.NumberStyles]::AllowLeadingSign, $inv, [ref]$l)) { return @{ ok = $true; value = $l } }; return $no }
            # an out-of-range BigInteger / UInt64 / decimal throws in the cast, which the catch turns into $no
            if ($isInt) { if ($Value -is [decimal] -and [decimal]::Truncate($Value) -ne $Value) { return $no }; return @{ ok = $true; value = [int64]$Value } }
            if ($isReal) { $d = [double]$Value; if ([double]::IsNaN($d) -or [double]::IsInfinity($d) -or [math]::Floor($d) -ne $d -or $d -lt -9223372036854775808.0 -or $d -ge 9223372036854775808.0) { return $no }; return @{ ok = $true; value = [int64]$d } }
            return $no
        }
        if ($Kind -eq 'double') {
            $d = 0.0
            if ($Value -is [string]) { if (-not [double]::TryParse($Value, [Globalization.NumberStyles]::Float, $inv, [ref]$d)) { return $no } }
            elseif ($isInt -or $isReal) { $d = [double]$Value }
            else { return $no }
            if ([double]::IsNaN($d) -or [double]::IsInfinity($d)) { return $no }
            return @{ ok = $true; value = $d }
        }
        $no
    } catch { $no }
}

# PURE. Effective clock = \Processor Information\Processor Frequency (MHz, the nominal base) x % Processor Performance / 100.
function Get-CorePartitionEffectiveMHz($FrequencyMHz, $PerformancePercent) {
    # sol r6 CP-07: both readings come from the helper's record; a non-number is no reading.
    $f = (ConvertFrom-CorePartitionNumber $FrequencyMHz 'double').value; $pp = (ConvertFrom-CorePartitionNumber $PerformancePercent 'double').value
    if ($null -eq $f -or $null -eq $pp) { return $null }
    if ($f -le 0 -or $pp -lt 0) { return $null }
    # sol r4 CP-03 (class): finite counter values can multiply past the double range; that is no clock reading.
    $v = $f * $pp / 100.0
    if ([double]::IsInfinity($v)) { return $null }
    $v
}

# PURE. HWiNFO adapter feed rows (the agent's ConvertFrom-HeavySlotFeedRows column rule: a data row starts with a digit and has 7+
# columns; 3 = package / hottest core C, 4 = package W, 5 / 6 = throttling "Yes"). @{ rows; why }: why = 'feed-unparseable' when a data
# row's 3 or 4 does not parse (rows $null), 'feed-no-rows-in-window' when none remain.
function ConvertFrom-CorePartitionFeedRows([string[]]$Lines) {
    $inv = [Globalization.CultureInfo]::InvariantCulture; $num = [Globalization.NumberStyles]::Float
    $recs = [Collections.Generic.List[object]]::new()
    foreach ($r in @($Lines)) {
        if ([string]::IsNullOrEmpty($r)) { continue }
        $c = $r.Split(',')
        if ($c.Count -lt 7 -or $c[0].Length -lt 1 -or -not [char]::IsDigit($c[0], 0)) { continue }
        $t = 0.0; $w = 0.0
        # sol r4 A4: NaN, Infinity and an overflowing 1e309 parse as doubles; none is a measured value.
        if (-not [double]::TryParse($c[3], $num, $inv, [ref]$t) -or [double]::IsNaN($t) -or [double]::IsInfinity($t)) { return @{ rows = $null; why = 'feed-unparseable' } }
        if (-not [double]::TryParse($c[4], $num, $inv, [ref]$w) -or [double]::IsNaN($w) -or [double]::IsInfinity($w)) { return @{ rows = $null; why = 'feed-unparseable' } }
        $recs.Add([pscustomobject]@{ c = $t; w = $w; thr = ($c[5].Trim() -eq 'Yes' -or $c[6].Trim() -eq 'Yes') })
    }
    if ($recs.Count -eq 0) { return @{ rows = $null; why = 'feed-no-rows-in-window' } }
    @{ rows = $recs.ToArray(); why = $null }
}

# PURE. sol r4 A3: the feed's text split into rows, without a last row the writer has not finished (no newline after it yet).
function Split-CorePartitionFeedLines([string]$Text) {
    $l = @($Text -split "`r?`n")
    if (-not $Text.EndsWith("`n")) { $l = @($l | Select-Object -SkipLast 1) }
    , $l
}

# PURE. sol r6 CP-09 (+ adversary r7 15b3bbf7 A1/A2): a feed mark's freshness on the monotonic clock only; no wall-clock time (read time, last-write
# stamp) takes part, so no clock step, however it is shaped, can make an old row look new. Each mark carries monoMs, the Stopwatch clock at its read.
# $RowAppended says (the caller proves it from the bytes) that a complete row was appended to the SAME file after $Base's read and before $Mark's,
# so the feed's newest row was written inside that monotonic span. Appended within a span of at most $StaleSec: fresh. Appended within a longer
# span: unprovable (the row may be older than the limit). Nothing appended over a longer span: stale. No usable monotonic time, a span that runs
# backwards, or nothing appended over a short span proves nothing. $null = fresh, else feed-freshness-unverified / feed-stale.
# r10 B2 (sol r9 B2 = adversary r9 8cf7e883 A2): $Mark's end of the span is the time its read COMPLETED (doneMs), not the stamp taken before its
# Length and read (monoMs), so a read delayed after its stamp counts that delay against freshness; a mark without doneMs proves nothing.
function Test-CorePartitionFeedFresh($Base, $Mark, [double]$StaleSec, [bool]$RowAppended) {
    if ($null -eq $Base -or $null -eq $Mark -or -not $Base.exists -or -not $Mark.exists) { return 'feed-freshness-unverified' }
    $b0 = (ConvertFrom-CorePartitionNumber $Base.monoMs 'int64').value; $m0 = (ConvertFrom-CorePartitionNumber $Mark.doneMs 'int64').value
    $m1 = (ConvertFrom-CorePartitionNumber $Mark.monoMs 'int64').value
    if ($null -eq $m1 -or ($null -ne $m0 -and $m0 -lt $m1)) { return 'feed-freshness-unverified' }
    if ($null -eq $b0 -or $null -eq $m0 -or $m0 -lt $b0) { return 'feed-freshness-unverified' }
    $spanSec = ($m0 - $b0) / 1000.0
    if (-not $RowAppended) { if ($spanSec -gt $StaleSec) { return 'feed-stale' }; return 'feed-freshness-unverified' }
    if ($spanSec -gt $StaleSec) { return 'feed-freshness-unverified' }
    $null
}

# PURE. adversary r7 (15b3bbf7) A2: whether the start mark's newest complete DATA row (the start temperature's row) was appended to the same file
# after the pre-helper read ($Base): both marks are the same file (file id and creation time; a replaced file proves no write of its rows) and the
# newline that ends that row sits at or after $Base's length (byte offset), i.e. it was written after that read. adversary r7 (6fac125a) A2: a bare
# newline or a header line appended after the read is no data row, so the day-old row before it stays unproven. A data row is
# ConvertFrom-CorePartitionFeedRows's (starts with a digit, 7+ columns).
# r9 (Dot 2 = adversary r8 aeacec83 A2): the row's offset is counted forward from the mark's beforeOffset over the bytes actually read, and only
# when Test-CorePartitionFeedMarkAccounted accepts both marks; a stat length the read did not reach is never a position.
function Test-CorePartitionFeedRowAfter($Base, $Start) {
    if ($null -eq $Base -or $null -eq $Start -or -not $Base.exists -or -not $Start.exists) { return $false }
    if ([string]$Base.fileId -ne [string]$Start.fileId -or [string]$Base.created -ne [string]$Start.created) { return $false }
    if ($Base.shortRead -or (Test-CorePartitionFeedMarkAccounted $Start)) { return $false }
    $bl = (ConvertFrom-CorePartitionNumber $Base.length 'int64').value; $so = (ConvertFrom-CorePartitionNumber $Start.beforeOffset 'int64').value
    if ($null -eq $bl -or $null -eq $so) { return $false }
    # the last element is the text after the final newline (an unfinished row, or empty); only the lines before it are complete
    $lines = ([string]$Start.before).Split("`n")
    for ($k = $lines.Count - 2; $k -ge 0; $k--) {
        $c = $lines[$k].TrimEnd("`r").Split(',')
        if ($c.Count -ge 7 -and $c[0].Length -ge 1 -and [char]::IsDigit($c[0], 0)) {
            # adversary r8 (e1ce216c) A2: the row's FIRST byte, not its ending newline, must sit at or after $Base's length; a newline that only
            # completes a row already (partly) there at the pre-helper read proves no new data
            $rowAt = $so + $(if ($k -gt 0) { [Text.Encoding]::UTF8.GetByteCount(($lines[0..($k - 1)]) -join "`n") + 1 } else { 0 })
            return ($rowAt -ge $bl)
        }
    }
    $false
}

# PURE. r9 (Dot 2 = adversary r8 aeacec83 A2): $null when a start mark's text is exactly the bytes its read returned: $Mark.before starts at byte
# $Mark.beforeOffset and ends at $Mark.length, which the reader sets to the end of the bytes it read (never the stat length). A read that returned
# fewer bytes than the file's length promised (the file truncated under it) is feed-short-read; a mark whose text and offsets do not add up, or
# that carries no beforeOffset, is feed-mark-torn. Never throws.
function Test-CorePartitionFeedMarkAccounted($Mark) {
    try {
        if ($null -eq $Mark -or -not $Mark.exists) { return 'feed-missing' }
        if ($Mark.shortRead) { return 'feed-short-read' }
        $so = (ConvertFrom-CorePartitionNumber $Mark.beforeOffset 'int64').value; $ml = (ConvertFrom-CorePartitionNumber $Mark.length 'int64').value
        if ($null -eq $so -or $null -eq $ml -or $so -lt 0 -or ($so + [Text.Encoding]::UTF8.GetByteCount([string]$Mark.before)) -ne $ml) { return 'feed-mark-torn' }
        $null
    } catch { 'feed-mark-torn' }
}

# PURE. The feed rows appended between the launch mark and the end mark, plus the newest row before the launch (the start temperature).
# $Start / $End: @{ exists; length; monoMs; readUtcTicks; lastWriteUtcTicks; before (text ending at the start offset, start mark only); window
# (text from the start offset, end mark only); windowStartsMidRow }. $Base is the pre-helper mark, the start mark's freshness baseline (sol r6
# CP-09; the end mark's is the start mark). Returns every field, a null always with a typed reason in reasons.
# r10 B2 (sol r9 B2 = adversary r9 8cf7e883 A2): $WindowEndMs is the measured window's end on the monotonic clock (the job's smoke-end reading).
# Every window row was appended before the end read completed ($End.doneMs), so the window's rows are the measured window's only when that read
# completed within $SlackMs (the declared slack, 2000 ms) of the window's end; a later read (a delayed job) may hold rows written after the run:
# feed-read-after-window. No window end is feed-window-end-unknown.
# r11 B1 (sol r10 B1 = key3 r10, CP-FEED-END-ANCHOR): the job stamps $WindowEndMs as soon as the smoke call returns, but a stall before that stamp
# still moves it late, so it is cross-checked against independent evidence: $AppAliveMs, the measured app's last poll the helper saw it alive in,
# on the same monotonic base (Get-CorePartitionAppAliveMonoMs; the earliest the app can have exited, adversary r11 5f75e044 A1: never the poll
# that saw it gone, which a descheduled helper makes late). A window end more than $EndLagSlackMs (the declared slack for the runner's own
# post-exit work, 10000 ms) after it is feed-window-end-late; no such evidence is feed-window-end-unverified. Either way no window row is published.
# r13c (HUB RULING 20261028T0021Z, CP-FEED-START-ANCHOR rule (a)): $StartAnchor, when given, is the verified playback start on the job's
# monotonic clock (Get-CorePartitionPlaybackStart's startMonoMs with the launch clock pair and skew); the window's rows are only those sampled
# at or after it (Select-CorePartitionFeedRowsFromStart, its refusal typed on every window field), and startExcludedRows counts the rest.
function Get-CorePartitionFeedSummary($Start, $End, [double]$StaleSec, $Base = $null, $WindowEndMs = $null, [double]$SlackMs = 2000, $AppAliveMs = $null, [double]$EndLagSlackMs = 10000, $StartAnchor = $null) {
    $s = [ordered]@{ rows = $null; pkgWattsMean = $null; pkgWattsMax = $null; pkgTempCMean = $null; pkgTempCMax = $null; pkgThrottledRows = $null; pkgTempCAtStart = $null; startExcludedRows = $null; reasons = [ordered]@{} }
    $windowFields = @('rows', 'pkgWattsMean', 'pkgWattsMax', 'pkgTempCMean', 'pkgTempCMax', 'pkgThrottledRows')
    $code = $null
    # sol r6 CP-07 (class): the marks' numbers go through the one guarded parse as well
    $sl = $null; $el = $null; $sc = $null; $ec = $null
    if ($null -ne $Start -and $null -ne $End) { $sl = ConvertFrom-CorePartitionNumber $Start.length 'int64'; $el = ConvertFrom-CorePartitionNumber $End.length 'int64'; $sc = ConvertFrom-CorePartitionNumber $Start.created 'int64'; $ec = ConvertFrom-CorePartitionNumber $End.created 'int64' }
    if ($null -eq $Start -or $null -eq $End) { $code = 'feed-mark-missing' }
    elseif (-not $Start.exists -or -not $End.exists) { $code = 'feed-missing' }
    # r9 (Dot 2): a read that returned fewer bytes than the file's length promised is no position for either end of the window
    elseif ($Start.shortRead -or $End.shortRead) { $code = 'feed-short-read' }
    elseif (-not ($sl.ok -and $el.ok -and $sc.ok -and $ec.ok)) { $code = 'feed-mark-malformed' }
    elseif ($el.value -lt $sl.value) { $code = 'feed-rotated' }
    # Adversary r2 A3/A4: a replaced file (new creation time, or different bytes just before the start offset) or a window larger than the read cap is no evidence.
    # sol r4 CP-04: the creation time and file id are each mark's opened handle's; one mark without them, or a mismatch, is a different file.
    elseif (($Start.created -or $End.created) -and $sc.value -ne $ec.value) { $code = 'feed-replaced' }
    elseif (($Start.fileId -or $End.fileId) -and [string]$Start.fileId -ne [string]$End.fileId) { $code = 'feed-replaced' }
    elseif ($End.replaced) { $code = 'feed-replaced' }
    elseif ($End.truncated) { $code = 'feed-window-truncated' }
    if ($null -eq $code) {
        $we = (ConvertFrom-CorePartitionNumber $WindowEndMs 'double').value; $ed = (ConvertFrom-CorePartitionNumber $End.doneMs 'double').value
        $ag = (ConvertFrom-CorePartitionNumber $AppAliveMs 'double').value
        # an end read without a usable completion time is refused below by Test-CorePartitionFeedFresh (feed-freshness-unverified)
        if ($null -eq $we) { $code = 'feed-window-end-unknown' }
        elseif ($null -eq $ag) { $code = 'feed-window-end-unverified' }
        elseif ($we - $ag -gt $EndLagSlackMs) { $code = 'feed-window-end-late' }
        elseif ($null -ne $ed -and $ed - $we -gt $SlackMs) { $code = 'feed-read-after-window' }
    }
    if ($null -eq $code) {
        $lines = Split-CorePartitionFeedLines ([string]$End.window)
        if ($End.windowStartsMidRow) { $lines = @($lines | Select-Object -Skip 1) }
        # r13c (rule (a)): only the rows sampled at or after the verified playback start
        $selWhy = $null
        if ($null -ne $StartAnchor) { $sel = Select-CorePartitionFeedRowsFromStart $lines $StartAnchor $End.doneMs; $selWhy = $sel.why; $s.startExcludedRows = $sel.excluded; $lines = @($sel.lines) }
        $parsed = ConvertFrom-CorePartitionFeedRows $lines
        if ($selWhy) { $code = $selWhy }
        elseif ($null -eq $parsed.rows) { $code = $parsed.why }
        # sol r6 CP-09 (was wall-clock ageSec, which a clock step shrinks): every window row is a complete row appended to the same file after the
        # start mark's read, so the end mark is fresh on the monotonic clock when that span is at most the limit.
        else { $code = Test-CorePartitionFeedFresh $Start $End $StaleSec $true }
        if ($null -eq $code) {
            $rows = @($parsed.rows)
            $wm = [double]($rows | Measure-Object -Property w -Average).Average
            $tm = [double]($rows | Measure-Object -Property c -Average).Average
            # sol r4 CP-03: every row is finite, but two 1e308 rows still sum to Infinity; a non-finite mean is no measured value.
            if ([double]::IsNaN($wm) -or [double]::IsInfinity($wm) -or [double]::IsNaN($tm) -or [double]::IsInfinity($tm)) { $code = 'feed-aggregate-non-finite' }
            else {
                $s.rows = $rows.Count
                $s.pkgWattsMean = [math]::Round($wm, 2)
                $s.pkgWattsMax = [double]($rows | Measure-Object -Property w -Maximum).Maximum
                $s.pkgTempCMean = [math]::Round($tm, 2)
                $s.pkgTempCMax = [double]($rows | Measure-Object -Property c -Maximum).Maximum
                $s.pkgThrottledRows = @($rows | Where-Object { $_.thr }).Count
            }
        }
    }
    if ($null -ne $code) { foreach ($f in $windowFields) { $s.reasons[$f] = $code } }
    $startCode = $null
    if ($null -eq $Start -or -not $Start.exists) { $startCode = 'feed-missing' }
    # r9 (Dot 2 = adversary r8 aeacec83 A2): the start row's offset needs a start mark whose text is exactly the bytes read, and a pre-helper mark
    # that was read whole; a short or torn read is a typed not-ready, never a position
    elseif ($null -ne $Base -and $Base.shortRead) { $startCode = 'feed-short-read' }
    else {
        $startCode = Test-CorePartitionFeedMarkAccounted $Start
        # sol r6 CP-09: the start mark is fresh on the monotonic clock from the pre-helper mark ($Base), its newest row appended after that read.
        if ($null -eq $startCode) { $startCode = Test-CorePartitionFeedFresh $Base $Start $StaleSec (Test-CorePartitionFeedRowAfter $Base $Start) }
        if ($null -eq $startCode) {
            $bp = ConvertFrom-CorePartitionFeedRows (Split-CorePartitionFeedLines ([string]$Start.before))
            if ($null -eq $bp.rows) { $startCode = $bp.why } else { $s.pkgTempCAtStart = [double]@($bp.rows)[-1].c }
        }
    }
    if ($null -ne $startCode) { $s.reasons['pkgTempCAtStart'] = $startCode }
    $s
}

# PURE. Over the helper's samples taken while the measured app was alive: mean effective MHz of the P and E CPUs and the fraction of
# P-CPU readings whose Parking Status is non-zero. $Samples: @{ app; m; inst = @('0,0', ...); freq = @(); perf = @(); park = @() } each.
# r9 (Dot 4 = adversary r8 aeacec83 A4): with $AliveMs (the helper's monotonic ms at the last poll that saw the measured app alive) a sample counts
# only when its own monotonic stamp m parses and is at or before it, so a sample taken after the app exited (before the next poll saw it gone)
# is not the app's. The residual endpoint error is the gap from that poll to the one that saw it gone (core-partition.json measured.endpointErrorBoundMs).
function Get-CorePartitionCounterSummary($Samples, [int64]$PMask, [int64]$EMask, $AliveMs = $null) {
    $pm = [Collections.Generic.List[double]]::new(); $em = [Collections.Generic.List[double]]::new()
    $pk = 0; $pn = 0; $n = 0
    foreach ($smp in @($Samples)) {
        # sol r6 CP-07 (class): the app tag is a JSON flag; text such as "false" is no tag (it would cast to true).
        if ($null -eq $smp -or $smp.app -isnot [bool] -or -not $smp.app) { continue }
        if ($null -ne $AliveMs) { $sm = (ConvertFrom-CorePartitionNumber $smp.m 'double').value; if ($null -eq $sm -or $sm -gt $AliveMs) { continue } }
        $n++
        $inst = @($smp.inst)
        for ($i = 0; $i -lt $inst.Count; $i++) {
            $parts = ([string]$inst[$i]).Split(',')
            if ($parts.Count -ne 2 -or $parts[0] -ne '0' -or $parts[1] -notmatch '^\d+$') { continue }
            # sol r6 CP-07: the CPU number through the one guarded parse (an [int] cast threw past 2^31); a group-0 mask holds bits 0..62
            $bi = (ConvertFrom-CorePartitionNumber $parts[1] 'int64').value
            if ($null -eq $bi -or $bi -gt 62) { continue }
            $bit = [int64]1 -shl [int]$bi
            $mhz = Get-CorePartitionEffectiveMHz @($smp.freq)[$i] @($smp.perf)[$i]
            if (($PMask -band $bit) -ne 0) {
                if ($null -ne $mhz) { $pm.Add($mhz) }
                $park = (ConvertFrom-CorePartitionNumber @($smp.park)[$i] 'double').value
                if ($null -ne $park) { $pn++; if ($park -ne 0) { $pk++ } }
            } elseif (($EMask -band $bit) -ne 0) {
                if ($null -ne $mhz) { $em.Add($mhz) }
            }
        }
    }
    # sol r4 CP-03 (class): finite readings that sum past the double range give no mean (null, named in nonFinite).
    $nonFinite = [Collections.Generic.List[string]]::new()
    $pMean = $null; $eMean = $null
    if ($pm.Count -gt 0) { $v = [double]($pm | Measure-Object -Average).Average; if ([double]::IsInfinity($v) -or [double]::IsNaN($v)) { $nonFinite.Add('pcoreMHzMean') } else { $pMean = [math]::Round($v, 1) } }
    if ($em.Count -gt 0) { $v = [double]($em | Measure-Object -Average).Average; if ([double]::IsInfinity($v) -or [double]::IsNaN($v)) { $nonFinite.Add('ecoreMHzMean') } else { $eMean = [math]::Round($v, 1) } }
    [pscustomobject]@{
        appSamples = $n
        pcoreMHzMean = $pMean
        ecoreMHzMean = $eMean
        pcoreParkedSampleFraction = $(if ($pn -gt 0) { [math]::Round($pk / [double]$pn, 4) } else { $null })
        nonFinite = $nonFinite.ToArray()
    }
}

# PURE. The measured session's worker count from the app's own playback_smoke.start line (the last one in the log).
function Get-CorePartitionWorkerThreads([string]$LogText) {
    if ([string]::IsNullOrEmpty($LogText)) { return @{ value = $null; why = 'run-log-missing' } }
    $ms = [regex]::Matches($LogText, 'playback_smoke\.start [^\r\n]*?\bworker_threads=(\d+)')
    if ($ms.Count -eq 0) { return @{ value = $null; why = 'worker-threads-line-missing' } }
    @{ value = [int]$ms[$ms.Count - 1].Groups[1].Value; why = $null }
}

# PURE. sol r3 CP-01: a helper reason is never replaced; a later one is appended to the first ('first+later').
function Join-CorePartitionWhy([string]$First, [string]$Later) {
    if (-not $First) { return $Later }
    if (-not $Later) { return $First }
    "$First+$Later"
}

# PURE. opus H2 (CORE-PARTITION-FEED-NOT-READY-REASON-1) + sol r4 A1: a helper not ready at launch started its load inside the window, so no feed
# field is evidence, in core-partition.json or in the summary: each is null and its reason names helper-not-ready-at-launch first. Idempotent.
function Get-CorePartitionReadyFeed($Feed, [bool]$NotReady) {
    if (-not $NotReady) { return $Feed }
    $s = [ordered]@{}; $why = [ordered]@{}
    if ($null -ne $Feed -and $null -ne $Feed.reasons) { foreach ($k in $Feed.reasons.Keys) { $why[$k] = $Feed.reasons[$k] } }
    foreach ($f in @('rows', 'pkgWattsMean', 'pkgWattsMax', 'pkgTempCMean', 'pkgTempCMax', 'pkgThrottledRows', 'pkgTempCAtStart')) {
        $s[$f] = $null
        if (-not ([string]$why[$f]).StartsWith('helper-not-ready-at-launch')) { $why[$f] = Join-CorePartitionWhy 'helper-not-ready-at-launch' ([string]$why[$f]) }
    }
    $s.reasons = $why
    $s
}

# PURE. r11 B1 (CP-FEED-END-ANCHOR): the earliest the measured app can have exited, on the job's monotonic base (Get-CorePartitionMonoMs, the
# shared Stopwatch clock): the helper's Stopwatch origin on that clock (monoBaseMs, read just before its Stopwatch starts, so it can only be early,
# which makes the window end look later, never earlier) plus the app's aliveMs, the last poll that saw it alive. adversary r11 (5f75e044) A1: not
# its goneMs, the poll that saw it gone, which a helper descheduled after the exit moves as late as a stalled job's end stamp. adversary r11
# (4078c9a7) A1: the aliveMs is the measured-app verdict's ($AppVerdict, Test-CorePartitionMeasuredApp accepted: the runner's pid inside its
# launch window, its exit observed within the endpoint bound, no overlap, clocks within tolerance), never the helper's pid-only app binding, which a
# later instance reusing the pid satisfies. $null when the verdict refused, or the record or a number is missing, so the feed window end is
# unverified. Never throws.
function Get-CorePartitionAppAliveMonoMs($Helper, $AppVerdict) {
    try {
        if ($null -eq $Helper -or $null -eq $AppVerdict -or $AppVerdict.why) { return $null }
        $am = (ConvertFrom-CorePartitionNumber $AppVerdict.aliveMs 'int64').value; $mb = (ConvertFrom-CorePartitionNumber $Helper.monoBaseMs 'double').value
        if ($null -eq $am -or $null -eq $mb -or $am -lt 0 -or $mb -lt 0) { return $null }
        $mb + $am
    } catch { $null }
}

# PURE. r13 (Dot 6452868627, CP-FEED-START-ANCHOR): the window opens at the start mark, before the smoke launches the app, loads the clip and
# settles, so every row of that startup is averaged into the playback means (a 60 s pause at 10 W / 30 C before 30 s at 100 W / 80 C reads
# 40 W / 46.67 C). The playback start is the measured session's own playback_smoke.start line (Get-MeasuredSmokeSessionId's rule: the
# playback_smoke.measured_session marker, else the first playback_smoke.summary session), stamped by the app's log sink in UTC with ms
# (CrashForensics.cpp writeLogLine: "[<ISODateWithMs UTC>] [level] [thread] message"). gapMs is that start on the job's monotonic clock less the start
# mark's read: $LaunchMonoMs + (stamp - $LaunchUtcTicks) - $StartMarkMonoMs, the wall span converted at the launch's own clock pair. The wall clock
# can drift from the monotonic one by up to $ClockSkewMs (Get-CorePartitionClockSkewMs) over the job. No session, no start line, an unparseable
# stamp, an unknown skew or clock read, or a start before the window opened (beyond the skew) is feed-window-start-unverified. Returns @{ why;
# gapMs; gapMonoMaxMs; stampDisagreeMs; playbackStartUtcTicks; session; startMonoMs }; gapMs is reported whenever it is computable, refused or
# not. Never throws.
# r13c (HUB RULING 20261028T0021Z, rule (a)): a trusted start is the window's START, not a bound on it: startMonoMs (the start mark's read plus
# gapMs, on the job's monotonic clock) is the anchor Get-CorePartitionFeedSummary excludes every earlier feed row by. A late start is no refusal
# (the r13 slack and its feed-window-start-late are retired: the venue logs of 2026-10-27, 95ccf29f / 705ca6f7, put 23.6 s / 23.0 s between the
# app's first log line and playback_smoke.start, so every real run was refused); the gap is telemetry.
# r13b (adversary r13 028f4619 A1): the stamp is one wall-clock read, and a step that comes and goes between two skew samples (the job's three, the
# helper's 200 ms polls) is never sampled, so a 60000 ms startup could read as 3000 ms. The stamp is therefore trusted only when the app's own
# MONOTONIC clock agrees with it: the same session's playback_smoke.summary line carries elapsed_ms, measured on QPC (mlv_stage_timing_now) from
# the instant the start line was logged, so its stamp less the start stamp must equal elapsed_ms within $ClockSkewMs plus $StampToleranceMs
# (250 ms: the code between each clock read and its log write; the venue logs of 2026-10-27 agree within 0.2 ms). A step on either line, or a
# session without a summary or elapsed_ms, is feed-window-start-unverified, with the disagreement published (stampDisagreeMs). On the job's own
# monotonic clock alone the summary was logged before the smoke returned ($WindowEndMonoMs), so the playback started no later than $WindowEndMonoMs
# less elapsed_ms: gapMonoMaxMs, the start gap's clock-proof ceiling (it also holds the app's teardown, so it is published, not bounded). A stamped
# gap past that ceiling (beyond the same tolerance) is the clocks disagreeing too: feed-window-start-unverified. No window end is unverified.
# adversary r13b (82510ec1) A1: an excursion that covers BOTH stamps (and that no poll sampled) keeps them consistent with elapsed_ms, so the
# ceiling itself is bounded too: it is the start gap plus the teardown after the summary (the app's post-summary work, 2.4 s and 9.1 s to the last
# log line in the 2026-10-27 venue logs 705ca6f7 / 95ccf29f, plus the runner's post-exit work, which the END bound allows up to 10000 ms).
# r13c (rule (a)): so a ceiling more than $TeardownSlackMs (20000 ms) past the stamped gap means the stamps put the start earlier than the
# monotonic clock allows by more than any teardown: feed-window-start-unverified (an anchor that early would let startup rows in). LIMIT: an
# unsampled excursion can still move the anchor up to $TeardownSlackMs less the real teardown earlier.
function Get-CorePartitionPlaybackStart([string]$LogText, $LaunchUtcTicks, $LaunchMonoMs, $StartMarkMonoMs, $ClockSkewMs, $WindowEndMonoMs = $null, [double]$StampToleranceMs = 250, [double]$TeardownSlackMs = 20000) {
    $r = [ordered]@{ why = 'feed-window-start-unverified'; gapMs = $null; gapMonoMaxMs = $null; stampDisagreeMs = $null; playbackStartUtcTicks = $null; session = $null; startMonoMs = $null }
    try {
        if ([string]::IsNullOrEmpty($LogText)) { return $r }
        $lines = @($LogText -split "`r?`n")
        $sid = $null
        # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r5 (Grok G5 sibling): the selectors count a marker only where it STARTS the record body
        # (the $script:DvRecordStart rule), so a marker inside another record's text never picks the session
        $recordStart = '^(?:\[[^\]]*\] ){0,3}'
        # r10 (sol r9 B1 class sweep): the WHOLE id token, one plain decimal [0-9]+; a malformed one is no session (never its numeric prefix)
        # r11 (r10 adversary A1 sibling): the FIRST record starting with the marker's (else the summary's) name is read whole or is the empty token (no session)
        # r11 pass 11 (A3 sibling): the marker names the word id once, the summary the word session once
        # r12 (r12 adversary B1 + B3 siblings): counted in the record body only (a readable Qt location cut, any other ` (` tail -1), ASCII name characters
        $wc = { param([string]$x, [string]$w) $p = [regex]::Matches($x, ' \('); $o = $(if ($p.Count -gt 0) { $p[0].Index } else { -1 }); if ($o -ge 0 -and $x.Substring($o) -cmatch '^ \([0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)? -> [0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)?\)"' -and $x.Substring(0, $o) -cmatch '(?:^(?=.{0,96}$)| (?=.{0,95}$))gui_fps_status_text="Playback: [0-9]+(?:\.[0-9])? fps$') { $o = $(if ($p.Count -gt 1) { $p[1].Index } else { -1 }) }; if ($o -ge 0) { if ($x.Substring($o) -cnotmatch '^ \(.+:(?:[0-9]+|%2)\)$') { return -1 }; $x = $x.Substring(0, $o) }; [regex]::Matches($x, '(?<!(?-i:[A-Za-z0-9_]))' + $w + '(?!(?-i:[A-Za-z0-9_]))', 'IgnoreCase, CultureInvariant').Count }
        foreach ($ln in $lines) { if ([regex]::IsMatch($ln, ($recordStart + 'playback_smoke\.measured_session(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant')) { $mm = [regex]::Match($ln, $recordStart + 'playback_smoke\.measured_session id=(\S*)'); $sid = $(if ($mm.Success -and (& $wc $ln 'id') -eq 1 -and (& $wc $ln 'session') -eq 0) { $mm.Groups[1].Value } else { '' }); break } }
        if ($null -eq $sid) { foreach ($ln in $lines) { if ([regex]::IsMatch($ln, ($recordStart + 'playback_smoke\.summary(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant')) { $mm = [regex]::Match($ln, $recordStart + 'playback_smoke\.summary session=(\S*)'); $sid = $(if ($mm.Success -and (& $wc $ln 'session') -eq 1) { $mm.Groups[1].Value } else { '' }); break } } }
        if ($null -eq $sid -or $sid -cnotmatch '^[0-9]+$') { return $r }
        $r.session = [int64]$sid
        $stamp = $null
        # r18 (r18 adversary A2 sibling): the start record is read whole (the word session once in its body), else it is no start stamp, never this session's
        foreach ($ln in $lines) { $mm = [regex]::Match($ln, '^\[(?<ts>[^\]]+)\] \[[^\]]*\] \[[^\]]*\] playback_smoke\.start session=' + $sid + '(\s|$)'); if ($mm.Success) { if ((& $wc $ln 'session') -eq 1) { $stamp = $mm.Groups['ts'].Value }; break } }
        if ($null -eq $stamp) { return $r }
        $pt = [DateTime]::MinValue
        if (-not [DateTime]::TryParse($stamp, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$pt)) { return $r }
        $r.playbackStartUtcTicks = [int64]$pt.Ticks
        $lt = (ConvertFrom-CorePartitionNumber $LaunchUtcTicks 'int64').value; $lm = (ConvertFrom-CorePartitionNumber $LaunchMonoMs 'double').value
        $sm = (ConvertFrom-CorePartitionNumber $StartMarkMonoMs 'double').value; $sk = (ConvertFrom-CorePartitionNumber $ClockSkewMs 'double').value
        if ($null -eq $lt -or $lt -le 0 -or $null -eq $lm -or $null -eq $sm -or $null -eq $sk -or $sk -lt 0 -or $lm -lt $sm) { return $r }
        $gap = $lm + ($r.playbackStartUtcTicks - $lt) / 1e4 - $sm
        if ([double]::IsNaN($gap) -or [double]::IsInfinity($gap)) { return $r }
        $r.gapMs = [math]::Round($gap, 1)
        if ($gap + $sk -lt 0) { return $r }
        # r13b A1: the same session's summary stamp and its monotonic elapsed_ms (the first summary line for the session)
        $sumStamp = $null; $sumElapsed = $null
        foreach ($ln in $lines) { $mm = [regex]::Match($ln, '^\[(?<ts>[^\]]+)\] \[[^\]]*\] \[[^\]]*\] playback_smoke\.summary session=' + $sid + '\s[^\r\n]*?\belapsed_ms=(?<e>\d+(?:\.\d+)?)(\s|$)'); if ($mm.Success) { $sumStamp = $mm.Groups['ts'].Value; $sumElapsed = $mm.Groups['e'].Value; break } }
        if ($null -eq $sumStamp) { return $r }
        $st = [DateTime]::MinValue; $el = 0.0
        if (-not [DateTime]::TryParse($sumStamp, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$st)) { return $r }
        if (-not [double]::TryParse($sumElapsed, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$el) -or [double]::IsInfinity($el)) { return $r }
        $tol = $sk + [math]::Max(0.0, $StampToleranceMs)
        $disagree = [math]::Abs(($st.Ticks - $r.playbackStartUtcTicks) / 1e4 - $el)
        $r.stampDisagreeMs = [math]::Round($disagree, 1)
        if ($disagree -gt $tol) { return $r }
        $we = (ConvertFrom-CorePartitionNumber $WindowEndMonoMs 'double').value
        if ($null -eq $we) { return $r }
        $ceiling = $we - $el - $sm
        $r.gapMonoMaxMs = [math]::Round($ceiling, 1)
        if ($gap -gt $ceiling + $tol) { return $r }
        # adversary r13b A1 (r13c: against the stamped gap, not a slack): the clock-proof bound
        if ($ceiling - $gap -gt [math]::Max(0.0, $TeardownSlackMs)) { return $r }
        $r.startMonoMs = $sm + $gap
        $r.why = $null
        $r
    } catch { $r }
}

# PURE. r13c (HUB RULING 20261028T0021Z, CP-FEED-START-ANCHOR rule (a)): the feed window's data rows that were sampled at or after the playback
# start. Each row carries the HWiNFO sampler's own stamp, Date and Time in local time (d.M.yyyy and H:m:s with or without .fff, the CSV the
# adapter writes, minutes and seconds not zero-padded); it is placed on the job's monotonic clock exactly as the playback start is, at the measured launch's clock pair
# ($Anchor.launchUtcTicks / launchMonoMs), and the comparison is made there: a row counts only at or after $Anchor.startMonoMs plus twice
# $Anchor.skewMs (the wall clock's measured drift, on each stamp, so a row the drift could have moved past the start is excluded). Every
# window row was appended before the end read completed ($ReadDoneMs), so a row placed past it (beyond the skew plus $StampResolutionMs) is a
# stamp that does not map onto the job's clock (another time zone, a clock step): feed-row-stamp-unverified; a data row whose stamp does not
# parse is feed-row-stamp-unparseable; no anchor or end read is feed-window-start-unverified. Lines that are not data rows (the header, an empty
# line) are dropped. Returns @{ lines; excluded; why }: lines empty and excluded $null on a refusal. Never throws.
# adversary r13d (73da8085) A1: a local stamp names one instant only when $Zone (default the machine's) marks it neither ambiguous (the repeated
# hour after a fall-back: a row sampled in the first copy reads as the second, up to an hour late, into playback) nor invalid (the hour skipped by
# a spring-forward): either is feed-row-stamp-ambiguous. LIMIT: a run whose window crosses a fall-back hour publishes no window.
function Select-CorePartitionFeedRowsFromStart([string[]]$Lines, $Anchor, $ReadDoneMs, [double]$StampResolutionMs = 1000, $Zone = $null) {
    $no = { param($w) @{ lines = @(); excluded = $null; why = $w } }
    try {
        if ($null -eq $Anchor) { return & $no 'feed-window-start-unverified' }
        $p = (ConvertFrom-CorePartitionNumber $Anchor.startMonoMs 'double').value; $lt = (ConvertFrom-CorePartitionNumber $Anchor.launchUtcTicks 'int64').value
        $lm = (ConvertFrom-CorePartitionNumber $Anchor.launchMonoMs 'double').value; $sk = (ConvertFrom-CorePartitionNumber $Anchor.skewMs 'double').value
        $rd = (ConvertFrom-CorePartitionNumber $ReadDoneMs 'double').value
        if ($null -eq $p -or $null -eq $lt -or $lt -le 0 -or $null -eq $lm -or $null -eq $sk -or $sk -lt 0 -or $null -eq $rd) { return & $no 'feed-window-start-unverified' }
        $inv = [Globalization.CultureInfo]::InvariantCulture; $sty = [Globalization.DateTimeStyles]::None
        $tz = $(if ($Zone -is [TimeZoneInfo]) { $Zone } else { [TimeZoneInfo]::Local })
        # CORE-PARTITION-PKG-FEED-ROW-STAMP-1: the adapter writes minutes and seconds unpadded ('3.12.2026,3:4:5.000'); m and s take one or two digits
        $fmt = [string[]]@('d.M.yyyy H:m:s', 'd.M.yyyy H:m:s.FFFFFFF')
        $keep = [Collections.Generic.List[string]]::new(); $out = 0; $prevAt = $null
        foreach ($ln in @($Lines)) {
            if ([string]::IsNullOrEmpty($ln)) { continue }
            $c = $ln.Split(',')
            if ($c.Count -lt 7 -or $c[0].Length -lt 1 -or -not [char]::IsDigit($c[0], 0)) { continue }
            $t = [DateTime]::MinValue
            if (-not [DateTime]::TryParseExact(($c[0].Trim() + ' ' + $c[1].Trim()), $fmt, $inv, $sty, [ref]$t)) { return & $no 'feed-row-stamp-unparseable' }
            if ($tz.IsAmbiguousTime($t) -or $tz.IsInvalidTime($t)) { return & $no 'feed-row-stamp-ambiguous' }
            $t = [TimeZoneInfo]::ConvertTimeToUtc($t, $tz)
            $at = $lm + ($t.Ticks - $lt) / 1e4
            if ($at -gt $rd + $sk + [math]::Max(0.0, $StampResolutionMs)) { return & $no 'feed-row-stamp-unverified' }
            # adversary r13c (b252e9a4) A1: the sampler appends its rows in time order, so a stamp earlier than the row before it (beyond twice the
            # skew plus the resolution) shows a clock excursion no skew sample caught, which can stamp a startup row into playback:
            # feed-row-stamp-unverified. LIMIT: an excursion on the last startup row before the first playback row breaks no order.
            if ($null -ne $prevAt -and $at -lt $prevAt - 2 * $sk - [math]::Max(0.0, $StampResolutionMs)) { return & $no 'feed-row-stamp-unverified' }
            $prevAt = $at
            # adversary r13c (a8c04609) A2: the anchor and the row are two wall-clock stamps, each up to the skew off the monotonic clock, so
            # they can disagree by twice it (as the overlap check's 2 x skew does)
            if ($at -ge $p + 2 * $sk) { $keep.Add($ln) } else { $out++ }
        }
        @{ lines = $keep.ToArray(); excluded = $out; why = $null }
    } catch { & $no 'feed-window-start-unverified' }
}

# PURE. r13 (CP-FEED-START-ANCHOR): a feed whose window start is not bound to the playback start ($PlaybackStart from
# Get-CorePartitionPlaybackStart refused, or is missing) publishes no window field: each is null, and one that was measured gets the start code as
# its reason (one already refused keeps the reason it has; the start verdict is published beside it in core-partition.json feed.startWhy). pkgTempCAtStart is the start mark's own row, not a window row, and is left as it was. Idempotent.
function Get-CorePartitionStartBoundFeed($Feed, $PlaybackStart) {
    $code = $(if ($null -eq $PlaybackStart) { 'feed-window-start-unverified' } else { [string]$PlaybackStart.why })
    if (-not $code) { return $Feed }
    $s = [ordered]@{}; $why = [ordered]@{}
    if ($null -ne $Feed) { foreach ($k in $Feed.Keys) { if ($k -ne 'reasons') { $s[$k] = $Feed[$k] } } }
    if ($null -ne $Feed -and $null -ne $Feed.reasons) { foreach ($k in $Feed.reasons.Keys) { $why[$k] = $Feed.reasons[$k] } }
    foreach ($f in @('rows', 'pkgWattsMean', 'pkgWattsMax', 'pkgTempCMean', 'pkgTempCMax', 'pkgThrottledRows')) {
        $s[$f] = $null
        if (-not $why[$f]) { $why[$f] = $code }
    }
    $s.reasons = $why
    $s
}

# r14 (sol r13d B1 = r13d OPEN A1, CORE-PARTITION-SINGLE-PUBLICATION-AFTER-SNAPSHOT-1): core-partition.json is published ONCE, here, after the
# snapshot comparison, and every terminal reaches it: the success path before its summary, every other exit (each failure terminal's exit N, an
# uncaught throw) from the job's outer finally. The window's start was judged on the core-partition read of the run log ($StartLog, hash-checked
# at the smoke's end); the job's later read ($LaterLog, its $rawLog) must be the same text, or every window field is refused and startWhy names
# why: run-log-snapshot-mismatch when the texts differ, run-log-snapshot-unconfirmed when the job ended before (or without) that later read.
# A failed publication (tried $Tries times, $RetryMs apart) is core-partition-json-unpublished with a typed status beside it; nothing is removed
# by pathname. r14 item 2 (Dot pr-696 df08bde): a status write that fails too leaves no durable record of it, so unrecorded is set and the
# caller refuses the summary (CORE_PARTITION_UNRECORDED). Save-Json and New-AttrCudaDirectory are the job's own.
function Publish-CorePartitionRecord($Record, $Feed, $LaterLog, $StartLog, [string]$Pub, $Errors, [int]$Tries = 3, [int]$RetryMs = 250) {
    $snapWhy = $(if ($null -eq $LaterLog) { 'run-log-snapshot-unconfirmed' } elseif (-not [string]::Equals([string]$LaterLog, [string]$StartLog, [StringComparison]::Ordinal)) { 'run-log-snapshot-mismatch' })
    if ($snapWhy) { $Feed = Get-CorePartitionStartBoundFeed $Feed @{ why = $snapWhy } }
    $r = [ordered]@{ feed = $Feed; snapshotWhy = $snapWhy; publishWhy = 'core-partition-json-unpublished'; unrecorded = $false }
    $cpPath = Join-Path $Pub 'core-partition.json'
    if ($null -eq $Record) { $Errors.Add('publish: no core-partition record') }
    else {
        if ($snapWhy) { $Record.feed.summary = $Feed; $Record.feed.startWhy = $snapWhy }
        for ($i = 1; $i -le $Tries -and $r.publishWhy; $i++) {
            try { [void](New-AttrCudaDirectory -Path $Pub); $Record.errors = $Errors.ToArray(); Save-Json $Record $cpPath; $r.publishWhy = $null }
            catch { $Errors.Add("publish: $([string]$_.Exception.Message)"); if ($i -lt $Tries) { Start-Sleep -Milliseconds $RetryMs } }
        }
    }
    if ($r.publishWhy) {
        $startWhy = $(if ($snapWhy) { $snapWhy } elseif ($null -ne $Record) { $Record.feed.startWhy })
        try { Save-Json ([ordered]@{ schema = 'mlv-app/core-partition-unpublished/v1'; card = 'BACHELOR-CORE-PARTITION-AB-1'; why = 'core-partition-json-unpublished'; stage = 'publish'; staleRecordOnDisk = (Test-Path -LiteralPath $cpPath -PathType Leaf); startWhy = $startWhy; errors = $Errors.ToArray() }) (Join-Path $Pub 'core-partition-unpublished.json') }
        catch { $Errors.Add("unpublished-status: $([string]$_.Exception.Message)"); $r.unrecorded = $true }
    }
    [pscustomobject]$r
}

# PURE. A result.json time (pwsh 7 ConvertFrom-Json hands an ISO 'Z' string back as a DateTime; older shapes keep the string) as UTC ticks; 0 when absent or unreadable.
function ConvertTo-CorePartitionUtcTicks($Value) {
    if ($null -eq $Value) { return [int64]0 }
    try {
        if ($Value -is [DateTime]) { return [int64]$Value.ToUniversalTime().Ticks }
        [int64][DateTime]::Parse([string]$Value, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal).Ticks
    } catch { [int64]0 }
}

# PURE. sol r6 CP-07: every number (and flag) the job reads from the helper's record is parsed by ConvertFrom-CorePartitionNumber before any of it
# is used; one that does not parse makes the whole record unusable. $null = usable, else 'helper-record-malformed'. Never throws.
function Test-CorePartitionHelperRecordShape($Record) {
    if ($null -eq $Record) { return $null }
    try {
        $num = [Collections.Generic.List[object]]::new()
        $num.Add(@($Record.pid, 'int64')); $num.Add(@($Record.helperAffinityObserved, 'int64'))
        $t = $Record.topologyCheck
        if ($null -ne $t) {
            if ($null -ne $t.ok -and $t.ok -isnot [bool]) { return 'helper-record-malformed' }
            $num.Add(@($t.pMask, 'int64')); $num.Add(@($t.eMask, 'int64'))
        }
        if ($null -ne $Record.app) { foreach ($n in @('pid', 'startUtcTicks', 'affinityFirst', 'affinityLast')) { $num.Add(@($Record.app.$n, 'int64')) } }
        foreach ($i in @(@($Record.instances) + @($Record.others) | Where-Object { $null -ne $_ })) {
            # CORE-PARTITION-HELPER-PID-REUSE-1: whether a held handle pinned the process's pid is a JSON flag or absent (0 or a string would compare as a flag)
            if ($null -ne $i.pinned -and $i.pinned -isnot [bool]) { return 'helper-record-malformed' }
            foreach ($n in @('pid', 'startUtcTicks', 'firstSeenUtcTicks', 'firstMs', 'goneUtcTicks', 'aliveMs', 'goneMs')) { $num.Add(@($i.$n, 'int64')) }
        }
        if ($null -ne $Record.load) {
            # r10 B4: the load session's join outcome is a JSON flag or absent
            if ($null -ne $Record.load.joined -and $Record.load.joined -isnot [bool]) { return 'helper-record-malformed' }
            $num.Add(@($Record.load.seconds, 'double')); $num.Add(@($Record.load.bytes, 'double'))
        }
        $num.Add(@($Record.clockSkewMaxMs, 'double')); $num.Add(@($Record.monoBaseMs, 'double'))
        foreach ($smp in @($Record.samples | Where-Object { $null -ne $_ })) {
            if ($null -ne $smp.app -and $smp.app -isnot [bool]) { return 'helper-record-malformed' }
            $num.Add(@($smp.m, 'double'))
            foreach ($n in @('freq', 'perf', 'park')) { foreach ($v in @($smp.$n)) { $num.Add(@($v, 'double')) } }
        }
        foreach ($p in $num) { if (-not (ConvertFrom-CorePartitionNumber $p[0] $p[1]).ok) { return 'helper-record-malformed' } }
        $null
    } catch { 'helper-record-malformed' }
}

# PURE. sol r6 CP-06: true when $Mac (hex, any case, surrounding whitespace ignored) is the HMAC-SHA256 of $Bytes under $Key. No key, no MAC or
# non-hex text is false. Never throws.
function Test-CorePartitionHelperMac([byte[]]$Bytes, [string]$Mac, [string]$Key) {
    if ([string]::IsNullOrEmpty($Key) -or [string]::IsNullOrWhiteSpace($Mac) -or $null -eq $Bytes) { return $false }
    try {
        $hm = [Security.Cryptography.HMACSHA256]::new([Text.Encoding]::UTF8.GetBytes($Key))
        try { $want = [BitConverter]::ToString($hm.ComputeHash($Bytes)).Replace('-', '') } finally { $hm.Dispose() }
        [string]::Equals($want, $Mac.Trim(), [StringComparison]::OrdinalIgnoreCase)
    } catch { $false }
}

# PURE. r8 A4: the text of the helper's ready marker, the hex HMAC-SHA256 of "ready:<helper pid>" under the per-job key (the helper writes the same
# from MLV_CP_NONCE and its own $PID), so the marker names this job and this helper without the key ever being written.
function Get-CorePartitionReadyToken([string]$Key, $HelperPid) {
    $u8 = [Text.Encoding]::UTF8
    $hm = [Security.Cryptography.HMACSHA256]::new($u8.GetBytes($Key))
    try { [Convert]::ToHexString($hm.ComputeHash($u8.GetBytes("ready:$HelperPid"))) } finally { $hm.Dispose() }
}

# PURE. r8 A1: the largest gap, in ms, between wall-clock and monotonic elapsed time over $Pairs (each @(wall UTC ticks, monotonic ms), read together),
# measured from the first pair. $null (unverified) with fewer than two pairs or any reading that does not parse. Never throws.
function Get-CorePartitionClockSkewMs($Pairs) {
    try {
        $p = @($Pairs)
        if ($p.Count -lt 2) { return $null }
        $max = 0.0; $w0 = $null; $m0 = $null
        foreach ($x in $p) {
            if ($null -eq $x -or @($x).Count -ne 2) { return $null }
            $w = (ConvertFrom-CorePartitionNumber $x[0] 'int64').value; $m = (ConvertFrom-CorePartitionNumber $x[1] 'double').value
            if ($null -eq $w -or $null -eq $m) { return $null }
            if ($null -eq $w0) { $w0 = $w; $m0 = $m; continue }
            $gap = [math]::Abs(($w - $w0) / 1e4 - ($m - $m0))
            if ($gap -gt $max) { $max = $gap }
        }
        $max
    } catch { $null }
}

# PURE. sol r6 CP-06 / CP-07: the parsed record at the helper's output name is the helper's own and usable only when (1) the launch pid is a positive
# number and the record carries the helper schema and that pid, (2) $MacOk: its bytes verify under the per-job key the job handed only to the helper
# at launch (environment; never a trace, the command line or the record), so neither a record another writer planted (schema and live pid copied
# from the job's trace line) nor a genuine record's bytes replaced later pass, (3) the helper's own exit code was read and is 0 (a planted name makes
# its CreateNew throw and it exits non-zero; a killed helper exits -1), and (4) every number it carries parses (Test-CorePartitionHelperRecordShape).
# $null = accepted, else helper-record-not-the-helpers / helper-record-malformed / helper-exit-unread / helper-exit-nonzero. Never throws.
function Test-CorePartitionHelperRecord($Record, $LaunchPid, $ExitCode, [bool]$MacOk) {
    try {
        $lp = (ConvertFrom-CorePartitionNumber $LaunchPid 'int64').value
        if ($null -eq $Record -or $null -eq $lp -or $lp -le 0 -or -not $MacOk -or [string]$Record.schema -ne 'mlv-app/core-partition-helper/v1') { return 'helper-record-not-the-helpers' }
        $rp = ConvertFrom-CorePartitionNumber $Record.pid 'int64'
        if (-not $rp.ok) { return 'helper-record-malformed' }
        if ($rp.value -ne $lp) { return 'helper-record-not-the-helpers' }
        $ex = ConvertFrom-CorePartitionNumber $ExitCode 'int64'
        if ($null -eq $ex.value) { return 'helper-exit-unread' }
        if ($ex.value -ne 0) { return 'helper-exit-nonzero' }
        Test-CorePartitionHelperRecordShape $Record
    } catch { 'helper-record-malformed' }
}

# PURE. sol r4 CP-02: the helper's app evidence belongs to the measured app only, the process the smoke runner launched: its result.json process.id
# ($MeasuredPid) started inside the runner's own launch..exit window ($MeasuredStartTicks - 2 s .. $MeasuredEndTicks; adversary r5 A3: a later process
# reusing the pid is not it). That must name exactly one recorded same-path process, the helper must have bound it, and no other recorded same-path
# process, started after the launch instant (instances) or before it (others; adversary r5 A1), may have been alive at any time while it was.
# The helper records a process only when one of its 200 ms polls sees it: a same-path process whose whole lifetime falls between two polls is not
# on the record and is not refused here (LIMIT A3, CORE-PARTITION-PROCESS-START-EVENTS-1). Overlap is judged on exact process start times (adversary
# r5 A2: never on first-observed times): another process is alive from its start until the helper saw it gone (still alive at the end: forever),
# the measured app from its start until the runner saw it exit. @{ why } is $null, else a typed reason.
# r8 A1 (adversary r7 6fac125a A1): those times are wall-clock, so a wall-clock step inside the window can move a gone time before the measured start
# and hide a real overlap. The verdict is trusted only when the wall-clock and monotonic elapsed times agree within the CLOCK TOLERANCE, 1000 ms, for
# both the helper's polls (its record's clockSkewMaxMs) and the job's own reads ($ClockSkewMs, Get-CorePartitionClockSkewMs); over it the verdict is
# clock-discontinuity, and a gap nobody recorded is clock-unverified. Process start times are the OS's wall-clock stamps (a step before the helper
# started is not seen here: LIMIT, CORE-PARTITION-PROCESS-START-EVENTS-1).
# r2 (Dot pr-780 S1): $MeasuredExitTicks is the runner's confirmed exit, endedAtUtc - process.exitToEndMs (a monotonic duration: adversary 9a2372b7
# A1, no second wall-clock reading); $MeasuredEndTicks (endedAtUtc) is stamped only after the stdout/stderr drain, which can run seconds past the
# exit. Only the exit-side interval check uses it (candidate selection and the overlap test keep endedAtUtc); 0 (an older receipt without it)
# falls back to endedAtUtc. Which one was used is returned as exitStamp with that check's verdicts and the binding.
# r3 (adversary f5182886 A1): no clock check covered the runner's own two wall reads, so an unsampled excursion on the endedAtUtc read alone moved
# the derived exit by its size (+5 s: a false refusal; -5 s: before the real exit, a lenient check). $RunnerElapsedMonoMs is the runner's
# launch..end on its monotonic clock (process.elapsedMonoMs); its disagreement with endedAtUtc - startedAtUtc is the runner's gap, judged like the
# others: over the 1000 ms CLOCK TOLERANCE clock-discontinuity, under it widened into $slack. A value that is there but unusable is clock-unverified
# (runnerClock unusable). $null (an older receipt) leaves the runner's stamps unchecked (runnerClock unverified): a drain (a $MeasuredExitTicks) is
# then no proven exit (clock-unverified), and without one the exit-side check keeps the r1 rule on endedAtUtc. LIMIT: an excursion of the same size
# on both runner reads cancels in the difference; one that persisted across the run is sampled by the helper's polls (clockSkewMaxMs).
function Test-CorePartitionMeasuredApp($Helper, [int64]$MeasuredPid, [int64]$MeasuredStartTicks, [int64]$MeasuredEndTicks, $ClockSkewMs = 0, [int64]$MeasuredExitTicks = 0, $RunnerElapsedMonoMs = $null) {
    if ($MeasuredPid -le 0) { return @{ why = 'measured-pid-unknown' } }
    if ($MeasuredStartTicks -le 0 -or $MeasuredEndTicks -lt $MeasuredStartTicks) { return @{ why = 'measured-window-unknown' } }
    # sol r6 CP-07: every record number below went through the one guarded parse first
    $shapeWhy = Test-CorePartitionHelperRecordShape $Helper
    if ($shapeWhy) { return @{ why = $shapeWhy } }
    # adversary r14b (c05dc76b) A1: the helper records a same-name process whose path (or, on the app's path, start time) it never could read as
    # unidentified; it cannot be ruled out as a competing instance, so no overlap verdict holds
    if (@(@($Helper.instances) + @($Helper.others) | Where-Object { $null -ne $_ -and $null -ne $_.unidentified }).Count -gt 0) { return @{ why = 'same-path-instance-unidentified' } }
    # adversary r8 (e1ce216c) A1: under the tolerance a gap still moves each wall-clock stamp by up to that gap, so two stamps by up to twice it;
    # another process's interval is widened by twice the larger gap on both sides before the overlap test ($slack, ticks)
    $slack = [int64]0
    foreach ($gap in @((ConvertFrom-CorePartitionNumber $Helper.clockSkewMaxMs 'double').value, (ConvertFrom-CorePartitionNumber $ClockSkewMs 'double').value)) {
        if ($null -eq $gap) { return @{ why = 'clock-unverified' } }
        if ([math]::Abs($gap) -gt 1000) { return @{ why = 'clock-discontinuity' } }
        $slack = [math]::Max($slack, [int64][math]::Ceiling(2 * [math]::Abs($gap) * 1e4))
    }
    # r3 (adversary f5182886 A1): the runner's own gap, its wall launch..end against its monotonic launch..end
    $runnerClock = 'unverified'; $runnerSkew = $null
    if ($null -ne $RunnerElapsedMonoMs) {
        $em = (ConvertFrom-CorePartitionNumber $RunnerElapsedMonoMs 'double').value
        if ($null -eq $em -or $em -lt 0) { return @{ why = 'clock-unverified'; runnerClock = 'unusable' } }
        $runnerSkew = [math]::Abs(($MeasuredEndTicks - $MeasuredStartTicks) / 1e4 - $em)
        if ($runnerSkew -gt 1000) { return @{ why = 'clock-discontinuity'; runnerClock = 'verified'; runnerSkewMs = $runnerSkew } }
        $slack = [math]::Max($slack, [int64][math]::Ceiling(2 * $runnerSkew * 1e4))
        $runnerClock = 'verified'
    }
    $all = @(@($Helper.instances) + @($Helper.others) | Where-Object { $null -ne $_ } | ForEach-Object {
        [pscustomobject]@{ pid = (ConvertFrom-CorePartitionNumber $_.pid 'int64').value; start = (ConvertFrom-CorePartitionNumber $_.startUtcTicks 'int64').value; gone = (ConvertFrom-CorePartitionNumber $_.goneUtcTicks 'int64').value
            aliveMs = (ConvertFrom-CorePartitionNumber $_.aliveMs 'int64').value; goneMs = (ConvertFrom-CorePartitionNumber $_.goneMs 'int64').value
            first = (ConvertFrom-CorePartitionNumber $_.firstSeenUtcTicks 'int64').value; firstMs = (ConvertFrom-CorePartitionNumber $_.firstMs 'int64').value; pinned = $_.pinned } })
    # r10 B3 (sol r9 B3 = adversary r9 8cf7e883 A3): a wall-clock step the helper's polls never sampled (stepped and restored between two polls) can
    # stamp a process start after its own first sighting, which moves it outside the app's window and hides the overlap. Every recorded process must
    # order consistently, start <= first seen <= seen gone (each within $slack), with its monotonic first-sight and last-alive stamps; one that does
    # not makes contamination unprovable for the whole run (process-chronology-inconsistent), and a record without them proves no order
    # (process-chronology-unverified).
    foreach ($o in $all) {
        if ($null -eq $o.start -or $null -eq $o.first -or $null -eq $o.firstMs -or $null -eq $o.aliveMs) { return @{ why = 'process-chronology-unverified' } }
        if ($o.start -gt $o.first + $slack -or ($null -ne $o.gone -and $o.gone + $slack -lt $o.first) -or ($null -ne $o.goneMs -and $o.goneMs -lt $o.firstMs)) { return @{ why = 'process-chronology-inconsistent' } }
    }
    # adversary r5 (40038f92) A3: a process with that pid already seen gone before the runner's launch is a predecessor, never the launched one.
    $m = @($all | Where-Object { $_.pid -eq $MeasuredPid -and $null -ne $_.start -and $_.start -ge ($MeasuredStartTicks - 20000000) -and $_.start -le $MeasuredEndTicks -and ($null -eq $_.gone -or $_.gone -ge $MeasuredStartTicks) })
    if ($m.Count -eq 0) { return @{ why = 'measured-app-not-observed' } }
    if ($m.Count -gt 1) { return @{ why = 'measured-pid-ambiguous' } }
    $a = $m[0]; $aStart = $a.start
    # CORE-PARTITION-HELPER-PID-REUSE-1 (adversary A1 on aa71dd11): a measured app the helper tracked with no handle held (pinned false) had its pid open to
    # reuse, and a successor with the same start ticks (an unsampled clock step) and the same path reads exactly as the app on every poll and in every
    # enumeration, so its life, samples and load could be the successor's. Only a held handle rules that out. The helper writes pinned on every record.
    if ($a.pinned -eq $false) { return @{ why = 'measured-app-identity-unpinned' } }
    # CORE-PARTITION-PREDECESSOR-CLOCK-STEP-1 (adversary A1@40d2259d, #696 r14b; its restatement A1@92715958, #777): the selection above is pid plus a
    # start inside the launch window, and the helper's app must equal the candidate on pid AND birth stamp (helper-app-not-measured-pid below), but
    # neither proves the instance is the runner's process. A predecessor on the pid whose gone stamp a tolerated clock step moved past the launch, or a
    # successor that inherited the pid, path and (through an unsampled step) the birth stamp and was first seen after the app exited, passes both. The
    # runner's process is the one OBSERVED across the runner's interval: first seen (firstSeenUtcTicks, a stamp whose clock gap the helper sampled)
    # within the same 2 s launch tolerance of the launch, and, once seen gone, not seen gone more than 2 s before the runner's exit; each side is
    # widened by $slack. A gone time still unset is judged below (coverage-*). Refused, typed; nothing of it is credited. Either wrong binding needs the
    # runner's app never listed (listed, it is a second candidate, measured-pid-ambiguous, or its gone key makes the successor unidentified); an app whose
    # whole life fell between two polls in a runner window shorter than the two tolerances is the residual (LIMIT A3, CORE-PARTITION-PROCESS-START-EVENTS-1).
    if ($a.first - $slack -gt $MeasuredStartTicks + 20000000) { return @{ why = 'measured-app-seen-after-runner-launch' } }
    # r2 (Dot pr-780 S1): the runner's exit is the moment its wait confirmed termination (endedAtUtc - exitToEndMs), not endedAtUtc, which also
    # covers the stream drain after it; an older receipt without it falls back to endedAtUtc. An exit outside the runner's own launch..end window
    # (a negative or over-long drain) is not the runner's exit and proves nothing: measured-exit-stamp-inconsistent.
    $exitStamp = 'endedAtUtc'; $exitTicks = $MeasuredEndTicks
    if ($MeasuredExitTicks -ne 0) {
        if ($MeasuredExitTicks -lt $MeasuredStartTicks -or $MeasuredExitTicks -gt $MeasuredEndTicks) { return @{ why = 'measured-exit-stamp-inconsistent'; exitStamp = 'exitToEndMs'; runnerClock = $runnerClock } }
        # r3: a drain measured back from a wall end stamp nobody checked is no proven exit
        if ($null -eq $runnerSkew) { return @{ why = 'clock-unverified'; exitStamp = 'exitToEndMs'; runnerClock = $runnerClock } }
        $exitStamp = 'exitToEndMs'; $exitTicks = $MeasuredExitTicks
    }
    if ($null -ne $a.gone -and $a.gone + $slack -lt $exitTicks - 20000000) { return @{ why = 'measured-app-gone-before-runner-exit'; exitStamp = $exitStamp; runnerClock = $runnerClock; runnerSkewMs = $runnerSkew } }
    foreach ($o in $all) {
        if ([object]::ReferenceEquals($o, $a)) { continue }
        $oStart = if ($null -ne $o.start) { $o.start - $slack } else { [int64]::MinValue }
        $oEnd = if ($null -ne $o.gone) { $o.gone + $slack } else { [int64]::MaxValue }
        # r2 fix 2 (adversary 9a2372b7 A1): the app's life still ends at endedAtUtc here, after the drain, never at the derived exit. Only the
        # refusal above is relaxed by the drain; an overlap is never cleared by it (a process started during the drain is refused as an overlap:
        # the conservative side, adversary 6c16f4de advisory A1, left open).
        if ($oStart -le $MeasuredEndTicks -and $aStart -le $oEnd) { return @{ why = 'same-path-instance-overlap' } }
        # r10 B3: on the monotonic clock alone, each process is proven alive from its first sighting (firstMs) to its last alive poll (aliveMs); two
        # such spans that intersect were alive together, whatever the wall-clock stamps say
        if ($o.firstMs -le $o.aliveMs -and $a.firstMs -le $a.aliveMs -and $o.firstMs -le $a.aliveMs -and $a.firstMs -le $o.aliveMs) { return @{ why = 'same-path-instance-overlap' } }
    }
    $appPid = $(if ($null -ne $Helper.app) { (ConvertFrom-CorePartitionNumber $Helper.app.pid 'int64').value }); $appStart = $(if ($null -ne $Helper.app) { (ConvertFrom-CorePartitionNumber $Helper.app.startUtcTicks 'int64').value })
    if ($null -eq $Helper.app -or $appPid -ne $MeasuredPid -or $null -eq $appStart -or $appStart -ne $aStart) { return @{ why = 'helper-app-not-measured-pid' } }
    # r9 (Dot 1 = adversary r8 aeacec83 A1): the helper's watch covers the measured window only when one of its polls OBSERVED the measured app
    # gone (goneUtcTicks and its monotonic goneMs, the coverage end). A stop file (or the deadline, or an error) that ended the watch while the app
    # was still alive leaves a genuinely authenticated record that does not cover the rest of the window: refused, typed by how the watch ended.
    # aliveMs is the monotonic ms of the last poll that saw it alive; without it no sample or load can be clipped to the exit (coverage-unverified).
    if ($null -eq $a.gone -or $null -eq $a.goneMs) { return @{ why = $(if ([string]$Helper.endedBy -eq 'stop-file') { 'coverage-stop-before-runner-exit' } else { 'coverage-ended-before-runner-exit' }) } }
    if ($null -eq $a.aliveMs -or $a.aliveMs -gt $a.goneMs) { return @{ why = 'coverage-unverified' } }
    # adversary r9 (5592421d) A2: the app exited between its last alive poll and the poll that saw it gone, so that gap (goneMs - aliveMs) IS the
    # endpoint error bound (endpointMs, published as measured.endpointErrorBoundMs); over the 1000 ms CLOCK TOLERANCE (a descheduled helper) the
    # uncovered tail is too long to accept: coverage-endpoint-gap.
    $endpointMs = $a.goneMs - $a.aliveMs
    if ($endpointMs -gt 1000) { return @{ why = 'coverage-endpoint-gap'; endpointMs = $endpointMs } }
    @{ why = $null; aliveMs = $a.aliveMs; endpointMs = $endpointMs; exitStamp = $exitStamp; runnerClock = $runnerClock; runnerSkewMs = $runnerSkew }
}

# PURE. The summary scalars from the helper's record (or $null when it wrote none), the feed summary and the requested masks.
# $HelperNotReady (sol r3 CP-01) is the not-ready guard; it is a flag, so no change to the reason text can re-open the criteria.
# $MeasuredPid, $MeasuredStartTicks, $MeasuredEndTicks (sol r4 CP-02): the app evidence is used only when Test-CorePartitionMeasuredApp binds it to them.
# $PublishWhy (sol r4 CP-05): set when core-partition.json was not published; every acceptance flag is then false with that reason.
# $ClockSkewMs (r8 A1): the job's own wall/monotonic gap across the measured window, for Test-CorePartitionMeasuredApp.
function Get-CorePartitionScalars($Helper, $Feed, [int64]$BenchMask, [int64]$LoadMask, [int]$LoadThreads, $Workers, [string]$HelperWhy, [bool]$HelperNotReady, [int64]$MeasuredPid, [string]$PublishWhy, [int64]$MeasuredStartTicks, [int64]$MeasuredEndTicks, $ClockSkewMs = 0, [int64]$MeasuredExitTicks = 0, $RunnerElapsedMonoMs = $null) {
    $why = [ordered]@{}
    $h = $Helper
    # sol r6 CP-07: a record with a number that does not parse is no record (its reason is appended to the helper's), so nothing below can throw on it.
    $shapeWhy = Test-CorePartitionHelperRecordShape $h
    if ($shapeWhy) { $h = $null; $HelperWhy = Join-CorePartitionWhy $HelperWhy $shapeWhy }
    $appVerdict = if ($null -ne $h) { Test-CorePartitionMeasuredApp $h $MeasuredPid $MeasuredStartTicks $MeasuredEndTicks $ClockSkewMs $MeasuredExitTicks $RunnerElapsedMonoMs } else { @{ why = $null } }
    $appWhy = $appVerdict.why
    $topoOk = $false; $pMask = [int64]0; $eMask = [int64]0
    if ($null -eq $h) { $why['corePartitionTopologyOk'] = $(if ($HelperWhy) { $HelperWhy } else { 'helper-record-missing' }) }
    elseif ($null -eq $h.topologyCheck) { $why['corePartitionTopologyOk'] = 'topology-check-missing' }
    else {
        $topoOk = ($h.topologyCheck.ok -is [bool] -and $h.topologyCheck.ok)
        if (-not $topoOk) { $why['corePartitionTopologyOk'] = [string]$h.topologyCheck.reason }
        $v = (ConvertFrom-CorePartitionNumber $h.topologyCheck.pMask 'int64').value; if ($null -ne $v) { $pMask = $v }
        $v = (ConvertFrom-CorePartitionNumber $h.topologyCheck.eMask 'int64').value; if ($null -ne $v) { $eMask = $v }
    }
    $app = if ($null -ne $h -and -not $appWhy) { $h.app } else { $null }
    $first = $null; $last = $null
    if ($null -ne $app) { $first = (ConvertFrom-CorePartitionNumber $app.affinityFirst 'int64').value; $last = (ConvertFrom-CorePartitionNumber $app.affinityLast 'int64').value }
    $observed = $null
    if ($null -eq $first) { $why['appAffinityObserved'] = $(if ($appWhy) { $appWhy } elseif ($null -eq $app) { 'app-not-seen' } else { 'app-affinity-unread' }) }
    elseif ($null -eq $last -or $last -eq $first) { $observed = Format-CorePartitionMask $first }
    else { $observed = (Format-CorePartitionMask $first) + '/' + (Format-CorePartitionMask $last) }
    $notReady = $HelperNotReady
    if ($notReady) { $topoOk = $false; $why['corePartitionTopologyOk'] = $(if ($HelperWhy) { $HelperWhy } else { 'helper-not-ready-at-launch' }) }
    $benchApplied = (-not $notReady -and $BenchMask -ne 0 -and $null -ne $first -and $null -ne $last -and $first -eq $BenchMask -and $last -eq $BenchMask)
    # The load totals and the app-sample tags are the bound instance's (the helper's), so they are evidence only when the app evidence is.
    $load = if ($null -ne $h -and -not $appWhy) { $h.load } else { $null }
    $loadSec = 0.0; $loadBytes = 0.0
    if ($null -ne $load) {
        $v = (ConvertFrom-CorePartitionNumber $load.seconds 'double').value; if ($null -ne $v) { $loadSec = $v }
        $v = (ConvertFrom-CorePartitionNumber $load.bytes 'double').value; if ($null -ne $v) { $loadBytes = $v }
    }
    $helperAff = if ($null -ne $h) { (ConvertFrom-CorePartitionNumber $h.helperAffinityObserved 'int64').value } else { $null }
    # r10 B4 (sol r9 B4): the measured app's load session counts only when every one of its workers joined (load.joined, the helper's Halt()); a
    # worker that outlived its join is that session's typed refusal, and a record without the outcome proves nothing
    $joinWhy = $(if ($null -eq $load -or $load.joined -isnot [bool]) { 'load-join-unverified' } elseif (-not $load.joined) { 'load-worker-not-joined' })
    $loadApplied = (-not $notReady -and -not $appWhy -and -not $joinWhy -and $LoadMask -ne 0 -and $LoadThreads -gt 0 -and $helperAff -eq $LoadMask -and $loadSec -ge 1 -and $loadBytes -gt 0)
    $gbps = $null
    if ($LoadMask -ne 0) { if ($appWhy) { $why['partitionLoadGBps'] = $appWhy } elseif ($loadSec -le 0) { $why['partitionLoadGBps'] = 'load-never-ran' } elseif ($joinWhy) { $why['partitionLoadGBps'] = $joinWhy } else { $gbps = [math]::Round($loadBytes / $loadSec / 1e9, 3) } }
    # r9 (Dot 4): only samples stamped at or before the last poll that saw the measured app alive (its verdict's aliveMs) are the app's
    $cs = if ($null -ne $h -and $null -ne $h.samples -and $topoOk -and -not $appWhy) { Get-CorePartitionCounterSummary $h.samples $pMask $eMask $appVerdict.aliveMs } else { $null }
    if ($null -eq $cs) { foreach ($f in @('pcoreMHzMean', 'ecoreMHzMean', 'pcoreParkedSampleFraction')) { $why[$f] = $(if (-not $topoOk) { 'topology-not-ok' } elseif ($appWhy) { $appWhy } else { 'samples-missing' }) } }
    else { foreach ($f in @('pcoreMHzMean', 'ecoreMHzMean', 'pcoreParkedSampleFraction')) { if ($null -eq $cs.$f) { $why[$f] = $(if (@($cs.nonFinite) -contains $f) { 'counter-aggregate-non-finite' } else { 'no-app-samples' }) } } }
    if ($PublishWhy) {
        $topoOk = $false; $benchApplied = $false; $loadApplied = $false
        foreach ($f in @('corePartitionTopologyOk', 'benchAffinityApplied', 'partitionLoadApplied')) { $why[$f] = Join-CorePartitionWhy ([string]$why[$f]) $PublishWhy }
    }
    $pkg = Get-CorePartitionReadyFeed $Feed $notReady
    foreach ($k in $pkg.reasons.Keys) { $why[$k] = $pkg.reasons[$k] }
    if ($null -eq $Workers.value) { $why['playbackWorkerThreads'] = $Workers.why }
    [ordered]@{
        corePartitionTelemetry = $true
        corePartitionTopologyOk = $topoOk
        appAffinityObserved = $observed
        benchAffinityRequested = $(if ($BenchMask -ne 0) { Format-CorePartitionMask $BenchMask } else { $null })
        benchAffinityApplied = [bool]$benchApplied
        partitionLoadMask = $(if ($LoadMask -ne 0) { Format-CorePartitionMask $LoadMask } else { $null })
        partitionLoadThreads = $LoadThreads
        partitionLoadApplied = [bool]$loadApplied
        partitionLoadGBps = $gbps
        pkgWattsMean = $pkg.pkgWattsMean
        pkgWattsMax = $pkg.pkgWattsMax
        pkgTempCMean = $pkg.pkgTempCMean
        pkgTempCMax = $pkg.pkgTempCMax
        pkgThrottledRows = $pkg.pkgThrottledRows
        pkgTempCAtStart = $pkg.pkgTempCAtStart
        pcoreMHzMean = $(if ($null -ne $cs) { $cs.pcoreMHzMean } else { $null })
        ecoreMHzMean = $(if ($null -ne $cs) { $cs.ecoreMHzMean } else { $null })
        pcoreParkedSampleFraction = $(if ($null -ne $cs) { $cs.pcoreParkedSampleFraction } else { $null })
        playbackWorkerThreads = $Workers.value
        corePartitionNullReasons = $(if ($why.Count -gt 0) { (@($why.Keys | ForEach-Object { "$_=$($why[$_])" }) -join ';') } else { $null })
    }
}

# I/O: an OPENED feed handle's creation time, last-write time and file id (volume serial + file index), from GetFileInformationByHandle.
# sol r4 CP-04: the feed readers take no metadata by path, so a file swapped in between a path lookup and the open can never lend the
# old file's identity to the new file's rows; the file described is always the file read.
function Get-CorePartitionFeedHandleInfo([IO.FileStream]$Stream) {
    if (-not ('MlvCorePartition.FileId' -as [type])) {
        Add-Type -Namespace MlvCorePartition -Name FileId -MemberDefinition '[System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true)] public static extern bool GetFileInformationByHandle(Microsoft.Win32.SafeHandles.SafeFileHandle h, [System.Runtime.InteropServices.Out] byte[] info);'
    }
    # BY_HANDLE_FILE_INFORMATION, 52 bytes: creation FILETIME at 4, last write at 20, volume serial at 28, file index high/low at 44/48.
    $b = New-Object byte[] 52
    if (-not [MlvCorePartition.FileId]::GetFileInformationByHandle($Stream.SafeFileHandle, $b)) { throw "GetFileInformationByHandle failed (win32 $([Runtime.InteropServices.Marshal]::GetLastWin32Error()))" }
    @{
        created = [DateTime]::FromFileTimeUtc([BitConverter]::ToInt64($b, 4)).Ticks
        lastWriteUtc = [DateTime]::FromFileTimeUtc([BitConverter]::ToInt64($b, 20))
        fileId = '{0:X8}-{1:X8}{2:X8}' -f [BitConverter]::ToUInt32($b, 28), [BitConverter]::ToUInt32($b, 44), [BitConverter]::ToUInt32($b, 48)
    }
}

# I/O: up to $Count bytes from $Stream's current position, reading until $Count or the end of the file; the count actually read.
function Read-CorePartitionFeedBytes([IO.Stream]$Stream, [byte[]]$Buffer, [int]$Count) {
    $got = 0
    while ($got -lt $Count) { $n = $Stream.Read($Buffer, $got, $Count - $got); if ($n -le 0) { break }; $got += $n }
    $got
}

# I/O, bounded: the feed's length, age and up to 4 KiB of text before its end (the start mark), read-only and FileShare.ReadWrite.
# r9 (Dot 2 = adversary r8 aeacec83 A2): the mark describes only the bytes the read returned: length is the end of those bytes and beforeOffset
# the byte at which its text starts, counted in bytes (never the stat length, never decoded text). A read that returned fewer bytes than the
# length promised (the file truncated under it) is shortRead, which every consumer types as feed-short-read.
function Read-CorePartitionFeedMark([string]$Path) {
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
        try {
            $id = Get-CorePartitionFeedHandleInfo $fs
            # sol r6 CP-09: the read's monotonic time (Stopwatch) and wall time, taken together; freshness is judged on the first (Test-CorePartitionFeedFresh)
            # r13c (hosted run 40605556724): floored, never rounded; a stamp rounded up sat after the next clock read (the measured launch's)
            $mono = [int64][math]::Floor([Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000); $readUtc = [DateTime]::UtcNow.Ticks
            $len = $fs.Length
            $from = [Math]::Max([int64]0, $len - 4096)
            [void]$fs.Seek($from, [IO.SeekOrigin]::Begin)
            $buf = New-Object byte[] ([int]($len - $from))
            $got = Read-CorePartitionFeedBytes $fs $buf $buf.Length
            $skip = 0
            if ($from -gt 0) { $nl = [Array]::IndexOf($buf, [byte]10, 0, $got); $skip = $(if ($nl -ge 0) { $nl + 1 } else { $got }) }
            $text = [Text.Encoding]::UTF8.GetString($buf, $skip, $got - $skip)
            # r10 B2 (sol r9 B2 = adversary r9 8cf7e883 A2): the monotonic time the read COMPLETED (doneMs); every byte read was written before it
            $done = [int64][math]::Ceiling((Get-CorePartitionMonoMs))
        } finally { $fs.Dispose() }
        @{ exists = $true; length = $from + $got; beforeOffset = $from + $skip; shortRead = ($got -lt $buf.Length); monoMs = $mono; doneMs = $done; readUtcTicks = $readUtc; lastWriteUtcTicks = $id.lastWriteUtc.Ticks; before = $text; window = ''; windowStartsMidRow = $false; created = $id.created; fileId = $id.fileId }
    } catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { @{ exists = $false; length = 0; monoMs = $null; before = ''; window = ''; windowStartsMidRow = $false } }
    catch { @{ exists = $false; length = 0; monoMs = $null; before = ''; window = ''; windowStartsMidRow = $false; error = [string]$_.Exception.Message } }
}

# I/O, bounded (2 MiB): the text appended since the start mark's offset, plus whether that offset fell inside a row. $ExpectedBefore is the start mark's
# text: when the bytes just before the offset differ from its tail the file was replaced (replaced); a window over the cap is flagged (truncated).
# r9 (Dot 2, sibling): length is the end of the bytes the read returned, and a read that returned fewer than the file's length promised is shortRead.
function Read-CorePartitionFeedSince([string]$Path, [int64]$Offset, [string]$ExpectedBefore = '') {
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
        try {
            $id = Get-CorePartitionFeedHandleInfo $fs
            # sol r6 CP-09: the read's monotonic time (Stopwatch) and wall time, taken together; freshness is judged on the first (Test-CorePartitionFeedFresh)
            # r13c: floored, as the start mark's is
            $mono = [int64][math]::Floor([Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000); $readUtc = [DateTime]::UtcNow.Ticks
            $len = $fs.Length
            $text = ''; $mid = $false; $replaced = $false; $truncated = $false; $short = $false
            if ($len -ge $Offset) {
                $exp = [Text.Encoding]::UTF8.GetBytes($ExpectedBefore)
                $k = [int][Math]::Min([int64][Math]::Min($exp.Length, 256), $Offset)
                $kk = [int][Math]::Min([int64][Math]::Max($k, 1), $Offset)
                $from = [Math]::Max([int64]0, $Offset - $kk)
                $count = [int][Math]::Min([int64]2097152, $len - $from)
                $truncated = (($len - $from) -gt 2097152)
                [void]$fs.Seek($from, [IO.SeekOrigin]::Begin)
                $buf = New-Object byte[] $count
                $got = Read-CorePartitionFeedBytes $fs $buf $count
                $short = ($got -lt $count); $len = $from + $got
                if ($Offset -gt 0 -and $got -ge $kk) {
                    $mid = ($buf[$kk - 1] -ne 10)
                    for ($i = 0; $i -lt $k; $i++) { if ($buf[$i] -ne $exp[$exp.Length - $k + $i]) { $replaced = $true; break } }
                    $text = [Text.Encoding]::UTF8.GetString($buf, $kk, $got - $kk)
                }
                elseif ($Offset -gt 0) { $text = '' }
                else { $text = [Text.Encoding]::UTF8.GetString($buf, 0, $got) }
            }
            # r10 B2: the monotonic time the read completed; the window's rows were all appended before it (Get-CorePartitionFeedSummary -WindowEndMs)
            $done = [int64][math]::Ceiling((Get-CorePartitionMonoMs))
        } finally { $fs.Dispose() }
        @{ exists = $true; length = $len; monoMs = $mono; doneMs = $done; readUtcTicks = $readUtc; lastWriteUtcTicks = $id.lastWriteUtc.Ticks; before = ''; window = $text; windowStartsMidRow = $mid; replaced = $replaced; truncated = $truncated; shortRead = $short; created = $id.created; fileId = $id.fileId }
    } catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { @{ exists = $false; length = 0; monoMs = $null; before = ''; window = ''; windowStartsMidRow = $false } }
    catch { @{ exists = $false; length = 0; monoMs = $null; before = ''; window = ''; windowStartsMidRow = $false; error = [string]$_.Exception.Message } }
}

# I/O. r8 A1: the monotonic clock in ms (Stopwatch), read beside each of the job's wall-clock samples across the measured window.
function Get-CorePartitionMonoMs { [Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000 }

# I/O, bounded (256 bytes). r8 A4 (adversary r7 6fac125a A4: Test-Path accepted a directory): $null when the ready marker at $Path is a regular file
# whose text (surrounding whitespace ignored) is $Token (Get-CorePartitionReadyToken: this job's key, this helper's pid); else a typed reason:
# ready-marker-missing / -not-a-file (a directory) / -empty / -foreign (another key or pid, the pre-r8 'ready' text, over 256 bytes) / -unreadable
# (the helper still holds it open while writing, or no access). Never throws.
function Test-CorePartitionReadyMarker([string]$Path, [string]$Token) {
    try {
        if (-not (Test-Path -LiteralPath $Path)) { return 'ready-marker-missing' }
        if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return 'ready-marker-not-a-file' }
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
        try { $buf = New-Object byte[] 257; $got = $fs.Read($buf, 0, 257) } finally { $fs.Dispose() }
        $text = [Text.Encoding]::UTF8.GetString($buf, 0, $got).Trim()
        if ($text.Length -eq 0) { return 'ready-marker-empty' }
        if ($got -gt 256 -or [string]::IsNullOrEmpty($Token) -or -not [string]::Equals($text, $Token, [StringComparison]::OrdinalIgnoreCase)) { return 'ready-marker-foreign' }
        $null
    } catch { 'ready-marker-unreadable' }
}

# The source text of generator functions, for splicing into the emitted job / helper (one definition, here).
# r12 (Dot 6449902548): callers hand the functions as static ${function:Name} reads, never a function: path built at run time, which the
# merged #691 scanner (attr3_publish_write_scan.ps1) fails closed as a possible shadow. A missing function throws, as the old Get-Item did.
function Get-CorePartitionFunctionSource([scriptblock[]]$Function, [string]$Eol) {
    (@($Function | ForEach-Object { if ($null -eq $_) { throw 'CORE_PARTITION_FUNCTION_MISSING a spliced core-partition function is not defined' }; $_.Ast.Extent.Text }) -join "`n") -replace "\r?\n", $Eol
}

# The helper's body (runs in its own pwsh, affinity = the helper mask, BelowNormal). Inputs arrive as MLV_CP_* environment variables.
# It never touches another process but reading the MLVApp whose Path is the job's exe; it writes only its ready and record files.
$corePartitionHelperBody = @'
$ErrorActionPreference = 'Stop'; $dt = [DateTime]
# Adversary r2 A5: the helper's two output files are created with CreateNew, so a name that already exists (a planted hard link) is refused, never truncated.
function Write-CorePartitionNewFile([string]$Path, [string]$Text) {
    $nf = [IO.File]::Open($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
    try {
        $nb = [Text.Encoding]::UTF8.GetBytes($Text)
        $nf.Write($nb, 0, $nb.Length)
    } finally { $nf.Dispose() }
}
$exe = [string]$env:MLV_CP_EXE; $stop = [string]$env:MLV_CP_STOP; $op = [string]$env:MLV_CP_OUT; $ready = [string]$env:MLV_CP_READY
# CORE-PARTITION-HELPER-PID-REUSE-1 r2 (adversary A1 on f82e5037): a path is the exe's only when it equals it ORDINALLY, case-insensitive (equal lengths plus an
# OrdinalIgnoreCase prefix, as Test-PresentMonIdentityText). PowerShell's -ieq / -ine are culture-sensitive and ignore U+00AD, U+200B and U+0000, so another
# file's path (a soft hyphen in its name) read as the exe's. Every path the helper compares with the exe's goes through $ie.
$ie = { param($a) $a.Length -eq $exe.Length -and $a.StartsWith($exe, 'OrdinalIgnoreCase') }
$bench = [int64]$env:MLV_CP_BENCH; $lm = [int64]$env:MLV_CP_LOAD; $hm = [int64]$env:MLV_CP_HELPER; $threads = [int]$env:MLV_CP_THREADS
# r9 (Dot 3 = adversary r8 aeacec83 A3): the self-deadline is a monotonic budget in ms from the helper's own start ($cw below), so no wall-clock
# step, backward or forward, moves it.
$deadline = [int64]$env:MLV_CP_DEADLINE_MS
$rec =[ordered]@{ schema = 'mlv-app/core-partition-helper/v1'; pid = $PID; startedUtc = $dt::UtcNow.ToString('o'); topology = $null; topologyReason = $null; topologyCheck = $null
    helperAffinityObserved = $null; helperPriorityObserved = $null; app = $null; instances = @(); load = [ordered]@{ threads = $threads; bytes = [int64]0; seconds = 0.0; sessions = 0 }; samples = @(); errors = @(); endedBy = $null; endedUtc = $null; clockSkewMaxMs = 0.0 }
# r8: the ready marker and the record's MAC are HMACs under the job's key (A4); each wall-clock read in the poll loop keeps the largest gap between
# wall-clock and monotonic elapsed time since this instant in clockSkewMaxMs (A1).
$u8 = [Text.Encoding]::UTF8; $hk = [Security.Cryptography.HMACSHA256]::new($u8.GetBytes([string]$env:MLV_CP_NONCE))
$c0 = $dt::UtcNow.Ticks; $rec.monoBaseMs = [Diagnostics.Stopwatch]::GetTimestamp() / [double][Diagnostics.Stopwatch]::Frequency * 1000; $cw = [Diagnostics.Stopwatch]::StartNew(); $ms = { $cw.ElapsedMilliseconds }
$clk = { $t = $dt::UtcNow.Ticks; $g = [math]::Abs(($t - $c0) / 1e4 - $cw.Elapsed.TotalMilliseconds); if ($g -gt $rec.clockSkewMaxMs) { $rec.clockSkewMaxMs = $g }; $t }
$errs = [Collections.Generic.List[string]]::new()
$lo = [Collections.Generic.List[object]]; $sm = $lo::new(); $ins = $lo::new()
# adversary pass 5 A2 (8ad00092): what finally reads exists before anything that can throw, so a failure before the first poll still publishes its error
$others = $lo::new(); $pn = @{}
$un = { param($i) $others.Add(@{ pid = $i; unidentified = 1 }); $pn.Remove($i) }
$loadOn = $false; $ls0 = 0; $lb = 0
# r9 (Dot 4 = adversary r8 aeacec83 A4): the owner's load seconds and bytes are clipped to its last poll that saw it alive (aliveMs, and the byte
# count read at that poll, $lb), so load that ran after it exited, before the next poll saw it gone, is not its own.
# r10 B4: each load session is its own object ($ld) with its own stop flag and byte count, so its bytes start at 0.
$lc = { param($o) $o.loadSec += [math]::Max(0, $o.aliveMs - $ls0) / 1e3; $o.loadBytes += $lb }
try {
    # Dot improvement + adversary r2 A2: the measured app starts after the job's measured-launch instant, which the job hands over in MLV_CP_LAUNCH once the
    # helper is ready; a same-path process that started earlier (or while no launch instant is known yet) is never bound.
    $lf = [string]$env:MLV_CP_LAUNCH; $lu = $null
    $topo = Get-CorePartitionTopology
    $tm = [ordered]@{}; foreach ($k in @($topo.map.Keys | sort)) { $tm[$k] = $topo.map[$k] }
    $rec.topology = $tm; $rec.topologyReason = $topo.reason
    $rec.topologyCheck = Test-CorePartitionMaskClass $topo.map $bench @($lm, $hm)
    # r10 B4 (sol r9 B4 = adversary r9 5592421d A3): one object per load session. A worker reads only its own session's stop flag and adds only to
    # its own session's bytes, so a worker that outlives Join (descheduled) can never enter a later session; Halt() (pwsh binds no instance method named End) returns false when any worker
    # did not join, and the owning instance records it (loadJoined), which the job refuses for that session (load-worker-not-joined).
    if ($threads -gt 0) {
        Add-Type -TypeDefinition @"
using System.Threading;
public sealed class MlvCorePartitionLoad {
    volatile bool stop; long total; Thread[] w;
    public MlvCorePartitionLoad(int n, int mib) {
        w = new Thread[n];
        for (int i = 0; i < n; i++) {
            w[i] = new Thread(() => {
                long[] b = new long[(long)mib * 131072];
                while (!stop) { for (int j = 0; j < b.Length; j++) { b[j]++; } Interlocked.Add(ref total, (long)b.Length * 8); }
            });
            w[i].IsBackground = true; w[i].Priority = ThreadPriority.BelowNormal; w[i].Start();
        }
    }
    public bool Halt() { stop = true; bool ok = true; foreach (Thread t in w) { ok &= t.Join(5000); } return ok; }
    public long Bytes { get { return Interlocked.Read(ref total); } }
}
"@
    }
    $cat = [Diagnostics.PerformanceCounterCategory]::new('Processor Information')
    $prev = $cat.ReadCategory()
    Write-CorePartitionNewFile $ready ([Convert]::ToHexString($hk.ComputeHash($u8.GetBytes("ready:$PID"))))
    $appName = [IO.Path]::GetFileNameWithoutExtension($exe)
    # sol r4 CP-02: every same-path process a 200 ms poll sees once the launch instant is known is tracked (key pid,start) until a poll sees it gone
    # (goneUtcTicks): started after the launch in instances, before it in others (adversary r5 A1), so a second process alive beside the measured app
    # across a poll is on the record. One whose whole lifetime falls between two polls is not (LIMIT A3, CORE-PARTITION-PROCESS-START-EVENTS-1).
    # The load runs for the instance that owns it ($own), the first found while none does.
    # CORE-PARTITION-SAME-PATH-HANDOVER-RACE-1: a failed read at first sight settles nothing at once. $pn holds, by pid, each same-name process not readable
    # yet (Path goes through MainModule, which cannot read a process whose loader has not run; StartTime can fail on its own) with its real first sight,
    # and every later poll reads it again. Only a Path read late recovers; a start unread at first sight never does (r3). One still unread when it leaves
    # the enumeration or when the helper stops is recorded unidentified ($un).
    $live = @{}; $seen = @{}; $own = $null
    $ns = $dt::UtcNow.AddSeconds(1)
    $t0 = $dt::UtcNow
    # r9 (Dot 1 = adversary r8 aeacec83 A1): each pass polls every tracked process BEFORE it looks for the stop file, so the job's stop (written
    # after the runner saw the app exit) finds the exit observed (goneUtcTicks + monotonic goneMs, the coverage end); a stop that arrives while the
    # app is alive leaves it unobserved, which the job refuses (coverage-stop-before-runner-exit). aliveMs: the monotonic ms of the last poll that saw it alive.
    # adversary r9 (5592421d) A1: the stop file is looked for only after the pass's same-path enumeration too, so the final pass also records a
    # process that started since the previous enumeration (it is then refused as an overlap when it was alive beside the app).
    while ($true) {
        [void](& $clk)
        if ($cw.ElapsedMilliseconds -ge $deadline) { $rec.endedBy = 'deadline'; break }
        foreach ($k in @($live.Keys)) {
            $q = $live[$k]
            # r10 B1 (sol r9 B1 = adversary r9 8cf7e883 A1): the alive stamp and the load byte count are read BEFORE the liveness query, so a helper
            # descheduled after the query can only make aliveMs earlier (the gap to goneMs, the endpoint bound, longer), never charge post-exit work
            $mo = & $ms; if ($k -eq $own -and $loadOn) { $bn = $ld.Bytes }
            # A failed query proves neither: the getter's throw reaches here as $null, not through the catch. That is no exit, since the seen key would stop the process
            # being tracked again and the job accepts an observed exit as coverage; and it is no alive stamp, since it can be a successor this user cannot open.
            $gone = $null; try { $q.p.Refresh(); $gone = $q.p.HasExited } catch { }
            # CORE-PARTITION-HELPER-PID-REUSE-1 (adversary A1 on 74c7d7d3, #696 r14b): for a process tracked with no handle held ($q.r.pinned false: its handle
            # did not open when it was tracked) the query above opens the pid, so once the pid is reused it reads the new process. So every poll that does not see
            # it gone, pinned or not, re-reads the birth identity on the pid AFTER that query, through a fresh process object (StartTime is cached by an object
            # after its first read: r5 sol B1), and compares it as the tracking key does (start ticks, the exe's path). Three outcomes: a start or a path read
            # that differs is another process on the pid, so it is gone at this poll and nothing after it is credited; a start and a path that both read and
            # match leave the query's answer; otherwise (a read failed) only a held handle ($q.r.pinned: it keeps the pid from being reused) leaves it, and with
            # none the poll is unknown ($gone $null: no alive stamp and no exit). A successor with the same start and path cannot be told from the process by
            # any read on the pid (adversary A1 on aa71dd11), so the job refuses a measured app not pinned.
            if (!$gone) {
                $f = $s = $x = $null; try { $f = Get-Process -Id $q.r.pid -ea 0; $s = $f.StartTime.ToUniversalTime().Ticks } catch { }; try { $x = [string]$f.Path } catch { }
                if (($s -and $s -ne $q.r.startUtcTicks) -or ($x -and !(& $ie $x))) { $gone = $true } elseif (!($s -and $x -or $q.r.pinned)) { $gone = $null }
            }
            if ($gone -eq $false) {
                try { $q.r.affinityLast = [int64]$q.p.ProcessorAffinity; $q.r.priorityLast = [string]$q.p.PriorityClass } catch { }
                $q.r.lastSeenUtcTicks = & $clk; $q.r.aliveMs = $mo; if ($k -eq $own -and $loadOn) { $lb = $bn }
            } elseif ($gone) {
                if ($k -eq $own) { if ($loadOn) { $q.r.loadJoined = $ld.Halt(); $loadOn = $false; & $lc $q.r }; $own = $null }
                # r5: 2 marks a retired tracked key: its liveness query saw the process exit, or (CORE-PARTITION-HELPER-PID-REUSE-1) the identity re-read
                # above read another process on its pid. Either way a later listing that carries the key is another process (seen below).
                $q.r.goneUtcTicks = & $clk; $q.r.goneMs = & $ms; $live.Remove($k); $seen[$k] = 2
            }
        }
        if ($null -eq $lu -and $lf -and (Test-Path -LP $lf)) {
            try { $lu = $dt::new([int64]([IO.File]::ReadAllText($lf).Trim()), [DateTimeKind]::Utc) } catch { }
        }
        if ($null -ne $lu) {
            # r10 B1 (class): a newly found process's alive stamp is the time before the enumeration that saw it. r10 B3 (sol r9 B3 = adversary r9
            # 8cf7e883 A3): firstMs, the monotonic time after that enumeration, and the wall first-seen stamp through $clk (which samples the clock
            # gap), so the job can order each process's start, first sight and exit and prove concurrency on the monotonic clock alone.
            $me = & $ms
            $ps = @(Get-Process -Name $appName -ea 0)
            foreach ($p in $ps) {
                # The handle is opened before the reads and kept with a pending entry ($pe.o). While the process it holds has not exited, that process holds the pid,
                # so every read on the pid since the handle opened is its own (adversary pass 4 on 203a5bb1: an equal start is no identity). No handle, no recovery.
                $h = try { $p.Handle } catch { }
                $pp = $null; try { $pp = [string]$p.Path } catch { }
                $pst = $null; try { $pst = $p.StartTime.ToUniversalTime() } catch { }
                $k = "$($p.Id),$($pst.Ticks)"
                # A seen key settles nothing pending on its pid (r4, adversary pass 6 A1 on 0a40778b): an entry pends only with its start unread or another key, and a
                # successor can get a gone process's exact start, so the entry refuses, as on the base. A tracked process whose reads fail once refuses too (hub ruling).
                # r5 (sol r4 blocker = adversary pass 7 A1 on 00e5f732, hub ruling 1 of HUB-TICK 20261106T1439Z): a gone tracked key (2) read with its Path unread is a
                # successor never identified, so it is recorded unidentified, never skipped; the key then goes back to 1, so it is recorded once. A key whose process
                # is still tracked (1) is skipped as before. An exited process is never listed, even while its handle is held (measured r5).
                # CORE-PARTITION-HELPER-PID-REUSE-1 (adversary A1 on 4fdc1512): so a listing that carries a gone key is always a successor with the gone process's
                # exact start, and one whose Path reads as the exe is a same-path process alive now: recorded unidentified too (it was skipped, which hid an
                # overlap once the identity re-read retired an unpinned process). Only a Path read at another exe is skipped (no same-path process).
                if ($seen[$k]) { if ($pn[$p.Id] -or ($seen[$k] -gt 1 -and !($pp -and !(& $ie $pp)))) { & $un $p.Id; $seen[$k] = 1 }; continue }
                $pe = $pn[$p.Id]
                # The start read at first sight ($pe.s) is a pending pid's identity, whatever the clock did since: any other start on that pid is a process on a recycled
                # pid, and the one first listed ended unread. With no start read at first sight nothing can prove identity (r3, HUB RULING 2026-11-06, adversary A1/A2 on
                # 6180c3e7): a successor can start between the enumeration and any stamp taken after it, and the clock can step after the last gap sample. So any start
                # read later on that pid refuses, as on the base; only a Path read late, with the start read at first sight, recovers, and only while the process
                # held since then has not exited (checked after this pass's reads; HasExited on a held handle is that process's, never the pid's next one).
                if ($pe -and $pst -and ($pst.Ticks -ne $pe.s -or $pe.o.HasExited -ne $false)) { & $un $p.Id; $pe = $null }
                # A read that fails settles nothing, on a pid being tracked too: both reads failing cannot be told from that process exiting. A read at another path
                # with no start cannot say which process it read, so it clears nothing. With no handle nothing can recover, so it is recorded at once, as on the base.
                if (!$pp -or ((& $ie $pp) -and !$pst)) { if ($pe) { } elseif ($h) { $pn[$p.Id] = @{ s = $pst.Ticks; o = $p; f = & $clk; m = & $ms } } else { & $un $p.Id; $seen[$k] = 1 } }
                elseif ($pst) { $pn.Remove($p.Id) }
                if ((& $ie $pp) -and $pst) {
                    # firstSeenUtcTicks and firstMs are the real first sight, also for a process classed late; aliveMs is this poll's, the first it can vouch for.
                    $seen[$k] = 1; $fs = & $clk; if (!$pe) { $pe = @{ f = $fs; m = & $ms } }
                    $r = [ordered]@{ pid = $p.Id; startUtcTicks = $pst.Ticks; firstSeenUtcTicks = $pe.f; lastSeenUtcTicks = $fs; firstMs = $pe.m; goneUtcTicks = $null; aliveMs = $me; goneMs = $null; affinityFirst = $null; affinityLast = $null; priorityFirst = $null; priorityLast = $null; loadSec = 0.0; loadBytes = [int64]0; loadJoined = $null; pinned = !!$h }
                    try { $r.affinityFirst = [int64]$p.ProcessorAffinity; $r.affinityLast = $r.affinityFirst; $r.priorityFirst = [string]$p.PriorityClass; $r.priorityLast = $r.priorityFirst } catch { $errs.Add("app-read: $($_.Exception.Message)") }
                    $live[$k] = @{ p = $p; r = $r }
                    if ($pst -lt $lu) { $others.Add($r) }
                    else {
                        $ins.Add($r)
                        if ($null -eq $own) { $own = $k; if ($threads -gt 0) { $ld = [MlvCorePartitionLoad]::new($threads, 32); $loadOn = $true; $ls0 = & $ms; $lb = 0; $rec.load.sessions++ } }
                    }
                }
            }
            # adversary r14b (c05dc76b) A1: a same-name process whose path (or, on the app's path, start time) was never read cannot be ruled out as a
            # competing instance, so it is recorded unidentified (the job refuses same-path-instance-unidentified), never dropped
            foreach ($i in @($pn.Keys)) { if ($ps.Id -notcontains $i) { & $un $i } }
        }
        if (Test-Path -LiteralPath $stop) { $rec.endedBy = 'stop-file'; break }
        if ($dt::UtcNow -ge $ns) {
            $ns = $ns.AddSeconds(1)
            try {
                $now = $cat.ReadCategory()
                $names = @($now['% Processor Time'].Keys | % { [string]$_ } | ? { $_ -match '^\d+,\d+$' } | sort { $g = $_.Split(','); [int]$g[0] * 1000 + [int]$g[1] })
                $vals = @{}
                foreach ($cn in @('% Processor Time', 'Processor Frequency', '% Processor Performance', 'Parking Status')) {
                    $arr = New-Object object[] $names.Count
                    for ($i = 0; $i -lt $names.Count; $i++) {
                        try { $a = $prev[$cn][$names[$i]]; $b = $now[$cn][$names[$i]]; if ($null -ne $a -and $null -ne $b) { $arr[$i] = [math]::Round([double][Diagnostics.CounterSample]::Calculate($a.Sample, $b.Sample), 2) } } catch { }
                    }
                    $vals[$cn] = $arr
                }
                $sm.Add([ordered]@{ tMs = [int](($dt::UtcNow - $t0).TotalMilliseconds); m = $cw.ElapsedMilliseconds; app = $false; appPid = $(if ($null -ne $own) { $live[$own].r.pid }); inst = $names; time = $vals['% Processor Time']; freq = $vals['Processor Frequency']; perf = $vals['% Processor Performance']; park = $vals['Parking Status'] })
                $prev = $now
            } catch { if ($errs.Count -lt 20) { $errs.Add("sample: $($_.Exception.Message)") } }
        }
        Start-Sleep -m 200
    }
} catch { $errs.Add("helper: $($_.Exception.Message)") }
finally {
    try { if ($loadOn) { $o = $live[$own].r; $o.loadJoined = $ld.Halt(); & $lc $o } } catch { $errs.Add("load-end: $($_.Exception.Message)") }
    try { $self = [Diagnostics.Process]::GetCurrentProcess(); $self.Refresh(); $rec.helperAffinityObserved = [int64]$self.ProcessorAffinity; $rec.helperPriorityObserved = [string]$self.PriorityClass } catch { }
    # still unread as the helper stops: the same refusal as one that left unread
    foreach ($i in @($pn.Keys)) { & $un $i }
    $rec.instances = $ins.ToArray(); $rec.others = $others.ToArray()
    # sol r4 CP-02 (was the longest instance): the app is the instance whose pid the job hands over after the smoke run (the runner's launched
    # process); none, or two with that pid, binds nothing. Only its samples are app samples and the load totals are its own (sol r4 A2).
    $mp = [int64]0; try { $mp = [int64]([IO.File]::ReadAllText([string]$env:MLV_CP_MEASURED).Trim()) } catch { }
    $m = @($ins | ? { $_.pid -eq $mp })
    $app = $(if ($m.Count -eq 1) { $m[0] })
    $rec.measuredPid = $mp; $rec.app = $app
    # r9 (Dot 4): a sample stamped after the app's last observed-alive poll is not its own
    foreach ($smp in $sm) { $smp.app = ($null -ne $app -and $smp.appPid -eq $app.pid -and $smp.m -le $app.aliveMs) }
    if ($null -ne $app) { $rec.load.seconds = $app.loadSec; $rec.load.bytes = $app.loadBytes; $rec.load.joined = $app.loadJoined }
    $rec.samples = $sm.ToArray(); $rec.errors = $errs.ToArray(); $rec.endedUtc = $dt::UtcNow.ToString('o')
    if (-not $rec.endedBy) { $rec.endedBy = 'error' }
    # sol r6 CP-06: the record, then its HMAC-SHA256 under the per-job key (MLV_CP_NONCE, which is never written anywhere) beside it. A refused
    # CreateNew throws out of this finally, so the helper exits non-zero; the job accepts the record only after an exit code of 0.
    [void](& $clk)
    $j = $rec | ConvertTo-Json -Depth 8 -Compress
    Write-CorePartitionNewFile $op $j
    Write-CorePartitionNewFile "$op.mac" ([Convert]::ToHexString($hk.ComputeHash($u8.GetBytes($j))))
}
exit 0
'@
# Generation-time refusals (typed CORE_PARTITION_*); with every argument unset this returns zeros and nothing else changes.
$corePartitionArgs = Assert-CorePartitionArgs $BenchAffinityMask $PartitionLoadMask $PartitionLoadThreads ([bool]$CorePartitionTelemetry) $CorePartitionHelperMask

# CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: generation-time refusals for the seek list (the app re-checks the same rules, exit 2).
$hasContactSheetSeekFrames = $PSBoundParameters.ContainsKey('ContactSheetSeekFrames')
if ($hasContactSheetSeekFrames) {
    if (-not ($ContactSheet -and $ContactSheetPairedSeek)) {
        throw 'CONTACT_SHEET_SEEK_FRAMES_INVALID -ContactSheetSeekFrames is only for a paired seek capture (-ContactSheet -ContactSheetPairedSeek)'
    }
    $seekFramesList = @($ContactSheetSeekFrames)
    if ($seekFramesList.Count -ne $ContactSheetFrames) {
        throw "CONTACT_SHEET_SEEK_FRAMES_INVALID -ContactSheetSeekFrames must hold exactly -ContactSheetFrames ($ContactSheetFrames) frames, not $($seekFramesList.Count)"
    }
    for ($seekFrameIndex = 0; $seekFrameIndex -lt $seekFramesList.Count; $seekFrameIndex++) {
        $seekFrame = $seekFramesList[$seekFrameIndex]
        if ($seekFrame -lt 0 -or $seekFrame -gt 999999999) {
            throw "CONTACT_SHEET_SEEK_FRAMES_INVALID -ContactSheetSeekFrames item $seekFrameIndex must be 0..999999999"
        }
        if ($seekFrameIndex -gt 0 -and $seekFrame -le $seekFramesList[$seekFrameIndex - 1]) {
            throw "CONTACT_SHEET_SEEK_FRAMES_INVALID -ContactSheetSeekFrames must be strictly ascending (item $seekFrameIndex)"
        }
    }
}
if ($PlaybackRenderLookaheadFrames -ge 0 -and -not $LookPaceLeg) {
    throw 'DUAL_VENUE_LOOKAHEAD_NEEDS_LOOK_PACE_LEG -PlaybackRenderLookaheadFrames is only for a -LookPaceLeg run (the lookahead A/B)'
}
if ($LookPaceLeg -and ($ContactSheet -or -not $ForceLookAssist)) {
    throw 'DUAL_VENUE_LOOK_PACE_LEG_SHAPE -LookPaceLeg is -ForceLookAssist WITHOUT -ContactSheet (a capture-free pace leg)'
}
if ($ForceLookAssist -and -not $ContactSheet -and -not $LookPaceLeg) {
    throw 'DUAL_VENUE_LOOK_REQUIRES_CONTACT_SHEET -ForceLookAssist (a LOOK leg) needs -ContactSheet: the look is judged on the contact sheet'
}
$hasLookReceipt = -not [string]::IsNullOrEmpty($LookReceiptPath)
if ($hasLookReceipt -and -not ($ForceLookAssist -and ($ContactSheet -or $LookPaceLeg))) {
    throw 'DUAL_VENUE_LOOK_RECEIPT_REQUIRES_LOOK_LEG -LookReceiptPath is only for a LOOK leg (-ForceLookAssist -ContactSheet) or a capture-free pace leg (-ForceLookAssist -LookPaceLeg)'
}
if ($hasLookReceipt) {
    $lookReceiptBytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $LookReceiptPath).ProviderPath)
    $lookReceiptHasher = [System.Security.Cryptography.SHA256]::Create()
    try { $lookReceiptSha256 = ([BitConverter]::ToString($lookReceiptHasher.ComputeHash($lookReceiptBytes)) -replace '-', '').ToLowerInvariant() } finally { $lookReceiptHasher.Dispose() }
    $lookReceiptBase64 = [Convert]::ToBase64String($lookReceiptBytes)
}
if (-not [string]::IsNullOrWhiteSpace($PlaybackProcessing)) {
    # CPU-DUALISO-REDUCED-ISO-NOTCH-1: only a job that asks for a playback processing mode carries it; every other job is unchanged.
    $template = Edit-DualVenueTemplate $template '-UsePersistedPlaybackSettings ' ("-UsePersistedPlaybackSettings -PlaybackProcessing $PlaybackProcessing ")
}
if ($PlaybackDebayer.Length -gt 0) {
    # VENUE-LEG-PLAYBACK-DEBAYER-ARG-1: only a job that asks for a debayer carries it. The value is compared ordinally (ValidateSet is linguistic: it takes a soft hyphen).
    if (-not ([string]::Equals($PlaybackDebayer, 'bilinear', [StringComparison]::Ordinal) -or [string]::Equals($PlaybackDebayer, 'amaze', [StringComparison]::Ordinal))) {
        throw 'DUAL_VENUE_PLAYBACK_DEBAYER_INVALID -PlaybackDebayer must be exactly bilinear or amaze'
    }
    if ($Backend -notmatch '\A(?:cuda|cpu)\z') {
        # (ValidateSet and -ne take c<U+00AD>pu for cpu; the job would carry that token)
        throw 'DUAL_VENUE_PLAYBACK_DEBAYER_BACKEND_INVALID -PlaybackDebayer needs -Backend spelled cuda or cpu'
    }
    if ($PlaybackDebayer -ceq 'bilinear' -and $Backend -ne 'cpu') {
        throw 'DUAL_VENUE_PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED -PlaybackDebayer bilinear needs -Backend cpu (the CUDA texture route always debayers with AMaZE)'
    }
    $template = Edit-DualVenueTemplate $template '-UsePersistedPlaybackSettings ' ("-UsePersistedPlaybackSettings -PlaybackDebayer $PlaybackDebayer ")
}
if ($DisableLookAssist) {
    # UPSTREAM-CPU-BASELINE-1: only a job that asks for Look Assist off carries -DisableLookAssist; every other job is unchanged.
    if ($ForceLookAssist) { throw 'DUAL_VENUE_LOOK_ASSIST_CONFLICT -DisableLookAssist cannot be combined with -ForceLookAssist (a look or pace leg forces Look Assist on)' }
    $template = Edit-DualVenueTemplate $template '-RequireLookAssist:`$false -Scope none' '-RequireLookAssist:`$false -DisableLookAssist -Scope none'
}
$isCpuBackend = ($Backend -eq 'cpu')
if ($isCpuBackend -and $DisablePaintPerSubmit) {
    throw 'DUAL_VENUE_CPU_BACKEND_CONFLICT -DisablePaintPerSubmit sets a GPU-window env (MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT) and is CUDA-path only; it cannot be combined with -Backend cpu'
}
if (-not [string]::IsNullOrWhiteSpace($QualityMode)) {
    # CPU-DUALISO-PREVIEW-SCALE-VERIFY-1: only a job that asks for a quality mode carries it; every other job is unchanged.
    if (-not $isCpuBackend) { throw 'DUAL_VENUE_QUALITY_MODE_CPU_ONLY -QualityMode needs -Backend cpu: the CUDA texture route needs Phase 3' }
    $template = Edit-DualVenueTemplate $template "'MLVAPP_PLAYBACK_QUALITY_MODE=phase3_hq'," "'MLVAPP_PLAYBACK_QUALITY_MODE=$QualityMode',"
}
$isVariant = ($Venue -ne 'bachelor') -or $isCpuBackend -or [bool]$ForceLookAssist
if ($isVariant) {
    $variantVars = "`$Backend = '$Backend'`n`$LookLeg = $(if ($ForceLookAssist) { '$true' } else { '$false' })`n`$LookPaceLeg = $(if ($LookPaceLeg) { '$true' } else { '$false' })`n`$LookFlavor = '$LookFlavor'`n`$DeclaredVenue = '$Venue'`n`$ExpectedHostName = '$($venueExpectedHost.Replace("'", "''"))'"
    $template = Edit-DualVenueTemplate $template '$DisablePaintPerSubmit = __DISABLE_PAINT_PER_SUBMIT__
' ('$DisablePaintPerSubmit = __DISABLE_PAINT_PER_SUBMIT__
' + $variantVars + "`n")
    # P6: the declared venue must agree with the run-time detection on the host that runs the job.
    $template = Edit-DualVenueTemplate $template "Write-JobTrace 'step display-wake start'
" @'
Write-JobTrace 'step venue-host-check'
$detectedVenue = Get-AttrCudaMeasurementVenue
$hostNameNow = [string]$env:COMPUTERNAME
if ($detectedVenue -ne $DeclaredVenue -or $hostNameNow -ine $ExpectedHostName) {
    [void](New-AttrCudaDirectory -Path (Join-Path $Root 'outbox'))
    [void](New-AttrCudaDirectory -Path $Pub)
    Save-Json ([ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='VENUE_HOST_MISMATCH'
        fixtureRehearsal=$FixtureRehearsal
        declaredVenue=$DeclaredVenue; detectedVenue=$detectedVenue; hostName=$hostNameNow; expectedHost=$ExpectedHostName
        sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }) (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=VENUE_HOST_MISMATCH DECLARED=$DeclaredVenue DETECTED=$detectedVenue HOST=$hostNameNow EXPECTED_HOST=$ExpectedHostName ARTIFACTS=$Pub"
    exit 29
}
Write-JobTrace 'step display-wake start'

'@
}
if ($isCpuBackend) {
    # A1: no GPU env of any kind. The eligibility-diag env is MLVAPP_GPU_* too, so it goes; the
    # GL-window/viewport envs only serve the GPU presentation path and go with it.
    $template = Edit-DualVenueTemplate $template ") + `$telemetryArmEnvs + @(" ") + @(`$telemetryArmEnvs | Where-Object { `$_ -notlike 'MLVAPP_GPU_*' }) + @("
    $template = Edit-DualVenueTemplate $template "    'MLVAPP_GPU_PLAYBACK_RECON=1',
    'MLVAPP_GPU_PLAYBACK_RECON_BACKEND=cuda',
    ('MLVAPP_GPU_PLAYBACK_RECON_DLL=' + `$reconDll),
    'MLVAPP_GPU_PLAYBACK_RECON_ASYNC_H2D=0',
    'MLVAPP_EXPERIMENTAL_GPU_PROCESSING=1',
    'MLVAPP_EXPERIMENTAL_GPU_AMAZE_DEBAYER=1',
    'MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT=1',
    'MLVAPP_VIEWPORT_PRESENT_DIAG=1',
    'MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT=1',
    'MLVAPP_EXPERIMENTAL_GPU_AMAZE_TEXTURE_PRESENT=1',
    'MLVAPP_GPU_PLAYBACK_RECON_RETAIN_DEVICE_OUTPUT=1',
" ''
    # exit 13/14 stay CUDA-only; the cpu leg has its own inverted check (exit 28) just below them.
    # DVE-LEG-TERMINALS-1 item 2: docs/dual-venue-evidence.md -- "CPU frame rate is informational ... never gates a card" -- but the smoke runner's own
    # skipped/unpresented-frame limit (default 0.5, -MaxSkippedOrUnpresentedRatio) failed a cpu leg on Ultra-Magnus (56.17% > 50%: SMOKE_RUN_FAILED, exit 18,
    # no frame, no sheet). A cpu leg passes the limit's ceiling (the ratio cannot exceed 1), so the runner never fails it on that ratio; the ratio is a measured
    # field of the success summary (below). A cuda leg's command is untouched. No other gate is relaxed: clip length, loop / replay, nonce and settings isolation
    # are enforced by the runner and the receipt oracle, and the job passes none of them as a switch.
    $cpuPaceSwitch = if ($cpuPlayPaceInformational) { ' -CpuPlayPaceInformational' } else { '' }
    $template = Edit-DualVenueTemplate $template ' -Scope none -FrameTelemetry' (' -Scope none -MaxSkippedOrUnpresentedRatio 1' + $cpuPaceSwitch + ' -FrameTelemetry')
    $template = Edit-DualVenueTemplate $template 'if (-not $verdict.admitted) {' 'if ($Backend -ne ''cpu'' -and -not $verdict.admitted) {'
    $template = Edit-DualVenueTemplate $template 'if ($gpuFramesTotal -le 0) {' 'if ($Backend -ne ''cpu'' -and $gpuFramesTotal -le 0) {'
    $template = Edit-DualVenueTemplate $template 'if ($gpuSummary.cpuFrames -gt 0) {' 'if ($Backend -ne ''cpu'' -and $gpuSummary.cpuFrames -gt 0) {'
    # DVE-WAIT-FAILURE-FRAMES-BACKEND-GATE-1: a cpu leg's frames are vouched by the inverse counters (cpu frames, no gpu frame).
    $template = Edit-DualVenueTemplate $template '$waitFailureCountersContradictLeg = -not ($waitFailureGpuFramesTotal -gt 0 -and [int64]$waitFailureGpuSummary.cpuFrames -le 0)' '$waitFailureCountersContradictLeg = -not ($waitFailureGpuFramesTotal -le 0 -and [int64]$waitFailureGpuSummary.cpuFrames -gt 0)'
    # DVE-PRESENTMON-EVIDENCE-1 item 2: the display-report-failure branch states the same gate; the cpu variant swaps in the same inverse (that branch is not reached by a
    # cpu leg today -- PresentMon is informational there, see below -- but its text must never carry the cuda rule into a cpu job).
    $template = Edit-DualVenueTemplate $template '$parseFailureCountersContradictLeg = -not ($gpuFramesTotal -gt 0 -and [int64]$gpuSummary.cpuFrames -le 0)' '$parseFailureCountersContradictLeg = -not ($gpuFramesTotal -le 0 -and [int64]$gpuSummary.cpuFrames -gt 0)'
    # DVE-PRESENTMON-EVIDENCE-1 item 3 (hardening DVE-CPU-PRESENTMON-WAIT-GATES-1): docs/dual-venue-evidence.md -- PresentMon is informational on cpu -- but the wait-failure
    # branch had no cpu override, so a cpu leg whose playback passed ended FAIL PRESENTMON_UNAVAILABLE (exit 23) the moment PresentMon hung or lost its stop. A cpu job skips that
    # terminal: the run continues through its own gates, and the non-gating override below records presentMonStatus 'unavailable' with the wait failure's reason. A cuda job
    # keeps the terminal. The capture evidence (streams, csvEverExisted) is published before the branch either way.
    $template = Edit-DualVenueTemplate $template 'if ($null -ne $presentMonWaitError) {' 'if ($null -ne $presentMonWaitError -and $Backend -ne ''cpu'') {'
    $template = Edit-DualVenueTemplate $template '$stats = [ordered]@{}
' @'
if ($Backend -eq 'cpu' -and ($gpuSummary.cpuFrames -le 0 -or $gpuFramesTotal -gt 0)) {
    [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub)
    $cpuMismatch = [ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='CPU_BACKEND_PATH_MISMATCH'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        backend=$Backend
        gpuSummary=$gpuSummary; gpuFramesTotal=$gpuFramesTotal; display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }
    Save-Json $cpuMismatch (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=CPU_BACKEND_PATH_MISMATCH CPU_FRAMES=$($gpuSummary.cpuFrames) GPU_FRAMES=$gpuFramesTotal $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 28
}
$stats = [ordered]@{}

'@
    # PresentMon is informational on the cpu backend: a non-OK report is taken through the same
    # non-gating path the DISPLAY_ASLEEP override already uses, with its status left as 'unavailable'.
    # (PowerShell's -and/-or have EQUAL precedence, so the cpu clause is its own statement.)
    $template = Edit-DualVenueTemplate $template '$displayAsleepOverridden =
    ($displayReport.status -eq ''DISPLAY_ASLEEP'') -and' '$displayAsleepOverridden = [bool]($Backend -eq ''cpu'' -and ($displayReport.status -ne ''OK'' -or $null -ne $presentMonWaitError))
if (-not $displayAsleepOverridden) { $displayAsleepOverridden =
    ($displayReport.status -eq ''DISPLAY_ASLEEP'') -and'
    $template = Edit-DualVenueTemplate $template '    $displayAsleepForegroundVerification.verified
$displayAsleepOverride = [ordered]@{' '    $displayAsleepForegroundVerification.verified }
$displayAsleepOverride = [ordered]@{'
    $template = Edit-DualVenueTemplate $template '"PresentMon reported DISPLAY_ASLEEP (reason: $($displayReport.reason)) -- not trusted " +' '"PresentMon reported $($displayReport.status) (reason: $($displayReport.reason))$(if ($null -ne $presentMonWaitError) { "; its stop/wait failed: $presentMonWaitError" }) on the cpu backend, where PresentMon is informational and never gating. Text below is the cuda-path override note and applies only if the status is DISPLAY_ASLEEP: not trusted " +'
}
if ($isCpuBackend -or $ForceLookAssist) {
    $template = Edit-DualVenueTemplate $template '$contactSheetBackendLabel = if ($FixtureRehearsal) { ''fixture'' } else { ''cuda'' }' '$contactSheetBackendLabel = if ($FixtureRehearsal) { "fixture-$Backend" } else { $Backend }'
}
if ($ForceLookAssist) {
    # A2: the runner is told Look Assist is REQUIRED -- it fails the leg closed if Look Assist did not
    # settle and apply. -DisableLookAssist is never passed. Look Assist is FORCED by the job, never inherited
    # from the venue: since PLAYBACK-CLIP-LENGTH-ENFORCE-4 an automation run reads a run-scoped settings store
    # (automation_settings::isolate()), so the venue's persisted "use default receipt" setting (which could have
    # reset Look Assist off) is never read, and this job no longer seeds the venue's registry.
    $template = Edit-DualVenueTemplate $template '-RequireLookAssist:`$false -Scope none' '-RequireLookAssist:`$true -Scope none'
    if ($hasLookReceipt) {
        # LOOK-ASSIST-FILM-FLAVOR-2 r2: the receipt ships inline (base64 + sha256), is written into the work dir and re-verified before anything plays, and
        # reaches the smoke runner as -Receipt, exactly once. A mismatch ends the job typed (LOOK_RECEIPT_SHA_MISMATCH, exit 31) before the app launches.
        # VENUE-SESSION-LOCKED-REFUSAL-1 r4: was exit 30, which this job's header already gives to SESSION_LOCKED_OWNER_ONLY (the two landed concurrently).
        $template = Edit-DualVenueTemplate $template "`$TelemetryArm = '__TELEMETRY_ARM__'
" ("`$LookReceiptBase64 = '$lookReceiptBase64'
`$LookReceiptSha256 = '$lookReceiptSha256'
`$TelemetryArm = '__TELEMETRY_ARM__'
")
        $template = Edit-DualVenueTemplate $template @'
$envList = "'" + ($envs -join "','") + "'"
'@ @'
$lookReceiptPayload = Read-AttrCudaBase64Payload -Base64 $LookReceiptBase64
$LookReceiptJobPath = Join-Path $Work 'look-receipt.marxml'
if ($lookReceiptPayload.sha256 -ceq $LookReceiptSha256) { [void](Publish-AttrCudaBytes -Path $LookReceiptJobPath -Bytes $lookReceiptPayload.bytes) }
if ($lookReceiptPayload.sha256 -cne $LookReceiptSha256 -or -not (Test-Path -LiteralPath $LookReceiptJobPath -PathType Leaf) -or (Get-Sha $LookReceiptJobPath 'look-receipt').ToLowerInvariant() -cne $LookReceiptSha256) {
    [void](New-AttrCudaDirectory -Path $Pub)
    Save-Json ([ordered]@{ schema='playback-attr-3-cuda-venue.v1'; result='LOOK_RECEIPT_SHA_MISMATCH'; fixtureRehearsal=$FixtureRehearsal; lookReceiptSha256=$LookReceiptSha256; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub }) (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=LOOK_RECEIPT_SHA_MISMATCH ARTIFACTS=$Pub"
    exit 31
}
$envList = "'" + ($envs -join "','") + "'"
'@
        $template = Edit-DualVenueTemplate $template '-RequireLookAssist:`$true -Scope none' '-RequireLookAssist:`$true -Receipt $(ConvertTo-PsSingleQuoted $LookReceiptJobPath) -Scope none'
    }
    if ($LookFlavor -ne 'classic') {
        $template = Edit-DualVenueTemplate $template "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
" "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
    ('MLVAPP_LOOK_ASSIST_FLAVOR=' + `$LookFlavor),
"
    }
    if ($LookPaceLeg -and $PlaybackRenderLookaheadFrames -ge 0) {
        $template = Edit-DualVenueTemplate $template "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
" "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
    'MLVAPP_PLAYBACK_RENDER_LOOKAHEAD_FRAMES=$PlaybackRenderLookaheadFrames',
"
    }
}
# PLAYBACK-LJ92-DECODE-THROUGHPUT-1: any leg (speed, look, cuda or cpu) may pin the raw-uint16 prefetch decoder count.
if ($RawPrefetchDecoders -ge 0) {
    $rawPrefetchEnv = if ($RawPrefetchDecoders -eq 0) { 'MLVAPP_DISABLE_RAW_UINT16_PREFETCH=1' } else { "MLVAPP_RAW_UINT16_PREFETCH_DECODERS=$RawPrefetchDecoders" }
    $template = Edit-DualVenueTemplate $template "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
" "    'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',
    '$rawPrefetchEnv',
"
}
if ($isVariant) {
    # DVE-LEG-TERMINALS-1 item 1: a variant's PresentMon wait-failure summary states its backend like every other variant summary (a cpu run's backend is read from
    # it); the counters themselves are in the default template.
    $template = Edit-DualVenueTemplate $template '        gpuFramesTotal=$waitFailureGpuFramesTotal
' '        gpuFramesTotal=$waitFailureGpuFramesTotal
        backend=$Backend
'
    # DVE-LEG-TERMINALS-1 item 2: a cpu run records the launcher's own skipped/unpresented ratio as a measured field (it no longer gates the run).
    $cpuRatioField = if ($isCpuBackend) { '    skippedOrUnpresentedRatio = $resultJson.validation.skippedOrUnpresentedRatio' + "`n" } else { '' }
    # CPU-LOOK-LEG-PACE-ABORT-1: the cpu leg's pace is MEASURED and informational -- the timeline fps the app's own summary reports over the
    # whole Play, recorded beside the ratio (a leg spec's cpu criteria may read it; nothing gates on it).
    if ($isCpuBackend) {
        $cpuRatioField += '    cpuPaceInformational = ' + $(if ($cpuPlayPaceInformational) { '$true' } else { '$false' }) + "`n" +
            '    cpuPaceTimelineFps = $resultJson.playbackFps.smokeTimelineFps' + "`n"
    }
    $template = Edit-DualVenueTemplate $template '    cpuFrames = $gpuSummary.cpuFrames
' ('    cpuFrames = $gpuSummary.cpuFrames
' + $cpuRatioField + '    backend = $Backend
    declaredVenue = $DeclaredVenue
    lookLeg = ($LookLeg -and -not $LookPaceLeg)
    lookAssistForced = $LookLeg
    lookFlavor = $(if ($LookLeg) { $LookFlavor } else { $null })
    lookFlavorReported = $(if ($LookLeg) { $lfReported = try { [string]$resultJson.log.visualState.look_assist_flavor } catch { '''' }; if ([string]::IsNullOrEmpty($lfReported)) { $lfReported = ''none'' }; $lfReported } else { $null })
    lookFlavorHonored = $(if ($LookLeg) { $lfReported -ceq $LookFlavor } else { $null })
' + $(if ($hasLookReceipt) { '    lookReceiptSha256 = $LookReceiptSha256' + "`n" } else { '' }))
}
# PROCESSED8-MEASURED-BRANCH-HEAVY-LEG-SPEC-1 r5 (sol r4 B1, PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1): a cpu job with -PlaybackProcessing receipt exists to run
# the Processed8 route. The smoke command passes -PreserveExperimentalEnvironment, so an MLVAPP_EXPERIMENTAL_GL_VIEWPORT or MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT
# the venue worker inherited reached the app; it installs the GL surface, shouldUseGpu16PreviewPath() turns true (scopes are off) and every frame runs
# OutputProcessed16 with processed8_measured=0 -- cpu frames and no gpu frame, so the exit-28 gate passed it. Two layers, every cpu job (a cuda job is the
# text it was). The block is the SAME text in every cpu job, so -PlaybackProcessing receipt still adds exactly its own token to the job (pinned by
# test_playback_processing_reaches_the_smoke_command_and_absent_changes_nothing); the job reads whether it is a receipt job from its own smoke command.
# r6: the block is three bracketed regions (PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 >>> / <<<), so the base-commit byte pins (strip_regions in
# test_dual_venue_evidence, shared by test_core_partition_leg) compare a cpu job outside them like every other card's lines:
#   (a) every cpu job removes both flags from its own process environment before the smoke child starts, so neither the runner nor the app inherits one
#       (A1 above: the GL-window/viewport envs only serve the GPU presentation path). They are removed, not set to 0: platform/qt/main.cpp
#       (shouldPreferDesktopOpenGl, shouldShareOpenGlContexts) tests them with qEnvironmentVariableIsSet, so a 0 would still switch shared GL contexts on.
#   (b) a receipt job (Test-AttrSmokeCommandAsksReceipt: $cmd carries the switch -PlaybackProcessing receipt outside its quoted literals, any case) requires the measured session's playback_smoke.processed8_cache_summary line to show
#       Processed8 frames and no Processed16-only frame (processed16_measured counts a Processed8 frame too: RenderFrameThread.cpp
#       processed16StageMeasured), else PROCESSED8_ROUTE_NOT_TAKEN, exit 33. A subset cpu job (Debayered16 by design) is not gated.
if ($isCpuBackend) {
    $template = Edit-DualVenueTemplate $template @'
$envList = "'" + ($envs -join "','") + "'"
'@ @'
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 >>>
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 (a): a cpu leg presents no GL surface, so an inherited GL viewport/window flag never reaches the smoke child.
$glViewportInheritedCleared = @()
foreach ($glViewportFlag in @('MLVAPP_EXPERIMENTAL_GL_VIEWPORT', 'MLVAPP_EXPERIMENTAL_GL_WINDOW_VIEWPORT')) {
    if ($null -ne [Environment]::GetEnvironmentVariable($glViewportFlag)) { $glViewportInheritedCleared += $glViewportFlag }
    # [NullString]::Value, never $null: PowerShell binds $null to a .NET string parameter as '', which sets the flag to empty instead of removing it.
    [Environment]::SetEnvironmentVariable($glViewportFlag, [NullString]::Value)
}
$envs = @($envs | Where-Object { $_ -notmatch '^\s*MLVAPP_EXPERIMENTAL_GL_(WINDOW_)?VIEWPORT\s*=' })
function Get-AttrCpuProcessed8Route([string]$RawLog, [string]$MeasuredSessionId) {
    # The app's one-shot session-end counters (MainWindow.cpp finishPlaybackSmokeTelemetry; LIGHT and HEAVY alike): the LAST line for the measured session.
    # Only a row that NAMES the measured session counts (adversary r5 A1): the app always prints session=, so a row without it (or no measured session id
    # at all) is no evidence for this session and never replaces its counters.
    $last = $null
    foreach ($line in ($RawLog -split "`r?`n")) {
        if ($line -notmatch '(?<!\S)playback_smoke\.processed8_cache_summary ') { continue }
        $values = @{}
        # A key is a whole token (sol r6): it starts at the line start or after whitespace, so the tail of `not-session=7` is not `session=7`.
        foreach ($match in [regex]::Matches($line, '(?<!\S)(?<key>[A-Za-z0-9_]+)=(?<value>\S+)')) { $values[$match.Groups['key'].Value] = $match.Groups['value'].Value }
        if ([string]::IsNullOrWhiteSpace($MeasuredSessionId) -or -not $values.ContainsKey('session') -or $values['session'] -cne $MeasuredSessionId) { continue }
        $last = $values
    }
    $p8 = [int64]-1; $p16 = [int64]-1
    $reason = ''
    if ($null -eq $last) { $reason = 'PROCESSED8_ROUTE_SUMMARY_MISSING' }
    elseif (-not [int64]::TryParse([string]$last['processed8_measured_frames'], [ref]$p8) -or -not [int64]::TryParse([string]$last['processed16_measured_frames'], [ref]$p16) -or $p8 -lt 0 -or $p16 -lt $p8) { $reason = 'PROCESSED8_ROUTE_SUMMARY_UNPARSABLE' }
    elseif ($p8 -le 0) { $reason = 'PROCESSED8_NOT_MEASURED' }
    elseif ($p16 -gt $p8) { $reason = 'PROCESSED16_ROUTE_FRAMES' }
    [pscustomobject]@{
        taken = ($reason -eq '')
        reason = $(if ($reason -eq '') { 'NONE' } else { $reason })
        processed8MeasuredFrames = $(if ($reason -in @('', 'PROCESSED8_NOT_MEASURED', 'PROCESSED16_ROUTE_FRAMES')) { $p8 } else { $null })
        processed16MeasuredFrames = $(if ($reason -in @('', 'PROCESSED8_NOT_MEASURED', 'PROCESSED16_ROUTE_FRAMES')) { $p16 } else { $null })
        processed16OnlyFrames = $(if ($reason -in @('', 'PROCESSED8_NOT_MEASURED', 'PROCESSED16_ROUTE_FRAMES')) { $p16 - $p8 } else { $null })
    }
}
function Test-AttrSmokeCommandAsksReceipt([string]$SmokeCommand) {
    # Only the switch itself counts (adversary r6 A1/A2). Every path and environment entry in the smoke command is a single-quoted literal (ConvertTo-PsSingleQuoted;
    # a quote inside one is doubled), so those are blanked first: an agent root that spells the switch cannot make a subset run a receipt run. The value is matched
    # without regard to case, as the runner's ValidateSet reads it: RECEIPT is a receipt run.
    # The runner switch's name is split so a job without receipt never spells it (such a job's text is pinned free of the name).
    $unquoted = [regex]::Replace($SmokeCommand, "'(?:[^']|'')*'", ' ')
    return [regex]::IsMatch($unquoted, '(?i)\s-Playback' + 'Processing\s+receipt(\s|$)')
}
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 <<<
$envList = "'" + ($envs -join "','") + "'"
'@
    $template = Edit-DualVenueTemplate $template '$stats = [ordered]@{}
' @'
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 >>>
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 (b): a cpu receipt leg that did not run Processed8 (or ran the Processed16 route) is refused, never a Processed8 result.
$processed8RouteRequired = Test-AttrSmokeCommandAsksReceipt $cmd
$processed8Route = Get-AttrCpuProcessed8Route -RawLog $rawLog -MeasuredSessionId $measuredSmokeSessionId
if ($processed8RouteRequired -and -not $processed8Route.taken) {
    [void](Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub)
    Save-Json ([ordered]@{
        schema='playback-attr-3-cuda-venue.v1'; result='PROCESSED8_ROUTE_NOT_TAKEN'
        fixtureRehearsal=$FixtureRehearsal
        displayWake=$displayWake
        backend=$Backend
        processed8RouteReason=$processed8Route.reason
        processed8MeasuredFrames=$processed8Route.processed8MeasuredFrames; processed16MeasuredFrames=$processed8Route.processed16MeasuredFrames; processed16OnlyFrames=$processed8Route.processed16OnlyFrames
        glViewportInheritedCleared=($glViewportInheritedCleared -join ',')
        gpuSummary=$gpuSummary; gpuFramesTotal=$gpuFramesTotal; display=$displayBlock; sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub
    }) (Join-Path $Pub 'summary.json')
    Write-Output "RESULT=PROCESSED8_ROUTE_NOT_TAKEN REASON=$($processed8Route.reason) PROCESSED8_MEASURED_FRAMES=$($processed8Route.processed8MeasuredFrames) PROCESSED16_ONLY_FRAMES=$($processed8Route.processed16OnlyFrames) $(Get-AttrCudaDisplayResultTail $displayBlock) ARTIFACTS=$Pub"
    exit 33
}
# PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 <<<
$stats = [ordered]@{}

'@
    $template = Edit-DualVenueTemplate $template '    cpuFrames = $gpuSummary.cpuFrames
' '    cpuFrames = $gpuSummary.cpuFrames
    # PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 >>>
    processed8RouteRequired = $processed8RouteRequired
    processed8MeasuredFrames = $processed8Route.processed8MeasuredFrames
    processed16MeasuredFrames = $processed8Route.processed16MeasuredFrames
    processed16OnlyFrames = $processed8Route.processed16OnlyFrames
    glViewportInheritedCleared = ($glViewportInheritedCleared -join '','')
    # PROCESSED8-CPU-LEG-GL-VIEWPORT-ENV-CLEAR-1 <<<
'
}

# ATTR3-FOOTAGE-BIND-1 PR-B round 3 (STRUCTURAL): a single-pass substitution over the WHOLE
# token map at once -- see Expand-AttrCudaTemplate's own header in AttrCudaArtifacts.psm1.
# -ConsentReceiptFileName 'a__EMBEDDED_FUNCTIONS__b.json' (and every other underscore-permitting
# value here -- -BasePackageZip, -BasePackageExeName, -PresentMonName) passes its own
# ValidatePattern and used to collide with a LATER .Replace() call in the old chained
# substitution, splicing the embedded verifier source into the middle of an unrelated string
# literal. A single regex pass over the original template never rescans a substituted value, so
# that collision class cannot occur here regardless of which token a caller-controlled value
# happens to spell. Per-token quoting is unchanged: each value is still escaped for its
# single-quoted literal context by the caller, exactly as before.
$text = Expand-AttrCudaTemplate -Template $template -Tokens ([ordered]@{
    SOURCE_COMMIT = $SourceCommit
    CLIP_ID = $ClipId
    BUILD_MANIFEST_SHA256 = $BuildManifestSha256.ToLowerInvariant()
    CLIP_PATH = $ClipPath.Replace("'", "''")
    OWNER_PARTS_JSON = $ownerPartsJson.Replace("'", "''")
    RANGE_HEAD_SHA = $SourceCommit
    LLRAWPROC_BLOB_ID = $llrawprocBlobId
    EXE_NAME = $exeName
    RECON_NAME = $reconName
    BASE_PACKAGE_ZIP = $BasePackageZip.Replace("'", "''")
    BASE_PACKAGE_EXE_NAME = $BasePackageExeName.Replace("'", "''")
    PRESENTMON_NAME = $PresentMonName.Replace("'", "''")
    PRESENTMON_SHA256 = $PresentMonSha256
    SMOKE_RUNNER_CLOSURE = $smokeRunnerClosureLiteral
    SMOKE_RUNNER_CLOSURE_DIR_NAME = $smokeRunnerClosureDirName
    SMOKE_RUNNER_NAME = $smokeRunnerName
    CONSENT_RECEIPT = $ConsentReceiptFileName.Replace("'", "''")
    FIXTURE_REHEARSAL = $fixtureRehearsalLiteral
    AGENT_ROOT = $AgentRoot
    FIXTURE_SHA256 = $FixtureSha256
    CONTACT_SHEET_ENABLED = $contactSheetEnabledLiteral
    CONTACT_SHEET_FRAME_COUNT = $contactSheetFrameCountLiteral
    CONTACT_SHEET_PAIRED_SEEK = $contactSheetPairedSeekLiteral
    CONTACT_SHEET_COMPOSER_PY_BASE64 = $contactSheetComposerPyBase64
    CONTACT_SHEET_COMPOSER_SHA256 = $contactSheetComposerSha256ForTemplate
    TELEMETRY_ARM = $TelemetryArm
    DISABLE_PAINT_PER_SUBMIT = $disablePaintPerSubmitLiteral
    SMOKE_PROCESS_TIMEOUT_MS = [string]$timeBudget.smokeProcessTimeoutMs
    # CPU-LEG-SMOKE-CEILING-1: only a clamped leg traces the clamp and the in-runner re-read allowance it left (so a process timeout on it is attributable from the
    # evidence log); every other leg expands this to nothing, so its job is the text it was before the card.
    SMOKE_CEILING_TRACE = $(if ($timeBudget.smokeCeilingClamped) { " smokeCeilingClamped=True appReadAllowanceSec=$([int]$timeBudget.appReadAllowanceSec)" } else { '' })
    # VENUE-SMOKE-PROCESS-TIMEOUT-BOUND-1 r8: ' -LegHardLimitAllowanceMs N' for an owner-input leg on a runner that declares it, else nothing (a fixture leg's job text is unchanged).
    LEG_HARD_LIMIT_ARGS = Get-AttrCudaLegHardLimitArgs -RunnerAcceptsAllowance $runnerAcceptsLegHardLimitAllowance -AppReadAllowanceSec $timeBudget.appReadAllowanceSec
    PLAY_SECONDS = [string]$PlaySeconds
    RUNNER_ACCEPTS_VERIFIED_CLIP_BINDING = $runnerAcceptsVerifiedClipBindingLiteral
    # DUAL-VENUE-EVIDENCE-1: each default below expands to exactly the text that was literal before.
    SCRATCH_ROOT = $venueScratchRoot
    CPU_QUIESCENCE_THRESHOLD_PERCENT = $CpuQuiescenceThresholdPercent.ToString('0.0###', [Globalization.CultureInfo]::InvariantCulture)
    SCALE_FACTOR = [string]$ScaleFactor
    EXPECTED_SCALE_ARGS = $(if ($ExpectedScaleRequest -ge 0) { "-ExpectedScaleRequest $ExpectedScaleRequest -ExpectedVisualScaleRequest -1 " } else { '' })
    # UM-PRESENTMON-STOP-1: one capture ceiling for every leg -- a fixture leg's fixed 55 s ended its capture
    # 22.9 s before playback did on Ultra-Magnus. The job stops the capture itself after the app exits.
    PRESENTMON_TIMED_SECONDS = [string][int][math]::Ceiling($timeBudget.smokeProcessTimeoutMs / 1000.0)
    PRESENTMON_TERMINATE_ON_PROC_EXIT = '$true'
    EMBEDDED_FUNCTIONS = $embeddedFunctions
})

# DUAL-VENUE-DISPLAY-MATRIX-1: a windowed leg passes the app's --windowed through the ONE -AdditionalArgs the job emits (a second -AdditionalArgs would be a parameter-binding
# error): appended to the contact-sheet array when a sheet is on, else as an array of its own. Done HERE, on the expanded text, and only for a windowed leg: the template (which tests
# slice and run) and the default job are untouched, so a full-screen job is the text it always was. The anchor must match exactly once, or the generator throws (a template refactor
# can never silently drop --windowed and let a windowed leg run full screen).
if ($DisplayMode -eq 'windowed') {
    $displayAnchor = [regex]'(?<ind>[ \t]*)\$cmd = "\$cmd -AdditionalArgs \$contactSheetAdditionalArgs"(?<nl>\r?\n)\}'
    if ($displayAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_DISPLAY_ANCHOR_MISSING the job template has no single -AdditionalArgs site to add --windowed to' }
    $text = $displayAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $ind = $m.Groups['ind'].Value; $nl = $m.Groups['nl'].Value
        $ind + '$contactSheetAdditionalArgs = $contactSheetAdditionalArgs.Substring(0, $contactSheetAdditionalArgs.Length - 1) + ", ''--windowed'')"' + $nl +
            $ind + '$cmd = "$cmd -AdditionalArgs $contactSheetAdditionalArgs"' + $nl + '}' + $nl +
            'if (-not $ContactSheetEnabled) { $cmd = "$cmd -AdditionalArgs @(''--windowed'')" }'
    })
}

# PLAYBACK-VSYNC-DEFAULT-1: a swap-interval leg adds MLVAPP_SWAP_INTERVAL to the app's env list, on the expanded text and only when asked
# (like --windowed above), so every other job is the text it always was. The anchor must match exactly once, or the generator throws.
if ($SwapInterval -ge 0) {
    $swapAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($swapAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_SWAP_INTERVAL_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_SWAP_INTERVAL to' }
    $text = $swapAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_SWAP_INTERVAL=$SwapInterval'," + $m.Groups['nl'].Value
    })
}

# HFR-NATIVE-60FPS-FULLRES-1: a conform-arm leg adds MLVAPP_PLAYBACK_CONFORM to the same env-list site, only when asked.
if ($PlaybackConform -ne '') {
    $conformValue = if ($PlaybackConform -ceq 'on') { '1' } else { '0' }
    $conformAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($conformAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_PLAYBACK_CONFORM_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_CONFORM to' }
    $text = $conformAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_CONFORM=$conformValue'," + $m.Groups['nl'].Value
    })
}

# GPU-EVENT153-ROOTCAUSE-2: the same env-list site gains the launch-timer pair, only when asked. The threshold is written in
# invariant culture so a comma-decimal host never emits '2,5' (which the DLL would read as 2).
if ($CudaLaunchTimingMinMs -ge 0) {
    $timingAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($timingAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_CUDA_LAUNCH_TIMING_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_CUDA_LAUNCH_TIMING to' }
    $timingMinMs = $CudaLaunchTimingMinMs.ToString('0.###', [Globalization.CultureInfo]::InvariantCulture)
    $text = $timingAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_CUDA_LAUNCH_TIMING=1'," + $m.Groups['nl'].Value +
            $m.Groups['ind'].Value + "'MLVAPP_CUDA_LAUNCH_TIMING_MIN_MS=$timingMinMs'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-STARTUP-CATCHUP-BURST-1 r7: the same env-list site gains the present-trace flag, only when asked.
if ($PresentTrace) {
    $traceAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($traceAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_PRESENT_TRACE_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_PRESENT_TRACE to' }
    $text = $traceAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_PRESENT_TRACE=1'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-STARTUP-WAIT-PREWARM-1: the same env-list site gains the first-present identity capture flag, only when asked.
if ($FirstPresentCapture) {
    $identityAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($identityAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_FIRST_PRESENT_CAPTURE_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE to' }
    $text = $identityAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE=1'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 F-diag: the same env-list site gains the miss-dump directory, under the job's own
# published artifacts (so the dump comes back with them), only when asked.
if ($WarmReuseMissDump) {
    $missDumpAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($missDumpAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_WARM_REUSE_MISS_DUMP_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR to' }
    $text = $missDumpAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "('MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR=' + (Join-Path `$Pub 'warm-reuse-miss'))," + $m.Groups['nl'].Value
    })
}

# GPU-DEVICE-LOSS-SELF-HEAL-1 r2: the self-heal proof (see the parameters). Everything below is added to the expanded text and only when asked, so
# every other job is the text it always was. Each anchor must match exactly once, or the generator throws.
# `pwsh -File` passes an array argument as ONE string, so -GpuPreLaunches a,b is split on commas.
$GpuPreLaunches = @($GpuPreLaunches | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if ($GpuPreLaunches.Count -gt 4 -or @($GpuPreLaunches | Where-Object { $_ -cnotmatch '^((700|702|719|999)@[1-9][0-9]*|none)$' }).Count -gt 0) {
    throw 'DUAL_VENUE_GPU_PRE_LAUNCH_INVALID -GpuPreLaunches takes at most 4 entries, each <700|702|719|999>@<n >= 1> or none'
}
if ($GpuPreLaunches.Count -gt 0 -and [string]::IsNullOrEmpty($AutomationSettingsDir)) {
    throw 'DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SETTINGS_DIR -GpuPreLaunches needs -AutomationSettingsDir (the launches prove a persisted flag through ONE shared settings store)'
}
if ($GpuPreLaunches.Count -gt 0 -and $ContactSheet) {
    throw 'DUAL_VENUE_GPU_PRE_LAUNCH_NEEDS_SPEED_LEG -GpuPreLaunches cannot be combined with -ContactSheet (a pre-launch would write into the measured run''s contact sheet)'
}
$selfHealEnvs = @()
if (-not [string]::IsNullOrEmpty($AutomationSettingsDir)) { $selfHealEnvs += "('MLVAPP_AUTOMATION_SETTINGS_DIR=' + (Join-Path `$Work '$AutomationSettingsDir'))," }
if (-not [string]::IsNullOrEmpty($GpuFaultInject)) { $selfHealEnvs += "'MLVAPP_GPU_FAULT_INJECT=$GpuFaultInject'," }
if (-not [string]::IsNullOrEmpty($GpuSafeStart)) { $selfHealEnvs += "'MLVAPP_GPU_SAFE_START=$GpuSafeStart'," }
if ($selfHealEnvs.Count -gt 0) {
    $selfHealAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($selfHealAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_GPU_SELF_HEAL_ANCHOR_MISSING the job template has no single env-list site to add the self-heal envs to' }
    $text = $selfHealAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + (($selfHealEnvs | ForEach-Object { $m.Groups['ind'].Value + $_ + $m.Groups['nl'].Value }) -join '')
    })
}
if (-not [string]::IsNullOrEmpty($AutomationSettingsDir)) {
    $eol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $scratchLiteral = "'" + $venueScratchRoot.Replace("'", "''") + "'"
    $preLaunchLiteral = '@(' + (($GpuPreLaunches | ForEach-Object { "'$_'" }) -join ', ') + ')'
    # r5, with -VisualCapture: the job's probe has already added '--visual-capture-dir', <$Work\visual> to $cmd, so each pre-launch is pointed at its OWN
    # pre-<n>\visual (never the measured run's directory) and publishes it under self-heal\pre-<n>\visual. A command the swap cannot be proven on is not run.
    $preVisualRedirect = @()
    $preVisualPublish = @()
    if ($VisualCapture) {
        $preVisualRedirect = @(
            '    $preVisualDir = Join-Path $preDir ''visual'''
            '    if ($visualCaptureRecord[''forwarded'']) {'
            '        [void](New-Item -ItemType Directory -Path $preVisualDir -Force)'
            '        $preVisualTo = "''--visual-capture-dir'', ''" + $preVisualDir.Replace("''", "''''") + "''"'
            '        $preCmd = $preCmd.Replace("''--visual-capture-dir'', ''" + $visualCaptureDir.Replace("''", "''''") + "''", $preVisualTo)'
            '        if (-not $preCmd.Contains($preVisualTo)) { $preCmd = '''' }'
            '    }'
        )
        $preVisualPublish = @('    [void](Publish-AttrCudaVisualCaptures -Record $visualCaptureRecord -SourceDir $preVisualDir -PubRoot $prePub)')
    }
    # The store is created FRESH and journalled (New-AttrCudaOwnedRoot), so the delete after the measured run is by proof. Then the pre-launches, each the
    # measured run's own $cmd with its own -Output and env list, before the owner-footage check (which then covers them too), PresentMon and the measured run.
    $preLaunchBlock = @(
        '# GPU-DEVICE-LOSS-SELF-HEAL-1 r2: the shared run-scoped settings store and the self-heal pre-launches (see the generator''s -GpuPreLaunches).'
        ((Get-AttrCudaEmbeddedFunctionSource -Name @('New-AttrCudaOwnedRoot')) -replace "\r?\n", $eol)
        '$selfHealPub = Join-Path $Pub ''self-heal'''
        '[void](New-AttrCudaDirectory -Path $selfHealPub)'
        "`$automationSettingsDir = (New-AttrCudaOwnedRoot -TrustedRoot $scratchLiteral -Path (Join-Path `$Work '$AutomationSettingsDir') -OwnedJournal `$OwnerJournal).Path"
        "`$gpuPreLaunches = $preLaunchLiteral"
        '$preLaunchViewsIntact = $true'
        'if ($ownerViews.Count -gt 0) { try { Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews) } catch { $preLaunchViewsIntact = $false } }'
        'for ($preIndex = 1; $preIndex -le $gpuPreLaunches.Count -and $preLaunchViewsIntact; $preIndex++) {'
        '    $preInject = $gpuPreLaunches[$preIndex - 1]'
        '    $preDir = Join-Path (Join-Path $Work ''pre-launches'') ([string]$preIndex)'
        '    [void](New-Item -ItemType Directory -Path $preDir -Force)'
        '    $preResult = Join-Path $preDir ''result.json'''
        '    $preEnvs = @($envs | Where-Object { $_ -notlike ''MLVAPP_GPU_FAULT_INJECT=*'' -and $_ -notlike ''MLVAPP_GPU_SAFE_START=*'' })'
        '    if ($preInject -cne ''none'') { $preEnvs += "MLVAPP_GPU_FAULT_INJECT=$preInject" }'
        '    $preEnvList = "''" + ($preEnvs -join "'',''") + "''"'
        '    $preCmd = $cmd.Replace("-Output $(ConvertTo-PsSingleQuoted $resultPath) ", "-Output $(ConvertTo-PsSingleQuoted $preResult) ").Replace("-ExtraEnvironment @($envList)", "-ExtraEnvironment @($preEnvList)")'
        $preVisualRedirect
        '    $preRecord = [ordered]@{ schema = ''mlv-app/gpu-self-heal-pre-launch/v1''; index = $preIndex; faultInject = $preInject; startedUtc = (Get-Date).ToUniversalTime().ToString(''o''); finishedUtc = $null; rc = $null; error = $null }'
        '    if (-not $preCmd.Contains($preResult) -or -not $preCmd.Contains("-ExtraEnvironment @($preEnvList)")) {'
        '        $preRecord.error = ''PRE_LAUNCH_COMMAND_UNDERIVABLE'''
        '    } else {'
        '        Write-JobTrace "step self-heal-pre-launch $preIndex start inject=$preInject"'
        '        try {'
        '            & "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $preCmd 1> (Join-Path $preDir ''smoke-stdout.txt'') 2> (Join-Path $preDir ''smoke-stderr.txt'')'
        '            $preRecord.rc = $LASTEXITCODE'
        '        } catch {'
        '            $preRecord.error = ''PRE_LAUNCH_EXCEPTION '' + [string]$_.CategoryInfo.Reason'
        '        }'
        '        Write-JobTrace "step self-heal-pre-launch $preIndex done rc=$($preRecord.rc)"'
        '    }'
        '    $preRecord.finishedUtc = (Get-Date).ToUniversalTime().ToString(''o'')'
        '    $prePub = Join-Path $selfHealPub "pre-$preIndex"'
        '    [void](New-AttrCudaDirectory -Path $prePub)'
        $preVisualPublish
        '    $preFiles = @(Get-ChildItem -LiteralPath $preDir -File) + @(Get-ChildItem -LiteralPath $preDir -Directory -Filter ''logs-*'' | ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -File | Where-Object { $_.Name -like ''gpu-field-telemetry.jsonl*'' -or $_.Name -like ''mlvapp-*.log'' } })'
        '    foreach ($preFile in $preFiles) { [void](Publish-AttrCudaFileCopy -Source $preFile.FullName -Destination (Join-Path $prePub $preFile.Name)) }'
        '    $preIni = Join-Path $automationSettingsDir ''MLVApp.ini'''
        '    if (Test-Path -LiteralPath $preIni -PathType Leaf) { [void](Publish-AttrCudaFileCopy -Source $preIni -Destination (Join-Path $prePub ''MLVApp.ini'')) }'
        '    Save-Json $preRecord (Join-Path $prePub ''pre-launch.json'')'
        '}'
    ) -join $eol
    $preAnchor = '# OWNER-FOOTAGE-NO-HARDLINK-1: the last look before the app can read anything.'
    $preFirst = $text.IndexOf($preAnchor, [StringComparison]::Ordinal)
    if ($preFirst -lt 0 -or $text.IndexOf($preAnchor, $preFirst + 1, [StringComparison]::Ordinal) -ge 0) { throw 'DUAL_VENUE_GPU_SELF_HEAL_ANCHOR_MISSING the job template has no single owner-footage check site to put the pre-launches before' }
    $text = $text.Substring(0, $preFirst) + $preLaunchBlock + $eol + $text.Substring($preFirst)
    # After the measured run: its GPU field log and the store's INI are published under <artifacts>\self-heal\main, then the store is deleted by proof.
    $postLaunchBlock = @(
        '# GPU-DEVICE-LOSS-SELF-HEAL-1 r2: publish the measured run''s GPU field log and the shared store''s INI, then delete the store by proof.'
        'try {'
        '    $mainPub = Join-Path $selfHealPub ''main'''
        '    [void](New-AttrCudaDirectory -Path $mainPub)'
        '    $mainFiles = @(Get-ChildItem -LiteralPath $legOut -Directory -Filter ''logs-*'' | ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -File | Where-Object { $_.Name -like ''gpu-field-telemetry.jsonl*'' } })'
        '    foreach ($mainFile in $mainFiles) { [void](Publish-AttrCudaFileCopy -Source $mainFile.FullName -Destination (Join-Path $mainPub $mainFile.Name)) }'
        '    $mainIni = Join-Path $automationSettingsDir ''MLVApp.ini'''
        '    if (Test-Path -LiteralPath $mainIni -PathType Leaf) { [void](Publish-AttrCudaFileCopy -Source $mainIni -Destination (Join-Path $mainPub ''MLVApp.ini'')) }'
        "    `$settingsSweep = Remove-AttrCudaTree -TrustedRoot $scratchLiteral -Path `$automationSettingsDir -OwnedJournal `$OwnerJournal"
        '    Save-Json ([ordered]@{ schema = ''mlv-app/gpu-self-heal-settings-dir/v1''; treeRemoved = [bool]$settingsSweep.TreeRemoved; filesRemoved = [int]$settingsSweep.Removed; left = @($settingsSweep.Left).Count; stillExists = (Test-Path -LiteralPath $automationSettingsDir) }) (Join-Path $mainPub ''settings-dir.json'')'
        '} catch {'
        '    Write-JobTrace "step self-heal-post-launch error=$([string]$_.CategoryInfo.Reason)"'
        '}'
    ) -join $eol
    $postAnchor = 'Write-JobTrace "step smoke-launch done rc=$smokeRc"'
    $postFirst = $text.IndexOf($postAnchor, [StringComparison]::Ordinal)
    if ($postFirst -lt 0 -or $text.IndexOf($postAnchor, $postFirst + 1, [StringComparison]::Ordinal) -ge 0) { throw 'DUAL_VENUE_GPU_SELF_HEAL_ANCHOR_MISSING the job template has no single smoke-launch-done site to delete the settings store after' }
    $postAt = $postFirst + $postAnchor.Length
    $text = $text.Substring(0, $postAt) + $eol + $postLaunchBlock + $text.Substring($postAt)
    # r6 (CoS #437): with pre-launches, the L1..L4 facts (Get-AttrCudaSelfHealMetrics) become scalar metrics of the measured run's SUCCESS
    # summary.json, so the leg's criteria gate them and the receipt validator re-derives them like every other metric. Two bracketed regions:
    # the computation just before that summary is written, and one summary line per metric right after its cpuFrames line.
    if ($GpuPreLaunches.Count -gt 0) {
        $metricsAnchor = '# A SUCCESS summary.json, which the failure paths above all write but the success path did not:'
        $metricsAt = $text.IndexOf($metricsAnchor, [StringComparison]::Ordinal)
        if ($metricsAt -lt 0 -or $text.IndexOf($metricsAnchor, $metricsAt + 1, [StringComparison]::Ordinal) -ge 0) { throw 'DUAL_VENUE_GPU_SELF_HEAL_ANCHOR_MISSING the job template has no single success-summary site to add the self-heal metrics to' }
        $keysAnchor = '    cpuFrames = $gpuSummary.cpuFrames' + $eol
        $keysAt = $text.IndexOf($keysAnchor, $metricsAt, [StringComparison]::Ordinal)
        if ($keysAt -lt 0) { throw 'DUAL_VENUE_GPU_SELF_HEAL_ANCHOR_MISSING the success summary has no cpuFrames line to put the self-heal metrics after' }
        $keyLines = @('    # GPU-DEVICE-LOSS-SELF-HEAL-1 r6 >>>') +
            @(Get-AttrCudaSelfHealMetricNames -PreLaunchCount $GpuPreLaunches.Count | ForEach-Object { "    $_ = `$selfHealMetrics['$_']" }) +
            @('    # GPU-DEVICE-LOSS-SELF-HEAL-1 r6 <<<')
        $text = $text.Substring(0, $keysAt + $keysAnchor.Length) + (($keyLines -join $eol) + $eol) + $text.Substring($keysAt + $keysAnchor.Length)
        $metricsBlock = @(
            '# GPU-DEVICE-LOSS-SELF-HEAL-1 r6 >>> (the self-heal proof''s L1..L4 metrics, read from what the pre-launches and the measured run published)'
            ((Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaSelfHealMetricNames', 'Get-AttrCudaSelfHealMetrics')) -replace "\r?\n", $eol)
            '$selfHealMetrics = Get-AttrCudaSelfHealMetrics -SelfHealDir $selfHealPub -PreLaunches $gpuPreLaunches -MeasuredLogText $rawLog -MeasuredSessionId $measuredSmokeSessionId'
            '# GPU-DEVICE-LOSS-SELF-HEAL-1 r6 <<<'
        ) -join $eol
        $text = $text.Substring(0, $metricsAt) + $metricsBlock + $eol + $text.Substring($metricsAt)
    }
    # Each pre-launch is one more smoke run inside the job: the um-run timeout grows by one smoke-process timeout per pre-launch.
    if ($GpuPreLaunches.Count -gt 0) {
        $timeBudget['preLaunchSec'] = [int]($GpuPreLaunches.Count * [Math]::Ceiling($timeBudget.smokeProcessTimeoutMs / 1000.0))
        $timeBudget['jobTimeoutSec'] = [int]($timeBudget.jobTimeoutSec + $timeBudget.preLaunchSec)
    }
}

# CUDA-HEADROOM-1: an unpaced leg adds MLVAPP_PLAYBACK_UNPACED=1 at the same env-list site and turns drop-frame mode off in the smoke
# command, only when asked. Each anchor must match exactly once, or the generator throws (a template refactor can never silently run
# a paced leg and report the pace wall as throughput; the runner also fails closed on the app's own pace_unpaced line).
if ($Unpaced) {
    $unpacedEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($unpacedEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_UNPACED_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_UNPACED to' }
    $text = Edit-DualVenueSmokeCommand $text ' -UsePersistedPlaybackSettings ' ' -DropFrameMode off -UsePersistedPlaybackSettings ' 'DUAL_VENUE_UNPACED_ANCHOR_MISSING' 'add -DropFrameMode off to'
    $text = $unpacedEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_UNPACED=1'," + $m.Groups['nl'].Value
    })
}

# VENUE-LEG-AGXOFF-UNPACED-HEADROOM-REMEASURE-1: the fast-path kill-switch arm adds MLVAPP_DISABLE_PREP_POINTWISE_FAST=1 at the same env-list
# site, only when asked. The anchor must match exactly once, or the generator throws (a template refactor can never silently run the
# kill-switch arm with the fast path on; the lane also checks the app's own prep_summary refusal counts).
if ($DisablePrepPointwiseFast) {
    $pointwiseKillEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($pointwiseKillEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_DISABLE_PREP_POINTWISE_FAST_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_DISABLE_PREP_POINTWISE_FAST to' }
    $text = $pointwiseKillEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_DISABLE_PREP_POINTWISE_FAST=1'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1: the move-deque arm adds MLVAPP_PLAYBACK_PREP_CONFLATED_MOVE=1 at the same env-list site, only when asked.
# The anchor must match exactly once, or the generator throws (a template refactor can never silently run the ON arm with the variable unset; the runner
# also requires the app's own playback_smoke.start prep_conflated_move_active=1 before the leg counts).
if ($PrepConflatedMove) {
    $prepConflatedMoveEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($prepConflatedMoveEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_PREP_CONFLATED_MOVE_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_PREP_CONFLATED_MOVE to' }
    $text = $prepConflatedMoveEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_PREP_CONFLATED_MOVE=1'," + $m.Groups['nl'].Value
    })
}

# HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: the deferred-release kill-switch arm adds MLVAPP_GPU_RECON_RELEASE_DEFERRED=0 at the same env-list
# site, only when asked. The anchor must match exactly once, or the generator throws (the runner also requires the app's own playback_smoke.recon_release
# deferred_enabled=0 before the leg counts).
if ($DisableReconReleaseDeferred) {
    $releaseDeferredEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($releaseDeferredEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_RECON_RELEASE_DEFERRED_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_GPU_RECON_RELEASE_DEFERRED to' }
    $text = $releaseDeferredEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_GPU_RECON_RELEASE_DEFERRED=0'," + $m.Groups['nl'].Value
    })
}

# HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r1: the posted-wake arm adds MLVAPP_PLAYBACK_DUE_WAKE_DELIVERY=post at the same env-list site, only when
# asked. The anchor must match exactly once, or the generator throws (the runner also requires the app's own playback_due_wake delivery_kind=post before
# the leg counts).
if ($DueWakeDeliveryPost) {
    $dueWakeDeliveryEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($dueWakeDeliveryEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_DUE_WAKE_DELIVERY_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_DUE_WAKE_DELIVERY to' }
    $text = $dueWakeDeliveryEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_DUE_WAKE_DELIVERY=post'," + $m.Groups['nl'].Value
    })
}

# VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 r1: the mid-play window-toggle arm adds MLVAPP_GUI_SMOKE_MID_PLAY_WINDOW_TOGGLES at the same env-list site, and
# the windowToggles* scalars (Get-AttrCudaWindowToggleEvidence over the run log) to the success summary, only when asked. Each anchor must match exactly once, or the
# generator throws (the leg's criteria bind the scalars; an absent one fails the leg, Test-DvCriteria).
if ($MidPlayWindowToggles) {
    # adversary A4 on ead7bbdb: the app drives the toggles on a windowed leg only; a fullscreen job would clear them and publish zero toggles
    if ($DisplayMode -ne 'windowed') { throw 'DUAL_VENUE_MID_PLAY_WINDOW_TOGGLES_NOT_WINDOWED -MidPlayWindowToggles needs -DisplayMode windowed' }
    $windowToggleEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($windowToggleEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_MID_PLAY_WINDOW_TOGGLES_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_GUI_SMOKE_MID_PLAY_WINDOW_TOGGLES to' }
    $text = $windowToggleEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_GUI_SMOKE_MID_PLAY_WINDOW_TOGGLES=fs_on@4000,fs_off@8000,restore@12000,maximize@16000'," + $m.Groups['nl'].Value
    })
    $wtOpen = '# VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 >>>'
    $wtClose = '# VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 <<<'
    $wtEol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $wtMetricsAnchor = '# A SUCCESS summary.json, which the failure paths above all write but the success path did not:'
    # The evidence reader is embedded ONLY here (a plain job's function set stays byte-identical to the pinned baseline), extracted from the module by the
    # same Get-AttrCudaEmbeddedFunctionSource the job's function list uses; it is self-contained.
    $wtFunctionSource = Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'AttrCudaArtifacts.psm1') -Name @('Get-AttrCudaWindowToggleEvidence')
    $wtMetrics = $wtOpen + "`n" + $wtFunctionSource + "`n" + @'
$windowToggleEvidence = $null
try { $windowToggleEvidence = Get-AttrCudaWindowToggleEvidence -LogText $rawLog -MeasuredSessionId ([string]$measuredSmokeSessionId) } catch { }
if ($null -eq $windowToggleEvidence) { $windowToggleEvidence = [pscustomobject]@{ requested = 0; driven = 0; keptPlaying = 0; advanced = 0; reason = 'evidence-read-threw' } }
Write-JobTrace "step window-toggles requested=$($windowToggleEvidence.requested) driven=$($windowToggleEvidence.driven) keptPlaying=$($windowToggleEvidence.keptPlaying) advanced=$($windowToggleEvidence.advanced) reason=$($windowToggleEvidence.reason)"
'@ + "`n" + $wtClose + "`n"
    $text = Edit-DualVenueTemplate $text $wtMetricsAnchor ($wtMetrics + $wtMetricsAnchor)
    $wtMetricsAt = $text.IndexOf($wtMetricsAnchor, [StringComparison]::Ordinal)
    $wtKeysAnchor = '    cpuFrames = $gpuSummary.cpuFrames' + $wtEol
    $wtKeysAt = $text.IndexOf($wtKeysAnchor, $wtMetricsAt, [StringComparison]::Ordinal)
    if ($wtKeysAt -lt 0) { throw 'DUAL_VENUE_MID_PLAY_WINDOW_TOGGLES_ANCHOR_MISSING the success summary has no cpuFrames line to put the windowToggles scalars after' }
    $wtKeyLines = @(
        "    $wtOpen",
        '    windowTogglesRequested = $windowToggleEvidence.requested',
        '    windowTogglesDriven = $windowToggleEvidence.driven',
        '    windowTogglesKeptPlaying = $windowToggleEvidence.keptPlaying',
        '    windowTogglesAdvanced = $windowToggleEvidence.advanced',
        '    windowToggleEvidenceReason = $windowToggleEvidence.reason',
        "    $wtClose")
    $text = $text.Substring(0, $wtKeysAt + $wtKeysAnchor.Length) + (($wtKeyLines -join $wtEol) + $wtEol) + $text.Substring($wtKeysAt + $wtKeysAnchor.Length)
}

# CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the team-partition arm adds MLVAPP_PLAYBACK_RECON_OMP_THREADS=<r> and MLVAPP_PLAYBACK_PREP_OMP_THREADS=<p> at the same
# env-list site, only when asked, both or neither. The anchor must match exactly once, or the generator throws (the runner also requires the app's own
# playback_smoke.omp_teams record to report recon_omp=<r> prep_omp=<p> before the leg counts).
if (($ReconOmpThreads -gt 0) -ne ($PrepOmpThreads -gt 0)) { throw "DUAL_VENUE_TEAM_PARTITION_HALF -ReconOmpThreads ($ReconOmpThreads) and -PrepOmpThreads ($PrepOmpThreads) are both set or neither" }
if ($ReconOmpThreads -gt 0) {
    $teamPartitionEnvAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($teamPartitionEnvAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_TEAM_PARTITION_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_RECON_OMP_THREADS / MLVAPP_PLAYBACK_PREP_OMP_THREADS to' }
    $text = $teamPartitionEnvAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_RECON_OMP_THREADS=$ReconOmpThreads'," + $m.Groups['nl'].Value +
            $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_PREP_OMP_THREADS=$PrepOmpThreads'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-VISUAL-INSPECTION-1: a visual-capture leg gains three bracketed regions, on the expanded text and only when asked (like --windowed
# above), so every other job is the text it always was. Each anchor must match exactly once (Edit-DualVenueTemplate throws otherwise):
#   1. before PresentMon starts: the four module helpers (spliced here, not into the default embed list) and the feature probe + argument;
#   2. the PresentMon display report windows on the launcher's result with its end cut at the capture tail's start;
#   3. before the contact-sheet publish (so both land in the artifact index): the request record and the captures under visual\.
if ($VisualCapture) {
    $visualOpen = '# PLAYBACK-VISUAL-INSPECTION-1 >>>'
    $visualClose = '# PLAYBACK-VISUAL-INSPECTION-1 <<<'
    $visualFunctions = Get-AttrCudaEmbeddedFunctionSource -Name @('Test-AttrCudaVisualCaptureSupport', 'Add-AttrCudaVisualCaptureArgument', 'Get-AttrCudaPresentMonWindowResult', 'Publish-AttrCudaVisualCaptures')
    $presentMonAnchor = '# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-1/2/3 (sol BLOCKER 2 / fable HARDENING, direction corrected'
    $text = Edit-DualVenueTemplate $text $presentMonAnchor ($visualOpen + "`n" + $visualFunctions + "`n" + @'
# The app's post-measurement window capture: forwarded only when the staged binary's smoke help lists --visual-capture-dir (an older
# build is never handed an option it would refuse). The probe never plays and runs before PresentMon starts.
$visualCaptureDir = Join-Path $Work 'visual'
$visualCaptureRecord = Test-AttrCudaVisualCaptureSupport -ExePath $exePath -TimeoutSec 20
if ($visualCaptureRecord['forwarded']) {
    [void](New-AttrCudaDirectory -Path $visualCaptureDir)
    $cmd = Add-AttrCudaVisualCaptureArgument -Command $cmd -VisualCaptureDir $visualCaptureDir
}
Write-JobTrace "step visual-capture probe=$($visualCaptureRecord['probe']) forwarded=$($visualCaptureRecord['forwarded'])"
'@ + "`n" + $visualClose + "`n" + $presentMonAnchor)
    $reportLine = '$displayReport = Get-AttrCudaPresentMonDisplayReport -CsvPath $presentMonPath -ResultJson $resultJson -EarliestCaptureStartUtc $presentMonCaptureStartUtc -LatestCaptureStartUtc $presentMonPostSpawnUtc'
    $text = Edit-DualVenueTemplate $text $reportLine ($visualOpen + "`n" + @'
# The untimed capture tail (and its PrintWindow grabs and paused re-render) is cut off the PresentMon window: it ends where the tail began.
$presentMonWindowResult = Get-AttrCudaPresentMonWindowResult -ResultJson $resultJson -Record $visualCaptureRecord -VisualCaptureDir $visualCaptureDir
$displayReport = Get-AttrCudaPresentMonDisplayReport -CsvPath $presentMonPath -ResultJson $presentMonWindowResult -EarliestCaptureStartUtc $presentMonCaptureStartUtc -LatestCaptureStartUtc $presentMonPostSpawnUtc
'@ + "`n" + $visualClose)
    $publishAnchor = "# CUDA-PLAYBACK-CONTACT-SHEET-1: publish the raw per-frame PNG+JSON pairs the app's own"
    $text = Edit-DualVenueTemplate $text $publishAnchor ($visualOpen + "`n" + @'
[void](Publish-AttrCudaVisualCaptures -Record $visualCaptureRecord -SourceDir $visualCaptureDir -PubRoot $Pub)
'@ + "`n" + $visualClose + "`n" + $publishAnchor)
}

# PLAYBACK-SCOPES-OPTION-1: a scope leg swaps the smoke command's ONE '-Scope none' for the named scope, on the expanded text and only when asked
# (like --windowed above), so every other job is the text it always was. The anchor must match exactly once, or the generator throws.
if (-not [string]::IsNullOrEmpty($Scope) -and $Scope -cne 'none') {
    $text = Edit-DualVenueSmokeCommand $text ' -Scope none ' " -Scope $Scope " 'DUAL_VENUE_SCOPE_ANCHOR_MISSING' 'replace'
}

# CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: the paired-seek -AdditionalArgs line gains --contact-sheet-seek-frames, on the expanded text and
# only when asked (like the scope swap above), so every other job is the text it always was. The list is baked from the validated [int]
# values, never caller text. The anchor must match exactly once, or the generator throws.
if ($hasContactSheetSeekFrames) {
    $seekFramesAnchor = "'--contact-sheet-seek-dir', `$(ConvertTo-PsSingleQuoted `$contactSheetSeekDir))`""
    $seekFramesAt = $text.IndexOf($seekFramesAnchor, [StringComparison]::Ordinal)
    if ($seekFramesAt -lt 0 -or $text.IndexOf($seekFramesAnchor, $seekFramesAt + 1, [StringComparison]::Ordinal) -ge 0) {
        throw 'DUAL_VENUE_SEEK_FRAMES_ANCHOR_MISSING the job template has no single paired-seek -AdditionalArgs site to add --contact-sheet-seek-frames to'
    }
    $seekFramesLiteral = (@($ContactSheetSeekFrames) | ForEach-Object { ([int]$_).ToString([Globalization.CultureInfo]::InvariantCulture) }) -join ','
    $seekFramesNew = "'--contact-sheet-seek-dir', `$(ConvertTo-PsSingleQuoted `$contactSheetSeekDir), '--contact-sheet-seek-frames', '$seekFramesLiteral')`""
    $text = $text.Substring(0, $seekFramesAt) + $seekFramesNew + $text.Substring($seekFramesAt + $seekFramesAnchor.Length)
}

# PLAYBACK-SCOPES-OPTION-1: the same env-list site gains the scope throttle interval, only when asked.
if ($ScopeIntervalMs -ge 0) {
    $scopeIntervalAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($scopeIntervalAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_SCOPE_INTERVAL_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_SCOPE_INTERVAL_MS to' }
    $text = $scopeIntervalAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_SCOPE_INTERVAL_MS=$ScopeIntervalMs'," + $m.Groups['nl'].Value
    })
}

# PLAYBACK-SCOPES-OPTION-1 r4: the same env-list site gains the playback scopes mode, only when asked.
if (-not [string]::IsNullOrEmpty($ScopesDuringPlayback)) {
    $scopesModeAnchor = [regex]"(?<ind>[ \t]*)'MLVAPP_PLAYBACK_PHASE3_UNATTENDED=1',(?<nl>\r?\n)"
    if ($scopesModeAnchor.Matches($text).Count -ne 1) { throw 'DUAL_VENUE_SCOPES_MODE_ANCHOR_MISSING the job template has no single env-list site to add MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK to' }
    $text = $scopesModeAnchor.Replace($text, [System.Text.RegularExpressions.MatchEvaluator]{
        param($m)
        $m.Value + $m.Groups['ind'].Value + "'MLVAPP_PLAYBACK_SCOPES_DURING_PLAYBACK=$ScopesDuringPlayback'," + $m.Groups['nl'].Value
    })
}

# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1: a capped leg passes the smoke runner's EXISTING -Threads <n> (no new environment route) and gains two bracketed
# regions, on the expanded text and only when asked, so every other job is the text it always was. Each anchor must match exactly once, or the generator throws:
#   1. before the SUCCESS summary: the job's own worker_threads= read of the run log (Get-CorePartitionWorkerThreads) and the smoke result.json's playbackMaxThreads;
#   2. four proof lines after the summary's cpuFrames line. The runner fails the leg closed (WORKER_THREADS_NOT_HONOURED) unless they and the run log all say n.
# BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r12: $playbackMaxThreadsEmit is the ONE seam the cap reaches the job through (-PlaybackMaxThreads is read only
# in the param block and inside this if). test_core_partition_leg turns this line off in a copy of the generator and requires a job with a cap set but
# the seam off to be byte-for-byte the job without a cap (the $corePartitionEmit pattern below).
$playbackMaxThreadsEmit = $PlaybackMaxThreads -gt 0
if ($playbackMaxThreadsEmit) {
    $mtOpen = '# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 >>>'
    $mtClose = '# VENUE-LEG-PLAYBACK-MAX-THREADS-ARG-1 <<<'
    $mtEol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $text = Edit-DualVenueSmokeCommand $text ' -UsePersistedPlaybackSettings ' " -Threads $PlaybackMaxThreads -UsePersistedPlaybackSettings " 'DUAL_VENUE_PLAYBACK_MAX_THREADS_ANCHOR_MISSING' 'add -Threads to'
    $mtMetricsAnchor = '# A SUCCESS summary.json, which the failure paths above all write but the success path did not:'
    $mtRead = @'
$playbackMaxThreadsRead = Get-CorePartitionWorkerThreads $rawLog
$playbackMaxThreadsSmoke = $null
try { $playbackMaxThreadsSmoke = $resultJson.launch.matchedUserShellDefaults.playbackMaxThreads } catch { }
$playbackMaxThreadsProof = [ordered]@{ smoke = $(if ($null -ne $playbackMaxThreadsSmoke) { [string]$playbackMaxThreadsSmoke }); workers = $playbackMaxThreadsRead.value; why = $playbackMaxThreadsRead.why }
Write-JobTrace "step playback-max-threads requested=__CAP__ smoke=$($playbackMaxThreadsProof.smoke) workers=$($playbackMaxThreadsProof.workers) why=$($playbackMaxThreadsProof.why)"
'@
    $text = Edit-DualVenueTemplate $text $mtMetricsAnchor ($mtOpen + "`n" + (Get-CorePartitionFunctionSource @(${function:Get-CorePartitionWorkerThreads}) "`n") + "`n" +
        $mtRead.Replace('__CAP__', [string]$PlaybackMaxThreads) + "`n" + $mtClose + "`n" + $mtMetricsAnchor)
    $mtMetricsAt = $text.IndexOf($mtMetricsAnchor, [StringComparison]::Ordinal)
    $mtKeysAnchor = '    cpuFrames = $gpuSummary.cpuFrames' + $mtEol
    $mtKeysAt = $text.IndexOf($mtKeysAnchor, $mtMetricsAt, [StringComparison]::Ordinal)
    if ($mtKeysAt -lt 0) { throw 'DUAL_VENUE_PLAYBACK_MAX_THREADS_ANCHOR_MISSING the success summary has no cpuFrames line to put the worker-thread proof after' }
    $mtKeyLines = @("    $mtOpen", "    playbackMaxThreadsRequested = $PlaybackMaxThreads", '    playbackMaxThreadsSmoke = $playbackMaxThreadsProof.smoke',
        '    playbackWorkerThreadsRead = $playbackMaxThreadsProof.workers', '    playbackWorkerThreadsReadWhy = $playbackMaxThreadsProof.why', "    $mtClose")
    $text = $text.Substring(0, $mtKeysAt + $mtKeysAnchor.Length) + (($mtKeyLines -join $mtEol) + $mtEol) + $text.Substring($mtKeysAt + $mtKeysAnchor.Length)
}

# BACHELOR-CORE-PARTITION-AB-1: a core-partition leg gains three bracketed regions, on the expanded text and only when -CorePartitionTelemetry
# asks (like --windowed above), so every other job is the text it always was. Each anchor must match exactly once (Edit-DualVenueTemplate throws):
#   1. around the MEASURED smoke launch only (never a pre-launch): start the helper, pin this job (MLVApp inherits the mask), launch as before,
#      then in finally restore the mask, stop the helper by stop-file (bounded; only that pid is ever killed), read the feed window and build
#      the core-partition record (r14: built, not published);
#   2. before the SUCCESS summary: the snapshot comparison, the one publication of core-partition.json and the scalars (the run log's worker
#      count is read there);
#   3. one summary line per scalar after the summary's cpuFrames line;
#   4. (r14, sol r13d B1) at the top of the job's outer finally: every exit that did not reach (2) publishes core-partition.json there, once,
#      after the same comparison (Publish-CorePartitionRecord).
# BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 r6: $corePartitionEmit is the ONE seam every core-partition emission routes through (the five
# arguments reach the job only inside this if; Assert-CorePartitionArgs above only validates). test_core_partition_leg turns this line off in
# a copy of the generator and requires a job with the arguments set but the seam off to be byte-for-byte the job without them.
$corePartitionEmit = [bool]$CorePartitionTelemetry
if ($corePartitionEmit) {
    $cpOpen = '# BACHELOR-CORE-PARTITION-AB-1 >>>'
    $cpClose = '# BACHELOR-CORE-PARTITION-AB-1 <<<'
    $cpEol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $cpHelperSource = (Get-CorePartitionFunctionSource @(${function:Format-CorePartitionMask}, ${function:Get-CorePartitionTopology}, ${function:Test-CorePartitionMaskClass}) "`n") + "`n" + $corePartitionHelperBody
    # Indentation and whole-line comments are dropped so the encoded command fits one command line (the C# here-string's closing "@ stays at column 0).
    $cpHelperSource = (@($cpHelperSource -split "\r?\n" | ForEach-Object { $_.TrimStart() } | Where-Object { $_ -ne '' -and -not $_.StartsWith('#') }) -join "`n")
    # CORE-PARTITION-HELPER-PID-REUSE-1 (room for its identity re-check): the one space on each side of an assignment '=' is dropped too. The tokenizer
    # finds each '=' token, so no text inside a string (the C# here-string, a message) is touched, and the result must tokenize to the same token
    # kinds and texts in the same order, or generation throws.
    $cpTk0 = $null; $cpPe = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($cpHelperSource, [ref]$cpTk0, [ref]$cpPe)
    if (@($cpPe).Count -gt 0) { throw "CORE_PARTITION_HELPER_UNPARSED the helper source has $(@($cpPe).Count) parse error(s)" }
    $cpSb = [Text.StringBuilder]::new($cpHelperSource)
    foreach ($cpEq in @($cpTk0 | Where-Object { $_.Kind -eq [System.Management.Automation.Language.TokenKind]::Equals } | Sort-Object { $_.Extent.StartOffset } -Descending)) {
        $cpAt = $cpEq.Extent.StartOffset
        if ($cpAt + 1 -lt $cpSb.Length -and $cpSb[$cpAt + 1] -eq ' ') { [void]$cpSb.Remove($cpAt + 1, 1) }
        if ($cpAt -gt 0 -and $cpSb[$cpAt - 1] -eq ' ') { [void]$cpSb.Remove($cpAt - 1, 1) }
    }
    $cpTk1 = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($cpSb.ToString(), [ref]$cpTk1, [ref]$cpPe)
    if (@($cpPe).Count -gt 0 -or ((@($cpTk0 | ForEach-Object { "$($_.Kind) $($_.Text)" }) -join "`n") -cne (@($cpTk1 | ForEach-Object { "$($_.Kind) $($_.Text)" }) -join "`n"))) { throw 'CORE_PARTITION_HELPER_SQUEEZE_CHANGED_TOKENS dropping the spaces around an assignment changed how the helper tokenizes' }
    $cpHelperSource = $cpSb.ToString()
    $cpHelperEncoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($cpHelperSource))
    # The limit: CreateProcess takes 32767 command-line chars; the pwsh path and switches before the encoded command are about 120 (sol r6 CP-06's
    # record HMAC took the helper past the earlier 30000).
    if ($cpHelperEncoded.Length -gt 32000) { throw "CORE_PARTITION_HELPER_TOO_LONG the encoded helper is $($cpHelperEncoded.Length) chars (limit 32000, one command line)" }
    $cpHelperAffinity = if ($corePartitionArgs.load -ne 0) { $corePartitionArgs.load } else { $corePartitionArgs.helper }
    $cpJobFunctions = Get-CorePartitionFunctionSource @(${function:Format-CorePartitionMask}, ${function:ConvertFrom-CorePartitionNumber}, ${function:Get-CorePartitionEffectiveMHz}, ${function:ConvertFrom-CorePartitionFeedRows}, ${function:Split-CorePartitionFeedLines}, ${function:Test-CorePartitionFeedFresh}, ${function:Test-CorePartitionFeedRowAfter}, ${function:Test-CorePartitionFeedMarkAccounted}, ${function:Get-CorePartitionFeedSummary}, ${function:Get-CorePartitionCounterSummary}, ${function:Get-CorePartitionWorkerThreads}, ${function:Join-CorePartitionWhy}, ${function:Get-CorePartitionReadyFeed}, ${function:ConvertTo-CorePartitionUtcTicks}, ${function:Test-CorePartitionHelperRecordShape}, ${function:Test-CorePartitionHelperMac}, ${function:Test-CorePartitionHelperRecord}, ${function:Test-CorePartitionMeasuredApp}, ${function:Get-CorePartitionAppAliveMonoMs}, ${function:Get-CorePartitionPlaybackStart}, ${function:Get-CorePartitionStartBoundFeed}, ${function:Publish-CorePartitionRecord}, ${function:Select-CorePartitionFeedRowsFromStart}, ${function:Get-CorePartitionScalars}, ${function:Get-CorePartitionFeedHandleInfo}, ${function:Read-CorePartitionFeedBytes}, ${function:Read-CorePartitionFeedMark}, ${function:Read-CorePartitionFeedSince}, ${function:Get-CorePartitionReadyToken}, ${function:Get-CorePartitionClockSkewMs}, ${function:Get-CorePartitionMonoMs}, ${function:Test-CorePartitionReadyMarker}) "`n"
    $cpLaunchOld = @'
Write-JobTrace 'step smoke-launch start (app launch + load + playback)'
try {
    & "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $cmd 1> (Join-Path $legOut 'smoke-stdout.txt') 2> (Join-Path $legOut 'smoke-stderr.txt')
    $smokeRc = $LASTEXITCODE
} catch {
    $smokeLaunchException = $_
}
Write-JobTrace "step smoke-launch done rc=$smokeRc"
'@
    $cpPre = @"
$cpOpen
$cpJobFunctions
`$CorePartitionBenchMask = [int64]$($corePartitionArgs.bench)
`$CorePartitionLoadMask = [int64]$($corePartitionArgs.load)
`$CorePartitionLoadThreads = $PartitionLoadThreads
`$CorePartitionHelperMask = [int64]$($corePartitionArgs.helper)
`$CorePartitionHelperAffinity = [int64]$cpHelperAffinity
`$CorePartitionHelperEncoded = '$cpHelperEncoded'
"@ + @'

$corePartitionErrors = [Collections.Generic.List[string]]::new()
$corePartitionHelper = $null
$corePartitionHelperWhy = $null
$corePartitionHelperNotReady = $false
$corePartitionJobProc = [Diagnostics.Process]::GetCurrentProcess()
$corePartitionJob = [ordered]@{ affinityBefore = $null; affinityRequested = $(if ($CorePartitionBenchMask -ne 0) { Format-CorePartitionMask $CorePartitionBenchMask } else { $null }); affinityApplied = $null; affinityRestored = $null }
$corePartitionStopFile = Join-Path $Work 'core-partition.stop'
$corePartitionReadyFile = Join-Path $Work 'core-partition.ready'
$corePartitionLaunchFile = Join-Path $Work 'core-partition.launch'
$corePartitionMeasuredFile = Join-Path $Work 'core-partition.measured'
$corePartitionHelperOut = Join-Path $Work 'core-partition-helper.json'
$corePartitionFeedPath = $(if ($env:HEAVY_SLOT_FEED) { $env:HEAVY_SLOT_FEED } else { 'C:\temp\hwinfo-log-adapter.csv' })
$corePartitionFeedPreHelper = Read-CorePartitionFeedMark $corePartitionFeedPath
$corePartitionPreHelperUtc = (Get-Date).ToUniversalTime()
# r8 A1: a monotonic reading beside each of the job's wall-clock samples across the measured window (Get-CorePartitionClockSkewMs at the end)
$corePartitionClockPairs = [Collections.Generic.List[object]]::new()
$corePartitionClockPairs.Add(@($corePartitionPreHelperUtc.Ticks, (Get-CorePartitionMonoMs)))
$corePartitionHelperLaunch =[ordered]@{ pid = $null; affinityRequested = (Format-CorePartitionMask $CorePartitionHelperAffinity); affinityObserved = $null; priorityObserved = $null; ready = $false; readyWhy = $null; readyWaitMs = $null }
# sol r6 CP-06: a per-job random key, handed to the helper only (its environment; never a trace, the command line or core-partition.json). The helper
# HMACs its record with it, so a record at its output name that this key does not verify is not the helper's.
$cpKeyBytes = New-Object byte[] 32; $cpRng = [Security.Cryptography.RandomNumberGenerator]::Create(); try { $cpRng.GetBytes($cpKeyBytes) } finally { $cpRng.Dispose() }
$corePartitionHelperNonce = [BitConverter]::ToString($cpKeyBytes).Replace('-', '')
$corePartitionHelperExit = $null
try {
    $corePartitionJob.affinityBefore = Format-CorePartitionMask ([int64]$corePartitionJobProc.ProcessorAffinity)
    $cpPsi = [Diagnostics.ProcessStartInfo]::new("$env:ProgramFiles\PowerShell\7\pwsh.exe", "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $CorePartitionHelperEncoded")
    $cpPsi.UseShellExecute = $false
    $cpPsi.CreateNoWindow = $true
    $cpPsi.Environment['MLV_CP_EXE'] = $exePath
    $cpPsi.Environment['MLV_CP_STOP'] = $corePartitionStopFile
    $cpPsi.Environment['MLV_CP_READY'] = $corePartitionReadyFile
    $cpPsi.Environment['MLV_CP_LAUNCH'] = $corePartitionLaunchFile
    $cpPsi.Environment['MLV_CP_MEASURED'] = $corePartitionMeasuredFile
    $cpPsi.Environment['MLV_CP_OUT'] = $corePartitionHelperOut
    $cpPsi.Environment['MLV_CP_BENCH'] = [string]$CorePartitionBenchMask
    $cpPsi.Environment['MLV_CP_LOAD'] = [string]$CorePartitionLoadMask
    $cpPsi.Environment['MLV_CP_HELPER'] = [string]$CorePartitionHelperAffinity
    $cpPsi.Environment['MLV_CP_THREADS'] = [string]$CorePartitionLoadThreads
    $cpPsi.Environment['MLV_CP_NONCE'] = $corePartitionHelperNonce
    # Bounded: the 30 s ready allowance + the smoke process timeout + 60 s, then the helper ends itself. r9 (Dot 3 = adversary r8 aeacec83 A3):
    # a monotonic budget in ms the helper counts on its own Stopwatch, not a wall-clock instant a clock step could move.
    $cpPsi.Environment['MLV_CP_DEADLINE_MS'] = [string][int64](30000 + [double]$SmokeProcessTimeoutMs + 60000)
    $corePartitionHelper = [Diagnostics.Process]::Start($cpPsi)
    $corePartitionHelperLaunch.pid = $corePartitionHelper.Id
    $corePartitionHelper.ProcessorAffinity = [IntPtr]$CorePartitionHelperAffinity
    $corePartitionHelper.PriorityClass = [Diagnostics.ProcessPriorityClass]::BelowNormal
    $corePartitionHelper.Refresh()
    $corePartitionHelperLaunch.affinityObserved = Format-CorePartitionMask ([int64]$corePartitionHelper.ProcessorAffinity)
    $corePartitionHelperLaunch.priorityObserved = [string]$corePartitionHelper.PriorityClass
    # r8 A4 (adversary r7 6fac125a A4: Test-Path accepted a directory): ready means Test-CorePartitionReadyMarker accepts the marker, a regular file
    # carrying the HMAC of this helper's pid under this job's key; anything else at the 30 s limit (or when the helper has exited) keeps its typed reason.
    $cpReadyToken = Get-CorePartitionReadyToken $corePartitionHelperNonce $corePartitionHelper.Id
    $cpReadyWatch = [Diagnostics.Stopwatch]::StartNew()
    while ((Test-CorePartitionReadyMarker $corePartitionReadyFile $cpReadyToken) -and -not $corePartitionHelper.HasExited -and $cpReadyWatch.ElapsedMilliseconds -lt 30000) { Start-Sleep -Milliseconds 100 }
    $corePartitionHelperLaunch.readyWhy = Test-CorePartitionReadyMarker $corePartitionReadyFile $cpReadyToken
    $corePartitionHelperLaunch.ready = ($null -eq $corePartitionHelperLaunch.readyWhy)
    $corePartitionHelperLaunch.readyWaitMs = [int]$cpReadyWatch.ElapsedMilliseconds
} catch {
    $corePartitionErrors.Add("helper-start: $([string]$_.Exception.Message)")
}
# Adversary r2 A1: a helper that is not ready when the measured launch happens fails every telemetry criterion closed (its record cannot cover the window).
# sol r3 CP-01: the flag, not the reason text, carries it to the scalars, and every later helper reason is appended to this one.
# r8 A3 (adversary r7 6fac125a A3): no helper object (Process.Start threw) is not-ready too, helper-start-failed; the rule no longer needs a helper.
if ($null -eq $corePartitionHelper -or -not $corePartitionHelperLaunch.ready) { $corePartitionHelperNotReady = $true; $corePartitionHelperWhy = $(if ($null -eq $corePartitionHelper) { 'helper-start-failed' } else { Join-CorePartitionWhy 'helper-not-ready-at-launch' ([string]$corePartitionHelperLaunch.readyWhy) }) }
if ($CorePartitionBenchMask -ne 0) {
    try {
        $corePartitionJobProc.ProcessorAffinity = [IntPtr]$CorePartitionBenchMask
        $corePartitionJobProc.Refresh()
        $corePartitionJob.affinityApplied = Format-CorePartitionMask ([int64]$corePartitionJobProc.ProcessorAffinity)
    } catch {
        $corePartitionErrors.Add("job-affinity-set: $([string]$_.Exception.Message)")
    }
}
# Dot B1: the measured window opens HERE, after the helper's ready wait and the job's own affinity set, right before the smoke launch below
# (the pre-helper mark above is recorded separately and never windows the feed).
$corePartitionFeedStart = Read-CorePartitionFeedMark $corePartitionFeedPath
$corePartitionMeasuredLaunchUtc = (Get-Date).ToUniversalTime()
$corePartitionMeasuredLaunchMonoMs = Get-CorePartitionMonoMs
$corePartitionClockPairs.Add(@($corePartitionMeasuredLaunchUtc.Ticks, $corePartitionMeasuredLaunchMonoMs))
try { [void](Publish-AttrCudaText -Path $corePartitionLaunchFile -Value ([string]$corePartitionMeasuredLaunchUtc.Ticks)) } catch { $corePartitionErrors.Add("launch-file: $([string]$_.Exception.Message)") }
Write-JobTrace "step core-partition start helperPid=$($corePartitionHelperLaunch.pid) helperAffinity=$($corePartitionHelperLaunch.affinityObserved) ready=$($corePartitionHelperLaunch.ready) readyWaitMs=$($corePartitionHelperLaunch.readyWaitMs) jobAffinity=$($corePartitionJob.affinityApplied)"
'@ + "`n" + $cpClose + "`n" + @'
Write-JobTrace 'step smoke-launch start (app launch + load + playback)'
try {
try {
    & "$env:ProgramFiles\PowerShell\7\pwsh.exe" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $cmd 1> (Join-Path $legOut 'smoke-stdout.txt') 2> (Join-Path $legOut 'smoke-stderr.txt')
    $smokeRc = $LASTEXITCODE
} catch {
    $smokeLaunchException = $_
}
} finally {
'@
    $cpPost = $cpOpen + "`n" + @'
    # r10 B2: the measured window's end on the monotonic clock; the feed's end read must complete within its declared slack of it. r11 B1 (sol r10
    # B1 = key3 r10, CP-FEED-END-ANCHOR): stamped FIRST, as the smoke call returns, before the affinity restore or any other cleanup, so a stall in
    # cleanup counts against the end read, never moves the end. The end is then cross-checked against the app's last observed-alive poll (below).
    $corePartitionSmokeEndMonoMs = Get-CorePartitionMonoMs
    $corePartitionSmokeEndedAtUtc = (Get-Date).ToUniversalTime()
    try {
        if ($null -ne $corePartitionJob.affinityBefore) {
            $corePartitionJobProc.ProcessorAffinity = [IntPtr][Convert]::ToInt64($corePartitionJob.affinityBefore.Substring(2), 16)
            $corePartitionJobProc.Refresh()
            $corePartitionJob.affinityRestored = Format-CorePartitionMask ([int64]$corePartitionJobProc.ProcessorAffinity)
        }
    } catch {
        $corePartitionErrors.Add("job-affinity-restore: $([string]$_.Exception.Message)")
    }
    # r8 A1: the job's own wall/monotonic gap over its pre-helper, measured-launch and smoke-end reads ($null, so clock-unverified, when unknown)
    $corePartitionJobClockSkewMs = Get-CorePartitionClockSkewMs (@($corePartitionClockPairs | Where-Object { $null -ne $_ }) + , @($corePartitionSmokeEndedAtUtc.Ticks, $corePartitionSmokeEndMonoMs))
    $corePartitionFeedEnd = Read-CorePartitionFeedSince $corePartitionFeedPath ([int64]$corePartitionFeedStart.length) ([string]$corePartitionFeedStart.before)
    # sol r4 CP-02: the measured app is the process the smoke runner launched (its result.json process.id); 0 when unknown, which binds nothing.
    # Its launch..exit window (process.startedAtUtc / endedAtUtc) binds the pid to that process, not a later one reusing it (adversary r5 A3).
    # r2 (Dot pr-780 S1): and the confirmed exit, endedAtUtc - process.exitToEndMs (the runner's stream drain after its wait confirmed the exit,
    # measured on the monotonic clock; adversary 9a2372b7 A1: never the wall-clock exitObservedAtUtc); 0 when the receipt has no number there (an
    # older runner), and the exit-side check then falls back to endedAtUtc.
    # r3 (adversary f5182886 A1): and the runner's launch..end on its monotonic clock (process.elapsedMonoMs, raw: the verdict parses it and checks
    # endedAtUtc - startedAtUtc against it); $null when the receipt has none (an older runner).
    $corePartitionMeasuredPid = [int64]0; $corePartitionMeasuredStartTicks = [int64]0; $corePartitionMeasuredEndTicks = [int64]0; $corePartitionMeasuredExitTicks = [int64]0; $corePartitionMeasuredExitToEndMs = $null; $corePartitionMeasuredRunnerElapsedMonoMs = $null
    try {
        $cpRunnerProcess = ([IO.File]::ReadAllText($resultPath) | ConvertFrom-Json).process
        if ($null -ne $cpRunnerProcess -and $null -ne $cpRunnerProcess.id) { $corePartitionMeasuredPid = [int64]$cpRunnerProcess.id }
        if ($null -ne $cpRunnerProcess) { $corePartitionMeasuredStartTicks = ConvertTo-CorePartitionUtcTicks $cpRunnerProcess.startedAtUtc; $corePartitionMeasuredEndTicks = ConvertTo-CorePartitionUtcTicks $cpRunnerProcess.endedAtUtc }
        if ($null -ne $cpRunnerProcess -and $null -ne $cpRunnerProcess.PSObject.Properties['elapsedMonoMs']) { $corePartitionMeasuredRunnerElapsedMonoMs = $cpRunnerProcess.elapsedMonoMs }
        # adversary 56b25d8b A2: a value that is there but does not parse, is negative or is longer than the runner's launch..end window is no exit:
        # -1, which the verdict refuses (measured-exit-stamp-inconsistent), never a silent fall back to endedAtUtc. null (termination never
        # confirmed) falls back.
        if ($null -ne $cpRunnerProcess -and $null -ne $cpRunnerProcess.PSObject.Properties['exitToEndMs'] -and $null -ne $cpRunnerProcess.exitToEndMs -and $corePartitionMeasuredEndTicks -gt 0) {
            $corePartitionMeasuredExitToEndMs = (ConvertFrom-CorePartitionNumber $cpRunnerProcess.exitToEndMs 'double').value
            $cpDrainTicks = $(if ($null -ne $corePartitionMeasuredExitToEndMs) { [double]$corePartitionMeasuredExitToEndMs * 1e4 } else { [double]::NaN })
            $corePartitionMeasuredExitTicks = $(if ([double]::IsNaN($cpDrainTicks) -or $cpDrainTicks -lt 0 -or $cpDrainTicks -gt [double]($corePartitionMeasuredEndTicks - $corePartitionMeasuredStartTicks)) { [int64]-1 } else { $corePartitionMeasuredEndTicks - [int64][math]::Floor($cpDrainTicks) })
        }
    } catch { $corePartitionErrors.Add("measured-pid: $([string]$_.Exception.Message)") }
    if ($null -ne $corePartitionHelper) {
        # The pid goes to the helper BEFORE the stop file, so the helper binds its record to it as it ends.
        try { [void](Publish-AttrCudaText -Path $corePartitionMeasuredFile -Value ([string]$corePartitionMeasuredPid)) } catch { $corePartitionErrors.Add("measured-pid-file: $([string]$_.Exception.Message)") }
        try { [void](Publish-AttrCudaText -Path $corePartitionStopFile -Value 'stop') } catch { $corePartitionErrors.Add("helper-stop-file: $([string]$_.Exception.Message)") }
        try {
            if (-not $corePartitionHelper.WaitForExit(20000)) {
                $corePartitionHelperWhy = Join-CorePartitionWhy $corePartitionHelperWhy 'helper-killed-after-stop-timeout'
                $corePartitionHelper.Kill()
                [void]$corePartitionHelper.WaitForExit(5000)
            }
        } catch { $corePartitionErrors.Add("helper-stop: $([string]$_.Exception.Message)") }
        # sol r6 CP-06: the helper's own exit code, read only once it has exited (an unread code vouches for nothing; a kill reads -1)
        try { if ($corePartitionHelper.HasExited) { $corePartitionHelperExit = $corePartitionHelper.ExitCode } } catch { $corePartitionErrors.Add("helper-exit: $([string]$_.Exception.Message)") }
    } else { $corePartitionHelperWhy = Join-CorePartitionWhy $corePartitionHelperWhy 'helper-not-started' }
    $corePartitionHelperRecord = $null
    if (Test-Path -LiteralPath $corePartitionHelperOut -PathType Leaf) {
        # sol r6 CP-06 / CP-07 (was schema + pid only, which a record another writer planted with the live pid from the trace line passed): the record
        # is used only when Test-CorePartitionHelperRecord accepts it: its bytes verify under this job's key (HMAC beside it), it carries the helper
        # schema and the launch pid (a positive number), the helper exited 0, and every number in it parses. Each check runs inside this try, so no
        # record content throws past it; a refused record is $null with its typed reason and is neither scored nor published.
        $cpRecordWhy = $null
        try {
            $cpRecordBytes = [IO.File]::ReadAllBytes($corePartitionHelperOut)
            $cpRecordMac = $(if (Test-Path -LiteralPath "$corePartitionHelperOut.mac" -PathType Leaf) { [IO.File]::ReadAllText("$corePartitionHelperOut.mac") })
            $cpRecord = $null
            try { $cpRecord = [Text.Encoding]::UTF8.GetString($cpRecordBytes) | ConvertFrom-Json } catch { $cpRecordWhy = 'helper-record-unparseable' }
            if ($null -eq $cpRecord) { if (-not $cpRecordWhy) { $cpRecordWhy = 'helper-record-unparseable' } }
            else {
                $cpRecordWhy = Test-CorePartitionHelperRecord $cpRecord $corePartitionHelperLaunch.pid $corePartitionHelperExit (Test-CorePartitionHelperMac $cpRecordBytes $cpRecordMac $corePartitionHelperNonce)
                if (-not $cpRecordWhy) { $corePartitionHelperRecord = $cpRecord }
            }
        } catch { $cpRecordWhy = 'helper-record-unparseable'; $corePartitionErrors.Add("helper-record: $([string]$_.Exception.Message)") }
        if ($cpRecordWhy) { $corePartitionHelperWhy = Join-CorePartitionWhy $corePartitionHelperWhy $cpRecordWhy }
    } elseif (-not $corePartitionHelperWhy) { $corePartitionHelperWhy = 'helper-record-missing' }
    # r11 B1: the measured app's last observed-alive poll on the job's monotonic base, from the measured-app verdict ($null when it refused)
    $cpAppVerdict = @{ why = 'measured-app-unverified' }
    try { $cpAppVerdict = Test-CorePartitionMeasuredApp $corePartitionHelperRecord $corePartitionMeasuredPid $corePartitionMeasuredStartTicks $corePartitionMeasuredEndTicks $corePartitionJobClockSkewMs $corePartitionMeasuredExitTicks $corePartitionMeasuredRunnerElapsedMonoMs } catch { $corePartitionErrors.Add("measured-app: $([string]$_.Exception.Message)") }
    $corePartitionAppAliveMonoMs = Get-CorePartitionAppAliveMonoMs $corePartitionHelperRecord $cpAppVerdict
    # r13 (Dot 6452868627, CP-FEED-START-ANCHOR): the window's start is bound to the measured session's playback start, read from the run log the
    # result names (the same hash-checked snapshot the metrics read; unresolvable is feed-window-start-unverified). r13c (HUB RULING
    # 20261028T0021Z, rule (a)): that start, once trusted, is the window START: the feed rows sampled before it (the runner's start, the app
    # launch, the clip load, the settle) are excluded on the job's monotonic clock, so they never dilute the playback means and a late start
    # is no refusal. The gap is published as telemetry (feed.startGapMs), with the count of rows excluded (feed.startExcludedRows).
    $cpRunLogText = $null
    # r13b (adversary r13 028f4619 A2): the resolver hashes the snapshot and returns its path, so the bytes read here are hashed again and used
    # only when they are the bytes it checked (its sha256, bound to result.json's evidence.runLogSnapshot); a same-length rewrite between the
    # check and this read is refused (run-log-changed-after-check; no text, so feed-window-start-unverified), never consumed. $cpRunLogText is
    # also what the later metrics read must equal (r13b A2 binding, below).
    try {
        $cpRunLogResolved = Resolve-AttrCudaSmokeRunLog -ResultJsonPath $resultPath -ContainingRoot $Work
        $cpRunLogBytes = [IO.File]::ReadAllBytes([string]$cpRunLogResolved.path)
        $cpRunLogHasher = [Security.Cryptography.SHA256]::Create()
        try { $cpRunLogSha = [BitConverter]::ToString($cpRunLogHasher.ComputeHash($cpRunLogBytes)).Replace('-', '').ToLowerInvariant() } finally { $cpRunLogHasher.Dispose() }
        if ([string]::IsNullOrEmpty([string]$cpRunLogResolved.sha256) -or $cpRunLogSha -ne ([string]$cpRunLogResolved.sha256).ToLowerInvariant()) { $corePartitionErrors.Add('playback-start-log: run-log-changed-after-check') }
        else { $cpRunLogText = [Text.Encoding]::UTF8.GetString($cpRunLogBytes) }
    } catch { $corePartitionErrors.Add("playback-start-log: $([string]$_.Exception.Message)") }
    # r13b (A1): the skew counted against the start is the larger of the job's own (three reads) and the helper's (its 200 ms polls), when it has one
    $cpStartSkewMs = $corePartitionJobClockSkewMs
    if ($null -ne $corePartitionHelperRecord -and $null -ne $cpStartSkewMs) { $cpHelperSkew = (ConvertFrom-CorePartitionNumber $corePartitionHelperRecord.clockSkewMaxMs 'double').value; if ($null -ne $cpHelperSkew) { $cpStartSkewMs = [math]::Max([double]$cpStartSkewMs, [math]::Abs($cpHelperSkew)) } }
    $corePartitionPlaybackStart = Get-CorePartitionPlaybackStart $cpRunLogText $corePartitionMeasuredLaunchUtc.Ticks $corePartitionMeasuredLaunchMonoMs $corePartitionFeedStart.monoMs $cpStartSkewMs $corePartitionSmokeEndMonoMs
    # r13c (rule (a)): the anchor, only for a trusted start (a refused one publishes no window field: Get-CorePartitionStartBoundFeed)
    $cpStartAnchor = $(if ($null -ne $corePartitionPlaybackStart -and -not $corePartitionPlaybackStart.why) { @{ startMonoMs = $corePartitionPlaybackStart.startMonoMs; launchUtcTicks = $corePartitionMeasuredLaunchUtc.Ticks; launchMonoMs = $corePartitionMeasuredLaunchMonoMs; skewMs = $cpStartSkewMs } })
    $cpFeedWindow = Get-CorePartitionFeedSummary $corePartitionFeedStart $corePartitionFeedEnd 120 $corePartitionFeedPreHelper $corePartitionSmokeEndMonoMs 2000 $corePartitionAppAliveMonoMs 10000 $cpStartAnchor
    $corePartitionFeedSummary = Get-CorePartitionReadyFeed (Get-CorePartitionStartBoundFeed $cpFeedWindow $corePartitionPlaybackStart) $corePartitionHelperNotReady
    # sol r4 CP-05: set until core-partition.json is saved, so any failure on the way leaves every acceptance flag false with this reason.
    $corePartitionPublishWhy = 'core-partition-json-unpublished'
    # r14 (sol r13d B1): the record is built here and published ONCE, after the snapshot comparison (Publish-CorePartitionRecord): on the success
    # path before its summary, on every other exit from the job's outer finally. Nothing is published before that comparison.
    $corePartitionRecord = $null
    try {
        $corePartitionRecord = [ordered]@{
            schema = 'mlv-app/core-partition/v1'; card = 'BACHELOR-CORE-PARTITION-AB-1'
            requested = [ordered]@{ benchMask = $corePartitionJob.affinityRequested; loadMask = $(if ($CorePartitionLoadMask -ne 0) { Format-CorePartitionMask $CorePartitionLoadMask } else { $null }); loadThreads = $CorePartitionLoadThreads; helperMask = (Format-CorePartitionMask $CorePartitionHelperMask) }
            job = $corePartitionJob
            helperLaunch = $corePartitionHelperLaunch
            helperWhy = $corePartitionHelperWhy
            helperNotReady = $corePartitionHelperNotReady
            # r9 (Dot 4): the samples and load are clipped to the helper's last poll that saw the app alive, so the window's end is known to within
            # the gap between that poll and the one that saw it gone (adversary r9 5592421d A2: the measured gap, nominally one 200 ms poll interval,
            # not a constant; null when the app evidence is refused): endpointErrorBoundMs. LIMIT, CORE-PARTITION-PROCESS-START-EVENTS-1.
            measured = [ordered]@{ pid = $corePartitionMeasuredPid; startUtcTicks = $corePartitionMeasuredStartTicks; endUtcTicks = $corePartitionMeasuredEndTicks; exitToEndMs = $corePartitionMeasuredExitToEndMs; exitUtcTicks = $corePartitionMeasuredExitTicks; exitStamp = $cpAppVerdict.exitStamp; runnerElapsedMonoMs = $corePartitionMeasuredRunnerElapsedMonoMs; runnerClock = $cpAppVerdict.runnerClock; runnerClockSkewMs = $cpAppVerdict.runnerSkewMs; jobClockSkewMs = $corePartitionJobClockSkewMs; endpointErrorBoundMs = $cpAppVerdict.endpointMs }
            measuredApp = $cpAppVerdict.why
            helper = $corePartitionHelperRecord
            feed = [ordered]@{
                path = $corePartitionFeedPath
                # sol r6 CP-09: each mark's monotonic read time, wall read time and the feed's last-write stamp (freshness is in summary.reasons)
                preHelperMark = [ordered]@{ exists = $corePartitionFeedPreHelper.exists; length = $corePartitionFeedPreHelper.length; shortRead = $corePartitionFeedPreHelper.shortRead; monoMs = $corePartitionFeedPreHelper.monoMs; doneMs = $corePartitionFeedPreHelper.doneMs; readUtcTicks = $corePartitionFeedPreHelper.readUtcTicks; lastWriteUtcTicks = $corePartitionFeedPreHelper.lastWriteUtcTicks; utc = $corePartitionPreHelperUtc.ToString('o') }
                startMark = [ordered]@{ exists = $corePartitionFeedStart.exists; length = $corePartitionFeedStart.length; beforeOffset = $corePartitionFeedStart.beforeOffset; shortRead = $corePartitionFeedStart.shortRead; monoMs = $corePartitionFeedStart.monoMs; doneMs = $corePartitionFeedStart.doneMs; readUtcTicks = $corePartitionFeedStart.readUtcTicks; lastWriteUtcTicks = $corePartitionFeedStart.lastWriteUtcTicks }
                endMark = [ordered]@{ exists = $corePartitionFeedEnd.exists; length = $corePartitionFeedEnd.length; shortRead = $corePartitionFeedEnd.shortRead; monoMs = $corePartitionFeedEnd.monoMs; doneMs = $corePartitionFeedEnd.doneMs; readUtcTicks = $corePartitionFeedEnd.readUtcTicks; lastWriteUtcTicks = $corePartitionFeedEnd.lastWriteUtcTicks; windowStartsMidRow = $corePartitionFeedEnd.windowStartsMidRow }
                windowUtc = [ordered]@{ start = $corePartitionMeasuredLaunchUtc.ToString('o'); end = $corePartitionSmokeEndedAtUtc.ToString('o') }
                # r11 (CORE-PARTITION-FEED-WINDOW-PROVENANCE-1): the boundary Get-CorePartitionFeedSummary judged, so it is auditable here: the window
                # end, the end read's slack past it, the app's last observed-alive poll it was cross-checked against, the lag between them and that
                # lag's slack
                windowEndMonoMs = $corePartitionSmokeEndMonoMs; endReadSlackMs = 2000; appLastAliveMonoMs = $corePartitionAppAliveMonoMs
                windowEndLagMs = $(if ($null -ne $corePartitionAppAliveMonoMs) { $corePartitionSmokeEndMonoMs - $corePartitionAppAliveMonoMs }); endLagSlackMs = 10000
                # r13 (CP-FEED-START-ANCHOR): the start side of the same boundary: the measured session's playback start (UTC ticks, from its
                # playback_smoke.start log stamp), its gap after the start mark in ms (published refused or not) and the verdict. r13c (rule (a)):
                # the window opens at that start (startMonoMs, the job's monotonic clock); startExcludedRows is the count of feed rows sampled
                # before it and left out (null when no trusted start anchored the window); no slack bounds the gap any more
                playbackStartUtcTicks = $corePartitionPlaybackStart.playbackStartUtcTicks; playbackSession = $corePartitionPlaybackStart.session
                startGapMs = $corePartitionPlaybackStart.gapMs; startWhy = $corePartitionPlaybackStart.why
                startMonoMs = $corePartitionPlaybackStart.startMonoMs; startExcludedRows = $cpFeedWindow.startExcludedRows
                # r13b (A1): the start stamp's disagreement with the app's monotonic elapsed_ms, and the gap's clock-proof ceiling on the job's clock
                startStampDisagreeMs = $corePartitionPlaybackStart.stampDisagreeMs; startGapMonoMaxMs = $corePartitionPlaybackStart.gapMonoMaxMs
                summary = $corePartitionFeedSummary
            }
            perCoreTemperature = 'not in the feed (column 3 is the package / hottest core); adding columns is the Bachelor session''s work'
            errors = $corePartitionErrors.ToArray()
        }
    } catch { $corePartitionErrors.Add("record: $([string]$_.Exception.Message)") }
    # r14: from here every exit publishes it once (the success path's region 2, else the outer finally's region 4)
    $corePartitionPublishPending = $true
    Write-JobTrace "step core-partition done helperWhy=$corePartitionHelperWhy publication=pending jobAffinityRestored=$($corePartitionJob.affinityRestored) errors=$($corePartitionErrors.Count)"
'@ + "`n" + $cpClose + "`n" + @'
}
Write-JobTrace "step smoke-launch done rc=$smokeRc"
'@
    $text = Edit-DualVenueTemplate $text $cpLaunchOld ($cpPre + "`n" + $cpPost)
    $cpMetricsAnchor = '# A SUCCESS summary.json, which the failure paths above all write but the success path did not:'
    $text = Edit-DualVenueTemplate $text $cpMetricsAnchor ($cpOpen + "`n" + @'
# r13b (adversary r13b 82510ec1 A2): the window's start was judged on the core-partition read of the run log ($cpRunLogText, hash-checked at
# the smoke's end); the metrics resolve and read it again ($rawLog). Two texts that differ did not come from one snapshot, so every window field
# is refused (run-log-snapshot-mismatch), in the summary and in core-partition.json. r14 (sol r13d B1): that comparison now comes before the one
# publication of core-partition.json (Publish-CorePartitionRecord), so no unrefused window is ever on disk first. Pending is cleared first, so
# the outer finally never publishes it a second time.
$corePartitionPublishPending = $false
$cpPublication = Publish-CorePartitionRecord $corePartitionRecord $corePartitionFeedSummary $rawLog $cpRunLogText $Pub $corePartitionErrors
$corePartitionFeedSummary = $cpPublication.feed; $corePartitionPublishWhy = $cpPublication.publishWhy
Write-JobTrace "step core-partition published site=success publishWhy=$corePartitionPublishWhy snapshotWhy=$($cpPublication.snapshotWhy) errors=$($corePartitionErrors.Count)"
# r14 item 2 (Dot pr-696 df08bde): core-partition.json and its typed status both failed to write, so no durable record says this run's partition
# was refused: the summary is refused (CORE_PARTITION_UNRECORDED, exit 32), never a success standing on an in-memory reason.
if ($cpPublication.unrecorded) {
    try { Save-Json ([ordered]@{ schema='playback-attr-3-cuda-venue.v1'; result='CORE_PARTITION_UNRECORDED'; reason='core-partition-json-unpublished+unpublished-status-unwritten'; fixtureRehearsal=$FixtureRehearsal; corePartitionErrors=$corePartitionErrors.ToArray(); sourceCommit=$SourceCommit; clipId=$ClipId; artifactRoot=$Pub }) (Join-Path $Pub 'summary.json') } catch { }
    Write-Output "RESULT=CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten ARTIFACTS=$Pub"
    exit 32
}
$corePartitionScalars = Get-CorePartitionScalars $corePartitionHelperRecord $corePartitionFeedSummary $CorePartitionBenchMask $CorePartitionLoadMask $CorePartitionLoadThreads (Get-CorePartitionWorkerThreads $rawLog) $corePartitionHelperWhy $corePartitionHelperNotReady $corePartitionMeasuredPid $corePartitionPublishWhy $corePartitionMeasuredStartTicks $corePartitionMeasuredEndTicks $corePartitionJobClockSkewMs $corePartitionMeasuredExitTicks $corePartitionMeasuredRunnerElapsedMonoMs
'@ + "`n" + $cpClose + "`n" + $cpMetricsAnchor)
    $cpMetricsAt = $text.IndexOf($cpMetricsAnchor, [StringComparison]::Ordinal)
    $cpKeysAnchor = '    cpuFrames = $gpuSummary.cpuFrames' + $cpEol
    $cpKeysAt = $text.IndexOf($cpKeysAnchor, $cpMetricsAt, [StringComparison]::Ordinal)
    if ($cpKeysAt -lt 0) { throw 'CORE_PARTITION_SUMMARY_ANCHOR_MISSING the success summary has no cpuFrames line to put the core-partition scalars after' }
    $cpKeyNames = @('corePartitionTelemetry', 'corePartitionTopologyOk', 'appAffinityObserved', 'benchAffinityRequested', 'benchAffinityApplied', 'partitionLoadMask', 'partitionLoadThreads', 'partitionLoadApplied', 'partitionLoadGBps',
        'pkgWattsMean', 'pkgWattsMax', 'pkgTempCMean', 'pkgTempCMax', 'pkgThrottledRows', 'pkgTempCAtStart', 'pcoreMHzMean', 'ecoreMHzMean', 'pcoreParkedSampleFraction', 'playbackWorkerThreads', 'corePartitionNullReasons')
    $cpKeyLines = @("    $cpOpen") + @($cpKeyNames | ForEach-Object { "    $_ = `$corePartitionScalars['$_']" }) + @("    $cpClose")
    $text = $text.Substring(0, $cpKeysAt + $cpKeysAnchor.Length) + (($cpKeyLines -join $cpEol) + $cpEol) + $text.Substring($cpKeysAt + $cpKeysAnchor.Length)
    # r14 (sol r13d B1): region 4, the shared finalization boundary. The job's outer finally runs on every exit from its try (each failure
    # terminal's exit N, an uncaught throw such as a smoke-artifact publish after the later log read); a core-partition record still pending
    # there is published once, after the same comparison: $rawLog is the job's later read of the run log, absent when the job ended before it
    # (run-log-snapshot-unconfirmed). r14 item 2: a status write that failed too is named on the result stream (CORE_PARTITION_UNRECORDED);
    # the exit code stays the terminal's own, already non-zero. Variables are probed by name: an exit before region 1 has none of them.
    $cpFinallyAnchor = "} finally {`n    if (`$OwnerClipDir) {`n"
    $text = Edit-DualVenueTemplate $text $cpFinallyAnchor ("} finally {`n    $cpOpen`n" + @'
    if ((Test-Path -LiteralPath 'variable:corePartitionPublishPending') -and $corePartitionPublishPending) {
        $corePartitionPublishPending = $false
        try {
            $cpLaterLog = $(if (Test-Path -LiteralPath 'variable:rawLog') { $rawLog })
            $cpPublication = Publish-CorePartitionRecord $corePartitionRecord $corePartitionFeedSummary $cpLaterLog $cpRunLogText $Pub $corePartitionErrors
            Write-JobTrace "step core-partition published site=finally publishWhy=$($cpPublication.publishWhy) snapshotWhy=$($cpPublication.snapshotWhy) errors=$($corePartitionErrors.Count)"
            if ($cpPublication.unrecorded) { Write-Output "CORE_PARTITION_UNRECORDED REASON=core-partition-json-unpublished+unpublished-status-unwritten ARTIFACTS=$Pub" }
        } catch { Write-Output "CORE_PARTITION_UNRECORDED REASON=finalize-threw ARTIFACTS=$Pub" }
    }
'@ + "`n    $cpClose`n    if (`$OwnerClipDir) {`n")
    $timeBudget['corePartitionSec'] = 90
    $timeBudget['jobTimeoutSec'] = [int]($timeBudget.jobTimeoutSec + 90)
}

# --- CUDA-HEADROOM-UTIL-SAMPLER-1: utilisation sampler helpers ---------------------------------------
# Spliced verbatim into a -UtilSample job (Get-CorePartitionFunctionSource); test_util_sample_leg lifts them from this file by AST (*UtilSample*).
# FAIL OPEN: each one returns a typed status and catches its own failures; nothing here sets an exit code or touches a verdict.

# BENCH-GPU-CLOCKS-FLUSH-1: the GPU side's pre-launch deadline. ONE Stopwatch and budget ($utilSampleGpuPreLaunchMs, started once before the resolver)
# is passed to every pre-launch probe: Open-UtilSampleNvidiaSmi, the dGPU-state read, New-UtilSampleOwnedFile, Process.Start and the image read. No
# probe is issued with under 1000 ms left; a probe whose answer or failure comes back after the deadline, or that fails with under 1000 ms left (the
# deadline cut it), is refused with the same reason, never its own: unavailable(pre-launch-deadline), and a started pid is killed. r3 (sol S2, opus
# TB-01): each probe is told to $CallLog (a test seam, $null in production) just before it is issued, which is where a fake clock advances in the sweep.
function New-UtilSampleDeadline([double]$BudgetMs) { [ordered]@{ watch = [Diagnostics.Stopwatch]::StartNew(); budgetMs = $BudgetMs } }
# Milliseconds left on it; an unreadable deadline (no stopwatch, no budget, a non-finite value) has none left (fail closed).
function Get-UtilSampleTimeLeftMs($Deadline) {
    try {
        $e = $Deadline.watch.Elapsed
        if ($e -isnot [TimeSpan] -or -not $Deadline.Contains('budgetMs')) { return [double]-1 }
        $left = [double]$Deadline.budgetMs - [double]$e.TotalMilliseconds
        if ([double]::IsNaN($left) -or [double]::IsInfinity($left)) { return [double]-1 }
        return $left
    } catch { return [double]-1 }
}
# r3: a probe's failure after it returned: pre-launch-deadline when it came back with under 1000 ms left (cut by, or past, the deadline), else $Own.
function Get-UtilSampleLateWhy($Deadline, [string]$Own) { if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { 'pre-launch-deadline' } else { $Own } }
# r3 adversary A3: the guard immediately before a probe: 1000 ms or more left, then $CallLog is told the probe, then the time is read AGAIN (so an
# interval spent between the first read and the dispatch, the seam's or a scheduler's, is never credited to the probe). $true = issue it now.
function Test-UtilSampleProbeLeft($Deadline, $CallLog, [string]$What) {
    if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { return $false }
    # r4 adversary A8: whatever the log's Add returns is discarded, so the guard's output is the one Boolean below
    if ($null -ne $CallLog) { [void]$CallLog.Add($What) }
    return ((Get-UtilSampleTimeLeftMs $Deadline) -ge 1000)
}
# r3 (sol S1, adversary A1): one no-follow walk of a candidate path, from its drive root down to the leaf, each component read as itself
# (Get-AttrCudaFileId without -FollowLinks). Open-UtilSampleNvidiaSmi runs it before the hold is opened and again after. Returns { why; ids }: why
# $null with one identity per component, else absent (Win32 2/3), nvidia-smi-reparse, nvidia-smi-open-failed or pre-launch-deadline.
function Get-UtilSampleSmiWalk([string]$Path, $Parts, $Deadline, $CallLog) {
    $w = @{ why = $null; ids = [Collections.Generic.List[object]]::new() }
    $cur = $Path.Substring(0, 3); $pp = $cur
    foreach ($seg in @(@('') + @($Parts))) {
        if ($seg -ne '') { $pp = $cur; $cur = $cur.TrimEnd('\') + '\' + $seg }
        if (-not (Test-UtilSampleProbeLeft $Deadline $CallLog "fileid $cur")) { $w.why = 'pre-launch-deadline'; break }
        $id = $null; $fw = $null
        try { $id = Get-AttrCudaFileId -Path $cur }
        catch { $fw = Get-UtilSampleLateWhy $Deadline $(if ([string]$_.Exception.Message -match 'Win32 error [23]\)') { 'absent' } else { 'nvidia-smi-open-failed' }) }
        if ($null -ne $fw) { $w.why = $fw; break }
        if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $w.why = 'pre-launch-deadline'; break }
        if ($id.IsReparsePoint) { $w.why = 'nvidia-smi-reparse'; break }
        # r4 adversary A5: a by-name read follows links in every component but its last, so a parent swapped for a junction after its own read would
        # make this read land behind it. The parent is read again, as itself, right after: it must still be the identity read before and no
        # reparse point, so a swap during the walk is refused before any handle is opened on the target (what is left after the walk's last read is
        # the post-hold walk's to refuse)
        if ($w.ids.Count -gt 0) {
            if (-not (Test-UtilSampleProbeLeft $Deadline $CallLog "fileid $pp")) { $w.why = 'pre-launch-deadline'; break }
            $pid2 = $null
            try { $pid2 = Get-AttrCudaFileId -Path $pp } catch { $w.why = Get-UtilSampleLateWhy $Deadline 'nvidia-smi-identity-mismatch'; break }
            if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $w.why = 'pre-launch-deadline'; break }
            if ($pid2.IsReparsePoint) { $w.why = 'nvidia-smi-reparse'; break }
            $pa = $w.ids[$w.ids.Count - 1]
            if ($pid2.VolumeSerialNumber -ne $pa.VolumeSerialNumber -or $pid2.FileIndexHigh -ne $pa.FileIndexHigh -or $pid2.FileIndexLow -ne $pa.FileIndexLow) { $w.why = 'nvidia-smi-identity-mismatch'; break }
        }
        $w.ids.Add($id)
    }
    $w
}

# nvidia-smi.exe, opened and held before it is trusted. Exactly two candidates (the System32 directory, then NVSMI under Program Files; -Candidates
# replaces them in a test); no search path is read. For each candidate, after its text (a drive-letter root, plain components, no reserved device
# name) and its drive type: (i) read every component from the drive root down to the leaf by its own name (Get-AttrCudaFileId without -FollowLinks),
# BEFORE anything is opened through a link (r3 sol S1): any reparse point, live or dangling, refuses it with no handle on its target, and a component
# that does not exist (Win32 2/3) makes the candidate absent; (ii) open the leaf for read, sharing read only: that handle is the HOLD, so the file
# cannot be written, deleted or renamed while it is held; (iii) the held handle's identity must be the walked leaf's (a link swapped into the path
# between (i) and (ii) opens another file and is refused here). Any refusal disposes the hold. Returns { path; hold; id; reason } (reason $null when
# held). An absent candidate (or an empty one) moves on to the next; when none is held, reason is the first refusal, else nvidia-smi-missing.
# $CallLog (a test seam, $null in production) is told each probe before it is issued. Every probe is under the one $Deadline (see
# New-UtilSampleDeadline). The hold is released only by Stop-UtilSampleAll, once nvidia-smi has stopped or never started (Start-UtilSampleGpu keeps
# it as smiHold).
# CASES (BENCH-GPU-CLOCKS-FLUSH-1):
#   case mid_segment_junction: a junction in a middle directory of the candidate path is refused (nvidia-smi-reparse)
#   case last_segment_junction: a junction as the last directory (the one holding nvidia-smi.exe) is refused (nvidia-smi-reparse)
#   case file_symlink_leaf: nvidia-smi.exe itself a symbolic link is refused (nvidia-smi-reparse)
#   case not_local_root: a root that is not a drive letter (UNC, a \\?\ or \\.\ device path, provider-qualified, relative, drive-relative) is refused by its text, before any probe (nvidia-smi-not-local)
#   case non_fixed_drive: a drive letter whose DriveInfo type is not Fixed (network, removable, absent) is refused after that one read (nvidia-smi-not-local)
#   case non_canonical_path: a path Windows would rewrite ('.', '..', an empty component, a trailing dot or space, a stream colon, a forward slash) is refused by its text, before any probe (nvidia-smi-not-local)
#   case missing_candidates: no candidate exists: nvidia-smi-missing; an empty candidate is skipped without ending the search
#   case open_failed: a candidate that exists but cannot be opened for read (another handle shares nothing), or whose walk cannot be read, is refused (nvidia-smi-open-failed)
#   case identity_mismatch: the leaf's own identity (volume serial + file index, read on its name) is not the held handle's: refused (nvidia-smi-identity-mismatch)
#   case plain_file_accepted: a plain local file comes back with its live hold and the id that both its name and the hold carry
#   case hold_blocks_rename_and_delete: the hold shares read only, so the leaf cannot be deleted or renamed, nor its directory renamed, while it is held
#   case hold_released_after_stop: the hold stays in the GPU start record and is released only once nvidia-smi has stopped (or never started)
#   case swap_between_check_and_start: a swap of the leaf's directory between the check and Process.Start is refused by the hold, or caught by the image check
#   case image_mismatch_killed: the started process's image file is not the held file: that pid only is killed (nvidia-smi-image-mismatch)
#   case image_unverified_killed: the started process's image identity cannot be read: that pid only is killed (nvidia-smi-image-unverified)
#   case dgpu_probe_cut_at_deadline: each CIM read of the dGPU state carries -OperationTimeoutSec inside what is left of the one budget (pre-launch-deadline)
#   case no_probe_under_1000ms: with under 1000 ms of the budget left no probe is issued at all: unavailable(pre-launch-deadline), no process, no CSV
#   case late_result_refused: a probe (CIM read, file identity, Process.Start) that answers after the deadline is refused with the same reason; a started pid is killed
#   case synchronous_residual: what the deadline cannot cut (the RESIDUAL line below); every CIM call is time-limited and no PnP cmdlet or search-path read remains
#   case tail_not_flushed: a window whose last GPU row lags its end by more than max(500 ms, 2 x the median row gap) is unavailable(gpu-tail-not-flushed), never ok
#   case flush_bytes_measured: gpu-util.csv's length is recorded just before nvidia-smi is killed and just after it exited (tail.bytesAtStop / bytesAfterExit)
#   case names_have_fixtures: every case named here has a test_case_<name> fixture in tools/repo_hygiene/test_util_sample_leg.py, and the reverse
# RESIDUAL (case synchronous_residual): a synchronous local CreateFileW (IO.File.Open, Get-AttrCudaFileId) or Process.Start on a Fixed local drive cannot be cut in-process; the deadline is checked before and after each, never during.
function Open-UtilSampleNvidiaSmi($Candidates = $null, $Deadline = $null, $CallLog = $null) {
    $o = [ordered]@{ path = ''; hold = $null; id = $null; reason = 'nvidia-smi-missing' }
    $first = $null
    try {
        if ($null -eq $Deadline) { $Deadline = New-UtilSampleDeadline 15000 }
        if ($null -eq $Candidates) {
            $Candidates = @(([string][Environment]::SystemDirectory).TrimEnd('\') + '\nvidia-smi.exe')
            if (-not [string]::IsNullOrWhiteSpace([string]$env:ProgramFiles)) { $Candidates += ([string]$env:ProgramFiles).TrimEnd('\') + '\NVIDIA Corporation\NVSMI\nvidia-smi.exe' }
        }
        foreach ($c in @($Candidates)) {
            $p = [string]$c
            if ([string]::IsNullOrWhiteSpace($p)) { continue }
            $why = $null; $hold = $null
            try {
                # the text first, with no probe: a drive-letter root, then plain components only (no reserved device name such as NUL or COM1)
                $parts = @($p.Substring([math]::Min(3, $p.Length)).Split('\'))
                if ($p -cnotmatch '^[A-Za-z]:\\' -or @($parts | Where-Object { $_ -eq '' -or $_ -match '^\.+$' -or $_ -match '[. ]$' -or $_ -match '[/:*?"<>|\x00-\x1f]' -or $_ -match '^(CON|PRN|AUX|NUL|COM[0-9¹²³]|LPT[0-9¹²³])(\..*)?$' }).Count -gt 0) { $why = 'nvidia-smi-not-local' }
                elseif ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { $why = 'pre-launch-deadline' }
                elseif (-not (Test-UtilSampleProbeLeft $Deadline $CallLog "drive $($p.Substring(0, 2))")) { $why = 'pre-launch-deadline' }
                else {
                    $dt = [IO.DriveInfo]::new($p.Substring(0, 1)).DriveType
                    if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $why = 'pre-launch-deadline' }
                    elseif ($dt -ne [IO.DriveType]::Fixed) { $why = 'nvidia-smi-not-local' }
                }
                # (i) the walk, each component read as itself, before any open that would follow a link
                $w1 = $null
                if ($null -eq $why) { $w1 = Get-UtilSampleSmiWalk $p $parts $Deadline $CallLog; $why = $w1.why }
                # (ii) the hold
                if ($null -eq $why) {
                    if (-not (Test-UtilSampleProbeLeft $Deadline $CallLog "open $p")) { $why = 'pre-launch-deadline' }
                    else {
                        try { $hold = [IO.File]::Open($p, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) }
                        catch {
                            $ex = $_.Exception
                            while ($ex -is [Management.Automation.MethodInvocationException] -and $null -ne $ex.InnerException) { $ex = $ex.InnerException }
                            $why = Get-UtilSampleLateWhy $Deadline $(if ($ex -is [IO.FileNotFoundException] -or $ex -is [IO.DirectoryNotFoundException]) { 'absent' } else { 'nvidia-smi-open-failed' })
                        }
                        if ($null -eq $why -and (Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $why = 'pre-launch-deadline' }
                    }
                }
                # (ii-b) r3 adversary A1: the walk again, now that the hold is open (the held file's ancestors cannot be renamed while it is held):
                # every component must be the one the first walk read and none a reparse point, so a junction swapped into the path during the
                # first walk (which a no-follow read of the last component alone cannot see) is refused
                $leafId = $null
                if ($null -eq $why) {
                    $w2 = Get-UtilSampleSmiWalk $p $parts $Deadline $CallLog
                    $why = $(if ($w2.why -ceq 'absent') { 'nvidia-smi-identity-mismatch' } else { $w2.why })
                    if ($null -eq $why) {
                        if ($w2.ids.Count -ne $w1.ids.Count) { $why = 'nvidia-smi-identity-mismatch' }
                        else { for ($k = 0; $k -lt $w2.ids.Count; $k++) { $a = $w1.ids[$k]; $b = $w2.ids[$k]; if ($a.VolumeSerialNumber -ne $b.VolumeSerialNumber -or $a.FileIndexHigh -ne $b.FileIndexHigh -or $a.FileIndexLow -ne $b.FileIndexLow) { $why = 'nvidia-smi-identity-mismatch'; break } } }
                        if ($null -eq $why) { $leafId = $w2.ids[$w2.ids.Count - 1] }
                    }
                }
                # (iii) the hold's identity is the walked leaf's
                if ($null -eq $why) {
                    if (-not (Test-UtilSampleProbeLeft $Deadline $CallLog 'fileid <hold>')) { $why = 'pre-launch-deadline' }
                    else {
                        $hid = Get-AttrCudaFileId -Stream $hold
                        if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $why = 'pre-launch-deadline' }
                        elseif ($hid.VolumeSerialNumber -ne $leafId.VolumeSerialNumber -or $hid.FileIndexHigh -ne $leafId.FileIndexHigh -or $hid.FileIndexLow -ne $leafId.FileIndexLow) { $why = 'nvidia-smi-identity-mismatch' }
                        else { $o.path = $p; $o.hold = $hold; $o.id = $hid; $o.reason = $null; $hold = $null; return $o }
                    }
                }
            } catch { $why = Get-UtilSampleLateWhy $Deadline 'nvidia-smi-open-failed' }
            finally { if ($null -ne $hold) { try { $hold.Dispose() } catch { } } }
            if ($why -ceq 'pre-launch-deadline') { $o.reason = $why; return $o }
            if ($why -cne 'absent' -and $null -eq $first) { $first = $why }
        }
        if ($null -ne $first) { $o.reason = $first }
    } catch { if ($null -eq $o.hold) { $o.reason = 'nvidia-smi-open-failed' } }
    $o
}

# The production image-identity read for Start-UtilSampleGpu: the file identity (Get-AttrCudaFileId) of the started process's main module, read
# through Process.MainModule (the job template defines no native type); the loader may not have mapped it yet, so it is read again for up to about
# 2 s. $null when it cannot be read (the process ended first, or the read is refused): the caller then kills that pid (nvidia-smi-image-unverified).
# r3 (sol S2): the retry consults the one pre-launch $Deadline: no attempt is issued with under 1000 ms of it left ($null; the caller reads that as
# cut by the deadline).
# r3 adversary A2: the deadline is read again after each step of an attempt (the module read, the identity read, the exit read), so no further
# read or sleep begins once under 1000 ms are left.
function Get-UtilSampleImageId($Proc, $Deadline = $null) {
    $short = { $null -ne $Deadline -and (Get-UtilSampleTimeLeftMs $Deadline) -lt 1000 }
    for ($i = 0; $i -lt 40; $i++) {
        if (& $short) { return $null }
        $f = $null
        try { $Proc.Refresh(); $f = [string]$Proc.MainModule.FileName } catch { }
        if (& $short) { return $null }
        if (-not [string]::IsNullOrEmpty($f)) { try { return (Get-AttrCudaFileId -Path $f) } catch { } }
        if (& $short) { return $null }
        try { if ($Proc.HasExited) { return $null } } catch { return $null }
        if (& $short) { return $null }
        Start-Sleep -Milliseconds 50
    }
    $null
}

# The dGPU's power state from the PnP record (DEVPKEY_Device_PowerData bytes 4-7: 1 = D0 .. 4 = D3), which sends the device no I/O and does not
# wake it (project memory bachelor-dgpu-nvidia-smi-wake-trap-20261011). Wait-VenueQuiet.ps1 reads it the same way; the reason tokens are its own.
# BENCH-GPU-CLOCKS-FLUSH-1: read through CIM (Win32_PnPEntity, then its GetDeviceProperties method: the provider the PnP cmdlets wrap) so that each
# call carries -OperationTimeoutSec, the whole seconds left of the one pre-launch $Deadline (at least 1: none is issued with under 1000 ms left). A
# call that fails with under 1000 ms left (its timeout or the deadline cut it), or that answers after the deadline, is pre-launch-deadline, never a
# D-state; an answer that comes back before the deadline is read (opus key3 r2: the comment and the code now say the same). The filter's doubled
# backslash is WQL's string escape for one backslash (r3, sol S3: executed against real WMI, where the single-backslash form is an invalid query).
function Get-UtilSampleDgpuState($Deadline = $null, $CallLog = $null) {
    try {
        if ($null -eq $Deadline) { $Deadline = New-UtilSampleDeadline 15000 }
        $late = @{ state = $null; reason = 'pre-launch-deadline' }
        if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { return $late }
        $d = $null
        if ($null -ne $CallLog) { [void]$CallLog.Add('cim-instance Win32_PnPEntity') }
        # r3 adversary A3: the timeout comes from a read taken right before the call, never an earlier one
        $left = Get-UtilSampleTimeLeftMs $Deadline
        if ($left -lt 1000) { return $late }
        try { $d = @(Get-CimInstance -ClassName Win32_PnPEntity -Filter "PNPClass = 'Display' AND DeviceID LIKE 'PCI\\VEN[_]10DE%' AND Present = TRUE" -OperationTimeoutSec ([int][math]::Floor($left / 1000)) -ErrorAction Stop) }
        catch { if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { return $late }; throw }
        if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { return $late }
        $d = @($d | Where-Object { [string]$_.DeviceID -like 'PCI\VEN_10DE*' })
        if ($d.Count -eq 0) { return @{ state = 'absent'; reason = 'no-dgpu' } }
        if ($d.Count -gt 1) { return @{ state = $null; reason = 'multi-dgpu-ambiguous' } }
        if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { return $late }
        $pr = $null
        if ($null -ne $CallLog) { [void]$CallLog.Add('cim-method GetDeviceProperties') }
        $left = Get-UtilSampleTimeLeftMs $Deadline
        if ($left -lt 1000) { return $late }
        try { $pr = Invoke-CimMethod -InputObject $d[0] -MethodName GetDeviceProperties -Arguments @{ devicePropertyKeys = [string[]]@('DEVPKEY_Device_PowerData') } -OperationTimeoutSec ([int][math]::Floor($left / 1000)) -ErrorAction Stop }
        catch { if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { return $late }; throw }
        if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { return $late }
        $data = [byte[]]@(@($pr.deviceProperties | Where-Object { [string]$_.KeyName -ceq 'DEVPKEY_Device_PowerData' } | Select-Object -First 1).Data)
        $raw = $null
        if ($data.Count -ge 8) { $raw = [BitConverter]::ToInt32($data, 4) }
        if ($null -ne $raw -and $raw -ge 1 -and $raw -le 4) { return @{ state = "D$($raw - 1)"; reason = $null } }
        return @{ state = $null; reason = 'unspecified-power-state' }
    } catch { return @{ state = $null; reason = 'pnp-read-failed' } }
}

# WAKE RULE: a cuda leg always starts nvidia-smi (and says it can wake the dGPU before the app does); any other leg reads the D-state first ($DState)
# and starts it only in D0, else skipped_wake_risk with the state's reason and no process. Status running | skipped_wake_risk | unavailable.
# BENCH-GPU-CLOCKS-FLUSH-1: $Smi is Open-UtilSampleNvidiaSmi's record. Its hold is copied into this record first (smiHold), so the Stop-UtilSampleAll
# call that releases gpu-util.csv's hold releases it too, once nvidia-smi has stopped or was never started. $Deadline is the one pre-launch deadline:
# the D-state read, the CSV creation and Process.Start each need 1000 ms of it left, and one that answers after it is refused (a started pid is
# killed). The held path is launched as checked, with no second look at the name; then the image the process mapped must be the held file
# ($ImageId, a test seam whose production default is Get-UtilSampleImageId): a different file, or one that cannot be read, kills that pid only.
# r3 (sol S2): the image read is a probe of the same deadline (none with under 1000 ms left; an answer after it is refused), and so is the launch:
# a Process.Start that throws after the deadline is pre-launch-deadline. $Launch is a test seam ($null in production: Process.Start of the held
# path) and $CallLog is told each probe (dstate, create, hold, start, image) just before it is issued; nothing runs between the last check and the launch.
function Start-UtilSampleGpu([string]$Backend, $Smi, [string]$CsvPath, $DState, $Deadline = $null, $ImageId = $null, $Launch = $null, $CallLog = $null) {
    $r = [ordered]@{ status = 'unavailable'; reason = $null; why = $null; proc = $null; pid = $null; startTicks = $null; dState = $null; wakeDisclosure = $null; owned = $false; hold = $null; smiHold = $null; bytesAtKill = $null; killedAtStart = $false }
    try { if ($null -ne $Smi) { $r.smiHold = $Smi.hold } } catch { }
    try {
        if ($null -eq $Deadline) { $Deadline = New-UtilSampleDeadline 15000 }
        if ($null -eq $ImageId) { $ImageId = ${function:Get-UtilSampleImageId} }
        # adversary 9d648094 A5: the backend is compared lower-cased (a 'CUDA' leg is a cuda leg); A4: the PnP record is read on every backend, so
        # nvidia-smi only ever runs against exactly one NVIDIA adapter (and -i 0 binds its rows to that one).
        $be = ([string]$Backend).ToLowerInvariant()
        if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { $r.reason = 'pre-launch-deadline'; return $r }
        $ds = $null
        try { $ds = & $DState $Deadline $CallLog } catch { $ds = @{ state = $null; reason = (Get-UtilSampleLateWhy $Deadline 'pnp-read-failed') } }
        if ($null -eq $ds) { $ds = @{ state = $null; reason = 'pnp-read-failed' } }
        $r.dState = $ds.state
        if ($ds.reason -ceq 'pre-launch-deadline' -or (Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $r.reason = 'pre-launch-deadline'; return $r }
        if ($ds.state -ceq 'absent') { $r.reason = 'no-dgpu'; return $r }
        if ($be -ceq 'cuda') {
            if ($ds.reason -ceq 'multi-dgpu-ambiguous' -or $ds.reason -ceq 'pnp-read-failed') { $r.reason = [string]$ds.reason; return $r }
            $r.wakeDisclosure = 'cuda leg: nvidia-smi starts just before the app and can wake the dGPU before the app does'
        } else {
            if ($ds.state -cne 'D0') {
                $r.status = 'skipped_wake_risk'
                if ($ds.reason) { $r.reason = [string]$ds.reason } elseif ($ds.state) { $r.reason = "dgpu-$($ds.state)" } else { $r.reason = 'unspecified-power-state' }
                return $r
            }
            $r.wakeDisclosure = 'non-cuda leg: the dGPU read D0 before nvidia-smi started; its 250 ms polling can keep the dGPU awake for the run'
        }
        # BENCH-GPU-CLOCKS-FLUSH-1: only a held nvidia-smi.exe is started (the resolver's refusal is the reason otherwise)
        if ($null -eq $Smi -or $null -eq $Smi.hold -or [string]::IsNullOrEmpty([string]$Smi.path)) { $r.reason = $(if ($null -ne $Smi -and $Smi.reason) { [string]$Smi.reason } else { 'nvidia-smi-missing' }); return $r }
        # sol r4 B3: nvidia-smi -f truncates its file, so the job creates it first (New-UtilSampleOwnedFile): a name that is already there is
        # unavailable(gpu-util-occupied) with no process and its bytes untouched; the name stays held until nvidia-smi is stopped.
        $own = New-UtilSampleOwnedFile $CsvPath $Deadline $CallLog
        if ($null -eq $own.hold) { if ($own.reason -ceq 'pre-launch-deadline') { $r.reason = $own.reason } else { $r.reason = "gpu-util-$($own.reason)" }; $r.why = $own.why; return $r }
        $r.hold = $own.hold; $r.owned = $true
        $psi =[Diagnostics.ProcessStartInfo]::new([string]$Smi.path, ('--query-gpu=timestamp,utilization.gpu,utilization.memory,clocks.sm,pstate,power.draw --format=csv,noheader,nounits -i 0 -lms 250 -f "' + $CsvPath + '"'))
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        if (-not (Test-UtilSampleProbeLeft $Deadline $CallLog "start $([string]$Smi.path)")) { $r.reason = 'pre-launch-deadline'; return $r }
        $p = $(if ($null -ne $Launch) { & $Launch $psi } else { [Diagnostics.Process]::Start($psi) })
        $r.proc = $p; $r.pid = $p.Id
        $usBad = $null
        # r3 adversary A2: nothing else is read off the process (its start time, its image) once under 1000 ms are left
        if ((Get-UtilSampleTimeLeftMs $Deadline) -lt 1000) { $usBad = 'pre-launch-deadline' }
        else { try { $r.startTicks = $p.StartTime.ToUniversalTime().Ticks } catch { } }
        if ($null -eq $usBad -and -not (Test-UtilSampleProbeLeft $Deadline $CallLog "image $($p.Id)")) { $usBad = 'pre-launch-deadline' }
        if ($null -eq $usBad) {
            $usImg = $null
            try { $usImg = & $ImageId $p $Deadline } catch { $usImg = $null }
            if ((Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $usBad = 'pre-launch-deadline' }
            elseif ($null -eq $usImg) { $usBad = Get-UtilSampleLateWhy $Deadline 'nvidia-smi-image-unverified' }
            elseif ($usImg.VolumeSerialNumber -ne $Smi.id.VolumeSerialNumber -or $usImg.FileIndexHigh -ne $Smi.id.FileIndexHigh -or $usImg.FileIndexLow -ne $Smi.id.FileIndexLow) { $usBad = 'nvidia-smi-image-mismatch' }
        }
        if ($null -ne $usBad) {
            # that pid only (Process.Kill without the tree), retried once; the process stays in the record so the stop proves it ended before the holds go
            # r3 adversary A6: this is that sampler's first kill, so gpu-util.csv's length is read just before it (bytesAtKill; Stop-UtilSampleAll
            # carries it as bytesAtStop and reads bytesAfterExit once it observes the exit)
            # r4 adversary A6: killedAtStart marks that this kill's pre-kill read was taken, so an unknown one ($null: the read threw) stays unknown
            # through every later stop, never replaced by a later read labelled bytesAtStop
            $r.reason = $usBad; $r.killedAtStart = $true
            try { if ($null -ne $r.hold -and -not $p.HasExited) { $r.bytesAtKill = [int64]$r.hold.get_Length() } } catch { }
            try { if (-not $p.HasExited) { $p.Kill() } } catch { try { $p.Kill() } catch { $r.why = 'kill-failed: ' + ([string]$_.Exception.Message -replace '\s+', ' ') } }
            try { [void]$p.WaitForExit(5000) } catch { }
            return $r
        }
        $r.status = 'running'
    } catch {
        $r.status = 'unavailable'; $r.reason = $(if ($null -ne $Deadline) { Get-UtilSampleLateWhy $Deadline 'nvidia-smi-failed' } else { 'nvidia-smi-failed' }); $r.why = ([string]$_.Exception.Message -replace '\s+', ' ')
        # a process that did start before the throw is ended (that pid only), its length read first; the stop still proves it before the holds go
        if ($null -ne $r.proc) { $r.killedAtStart = $true }
        try { if ($null -ne $r.proc -and $null -ne $r.hold -and -not $r.proc.HasExited) { $r.bytesAtKill = [int64]$r.hold.get_Length() } } catch { }
        try { if ($null -ne $r.proc -and -not $r.proc.HasExited) { $r.proc.Kill() } } catch { }
    }
    $r
}

# adversary 01d6ad51 A3: a sampler CSV the job owns from creation to the writer's stop. CreateNew (a name already there is 'occupied', its bytes
# untouched), then a read handle that shares read/write but NOT delete is opened before the create handle closes, so the name cannot be deleted,
# renamed or replaced (a hard link swapped in) while the writer runs; the writer opens this same empty file. hold = that handle ($null on refusal).
# BENCH-GPU-CLOCKS-FLUSH-1: $Deadline (the GPU side's pre-launch deadline, optional): under 1000 ms left creates nothing, and a create that answers
# after it gives its hold back; both are reason pre-launch-deadline. r3 (sol S2): each of its three probes (the CreateNew, the hold's open, and the
# existence read that tells occupied from create-failed) needs 1000 ms left, and a failure that comes back with under 1000 ms left is
# pre-launch-deadline, never its own cause. $CallLog (a test seam) is told each probe just before it is issued.
function New-UtilSampleOwnedFile([string]$Path, $Deadline = $null, $CallLog = $null) {
    $o = [ordered]@{ hold = $null; reason = $null; why = $null }
    $short = { $null -ne $Deadline -and (Get-UtilSampleTimeLeftMs $Deadline) -lt 1000 }
    if (& $short) { $o.reason = 'pre-launch-deadline'; return $o }
    $c = $null
    # r3 adversary A3: each probe's guard reads the time again after the probe is logged (Test-UtilSampleProbeLeft), right before it is issued
    $go = { param($What) $null -eq $Deadline -or (Test-UtilSampleProbeLeft $Deadline $CallLog $What) }
    try {
        if (-not (& $go "create $Path")) { $o.reason = 'pre-launch-deadline'; return $o }
        $c = [IO.File]::Open($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)
        if (-not (& $go "hold $Path")) { $o.reason = 'pre-launch-deadline' }
        else { $o.hold = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite) }
        if ($null -ne $Deadline -and $null -ne $o.hold -and (Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $o.hold.Dispose(); $o.hold = $null; $o.reason = 'pre-launch-deadline' }
    } catch {
        $o.why = ([string]$_.Exception.Message -replace '\s+', ' ')
        if (& $short) { $o.reason = 'pre-launch-deadline' }
        elseif ($null -ne $c) { $o.reason = 'create-failed' }
        elseif (-not (& $go "exists $Path")) { $o.reason = 'pre-launch-deadline' }
        else {
            $ex = Test-Path -LiteralPath $Path
            if ($null -ne $Deadline -and (Get-UtilSampleTimeLeftMs $Deadline) -le 0) { $o.reason = 'pre-launch-deadline' } elseif ($ex) { $o.reason = 'occupied' } else { $o.reason = 'create-failed' }
        }
    } finally {
        if ($null -ne $c) {
            # r4 adversary A4: a refusal after this CreateNew (the hold refused, failed or answered after the deadline) removes the empty file it
            # made, so it never leaves a gpu-util.csv behind and a retry on the name is not 'occupied'. Only the file this create made: its identity
            # is read through the create handle (which shares no write or delete, so nothing else can have changed it), and the delete goes through
            # Remove-AttrCudaFileById, which removes the name only if it is still that exact object (never a pathname delete)
            $cid = $null
            if ($null -eq $o.hold) { try { $cid = Get-AttrCudaFileId -Stream $c } catch { } }
            $c.Dispose()
            if ($null -ne $cid) {
                $rm = 'LEFT_UNAVAILABLE'
                try { $rm = [string](Remove-AttrCudaFileById -Path $Path -FileId $cid) } catch { }
                if ($rm -cne 'DELETED') { $o.why = (([string]$o.why + " residue-kept: $rm").Trim()) }
            }
        }
    }
    $o
}

# The CPU sampler child: a bounded pwsh (-EncodedCommand; Invoke-UtilSampleCpuLoop), BelowNormal, on $Affinity when non-zero. Status running | unavailable.
function Start-UtilSampleCpu([string]$PwshPath, [string]$Encoded, [string]$CsvPath, [string]$StopFile, [string]$AppName, [int64]$Affinity, [int64]$DeadlineMs, [int]$GpuPid, [int64]$GpuStartTicks, [string]$AppPath = '', [string]$GpuCsvPath = '') {
    $r = [ordered]@{ status = 'unavailable'; reason = $null; why = $null; proc = $null; pid = $null; affinityObserved = $null; priorityObserved = $null }
    try {
        if ([string]::IsNullOrEmpty($PwshPath) -or -not (Test-Path -LiteralPath $PwshPath -PathType Leaf)) { $r.reason = 'cpu-sampler-start-failed'; $r.why = 'pwsh not found'; return $r }
        # sol r4 B3 sibling: an occupied CSV name is a typed refusal before any child starts (the child's own CreateNew refuses one that appears later)
        if (Test-Path -LiteralPath $CsvPath) { $r.reason = 'cpu-util-occupied'; return $r }
        $psi = [Diagnostics.ProcessStartInfo]::new($PwshPath, "-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $Encoded")
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.Environment['MLV_US_CSV'] = $CsvPath
        $psi.Environment['MLV_US_STOP'] = $StopFile
        $psi.Environment['MLV_US_APP'] = $AppName
        $psi.Environment['MLV_US_APP_PATH'] = $AppPath
        $psi.Environment['MLV_US_DEADLINE_MS'] = [string]$DeadlineMs
        $psi.Environment['MLV_US_PARENT'] = [string]$PID
        $pst = [int64]0
        try { $pst = [int64]([Diagnostics.Process]::GetCurrentProcess().StartTime.ToUniversalTime().Ticks) } catch { }
        $psi.Environment['MLV_US_PARENT_START'] = [string]$pst
        $psi.Environment['MLV_US_GPU_PID'] = [string]$GpuPid
        $psi.Environment['MLV_US_GPU_START'] = [string]$GpuStartTicks
        # r4 adversary A3: the GPU CSV whose length the child reads before a deadline kill of nvidia-smi
        $psi.Environment['MLV_US_GPU_CSV'] = $GpuCsvPath
        $p = [Diagnostics.Process]::Start($psi)
        $r.proc = $p; $r.pid = $p.Id; $r.status = 'running'
        try {
            $p.PriorityClass = [Diagnostics.ProcessPriorityClass]::BelowNormal
            if ($Affinity -ne 0) { $p.ProcessorAffinity = [IntPtr]$Affinity }
            $p.Refresh()
            $r.affinityObserved = '0x{0:X}' -f [int64]$p.ProcessorAffinity
            $r.priorityObserved = [string]$p.PriorityClass
        } catch { $r.why = 'priority-or-affinity: ' + ([string]$_.Exception.Message -replace '\s+', ' ') }
    } catch { $r.status = 'unavailable'; $r.reason = 'cpu-sampler-start-failed'; $r.why = ([string]$_.Exception.Message -replace '\s+', ' ') }
    $r
}

# One wall-clock read for the CPU child: UtcNow twice around one monotonic read, so a preemption between the reads widens the bracket instead of
# moving the stamp (the bracket's midpoint is returned). $Ck holds the previous read; maxStep grows by how far wall time moved against monotonic
# time since it, beyond both brackets' half-widths (ms). $UtcTicks returns DateTime ticks (the child passes UtcNow; a test passes a stepped clock).
# adversary 01d6ad51 A1: a bracket wider than 2 ms is read again (up to three times), and the bracket half-widths are ADDED to the step (an upper
# bound), never subtracted: a step that lands inside a bracket widens it and so is counted, it cannot hide there.
# sol r8 key B1 (adversary f63d8a08 A1): a slew under the limit per poll accumulates, so every read's signed offset from the session's FIRST read counts
# too (an offset the clock already had by then is no drift). Dot B4: maxStep also takes the SPREAD of those offsets across the session, half-widths included
# (sHi - sLo, never reset per row), so any two accepted reads differ by at most the witness's limit, whichever side of the first read they fall on.
function Read-UtilSampleClock($Ck, $Watch, $UtcTicks) {
    for ($try = 0; $try -lt 3; $try++) {
        $u1 = [int64](& $UtcTicks); $m = $Watch.Elapsed.TotalMilliseconds; $u2 = [int64](& $UtcTicks)
        if ($u2 -ge $u1 -and $u2 - $u1 -le 20000) { break }
    }
    $u = $u1 + [int64](($u2 - $u1) / 2); $e = [math]::Abs($u2 - $u1) / 2e4
    if ($null -ne $Ck.u) {
        $step = [math]::Abs((($u - $Ck.u) / 1e4) - ($m - $Ck.m)) + $e + $Ck.e
        if ($step -gt $Ck.maxStep) { $Ck.maxStep = $step }
        $s = (($u - $Ck.u0) / 1e4) - ($m - $Ck.m0)
        if ($s + $e -gt $Ck.sHi) { $Ck.sHi = $s + $e }
        if ($s - $e -lt $Ck.sLo) { $Ck.sLo = $s - $e }
    } else { $Ck.u0 = $u; $Ck.m0 = $m; $Ck.sHi = $e; $Ck.sLo = -$e }
    if ($Ck.sHi - $Ck.sLo -gt $Ck.maxStep) { $Ck.maxStep = $Ck.sHi - $Ck.sLo }
    $Ck.u = $u; $Ck.m = $m; $Ck.e = $e
    [DateTime]::new($u, [DateTimeKind]::Utc)
}

# The child's loop: one row every $IntervalMs (utc,cpuTotalPct,appPid,appCpuCores,fromUtc,clockStepMs) into a file it creates (CreateNew). cpuTotalPct
# is $ReadTotal (\Processor(_Total)\% Processor Time in the child; a throw is an empty field); appCpuCores is the TotalProcessorTime delta over the
# monotonic delta, summed over the processes named $AppName seen in both samples, bound by pid and start time (appPid lists them).
# sol r4 B1: the row's interval is stated, never inferred from when a row was written: fromUtc is the clock read taken just BEFORE the previous
# row's counter read and snapshot (a lower bound of where this interval starts) and utc the read taken just AFTER this row's snapshot (an upper
# bound of where it ends), so a delayed write cannot move an interval boundary. sol r4 B2: the clock is read on every poll (about 50 ms) and
# clockStepMs is the largest wall-against-monotonic step seen since the previous row, or the spread of the session's offsets so far if larger (the
# summaries' clock witness).
# It ends on the stop file, its monotonic deadline, or its parent's exit; on the last two it also ends the job's nvidia-smi, that pid only and
# only while its start time matches. adversary 9d648094 A10: the parent is bound by pid AND start time ($ParentStartTicks, 0 = pid only).
# The app's processes for one CPU row: "pid,startTicks" -> @(pid, cumulative CPU seconds). adversary 01d6ad51 A5: with $AppPath only a process
# whose executable path is $AppPath counts (an unreadable path does not); A4: a process whose CPU time or start time cannot be read is left out.
# adversary 793d5dee A1: the CPU times are read in one tight pass AFTER the processes are enumerated and bound (Get-Process and the path / start-time
# reads take tens of ms on a busy host), and with $Watch and $Bracket that pass is bracketed by two monotonic reads ($Bracket.a / .b), so the loop
# dates the snapshot by when it READ the CPU times, never by when it returned (a stall after the reads is not part of the interval they measured).
# sol r6 key B1 (adversary 25d5c970 A1): a Process from Get-Process holds no handle, so each read reopens by pid and a pid reused between the
# selection and the CPU read would put another process's CPU time under the original "pid,startTicks" key (a false delta).
# adversary c0d9d471 A1: Process.StartTime is cached on its first read, so reading it again cannot see a reuse. The process handle is therefore
# opened FIRST (.Handle; a process whose handle cannot be opened is left out) and held until the snapshot ends: Windows does not reuse a pid while
# a handle to its process is open, and the start time, the path and the CPU time are all read after it, so all three are that one process. The
# start time is still compared after the CPU read (a mismatch drops the sample) for an object that does not cache it; every Process is disposed.
function Get-UtilSampleAppSnapshot($Procs, [string]$AppPath, $Watch = $null, $Bracket = $null) {
    $o = @{}
    $sel = [Collections.Generic.List[object]]::new()
    $read = [Collections.Generic.List[object]]::new()
    try {
        foreach ($q in @($Procs)) {
            try {
                [void]$q.Handle
                $st = $q.StartTime
                if ($null -eq $st) { continue }
                if ($AppPath -and -not [string]::Equals([string]$q.Path, $AppPath, [StringComparison]::OrdinalIgnoreCase)) { continue }
                $sel.Add(@($q, $st.ToUniversalTime().Ticks))
            } catch { }
        }
        if ($null -ne $Watch -and $null -ne $Bracket) { $Bracket['a'] = $Watch.Elapsed.TotalMilliseconds }
        foreach ($e in $sel) {
            try {
                $cs = $e[0].TotalProcessorTime.TotalSeconds
                if ($null -eq $cs) { continue }
                $read.Add(@($e[0], $e[1], [double]$cs))
            } catch { }
        }
        if ($null -ne $Watch -and $null -ne $Bracket) { $Bracket['b'] = $Watch.Elapsed.TotalMilliseconds }
        foreach ($e in $read) {
            try {
                $st2 = $e[0].StartTime
                if ($null -eq $st2 -or $st2.ToUniversalTime().Ticks -ne $e[1]) { continue }
                $o["$($e[0].Id),$($e[1])"] = @($e[0].Id, $e[2])
            } catch { }
        }
    } finally { foreach ($q in @($Procs)) { try { $q.Dispose() } catch { } } }
    $o
}

# adversary 01d6ad51: A3 the child creates its CSV with CreateNew and a name already there ends it at once (a throw, exit 1: a method exception
# alone would leave the loop running on a $null handle), so the job, which publishes only a file whose child was still running at the stop
# (Test-UtilSampleCpuOwned), never publishes another writer's bytes; A4 / A5 Get-UtilSampleAppSnapshot ($AppPath = the job's own exe).
# intervalMs (A2) is the monotonic span between the row's two snapshots, the duration weight of appCpuCores.
# adversary f685c478 A1: cpuTotalPct is what the counter measured between ITS two reads, which a stall between the counter read and the snapshot
# separates from the snapshots' span, so counterMs (the monotonic span from the previous row's counter read to this row's) is its weight. Each counter
# read is bracketed by two monotonic reads; a bracket wider than 50 ms, a failed read, or a previous read that failed or was unbracketed leaves
# counterMs empty, and the summary refuses a window holding a cpuTotalPct without one (cpu-counter-interval-unbound). res.created is set only once
# CreateNew succeeded (A2: the child's exit 0 is its positive ownership signal). $SnapSeam: a test seam for the app snapshot ($null = Get-Process).
function Invoke-UtilSampleCpuLoop([string]$CsvPath, [string]$StopFile, [string]$AppName, [int]$IntervalMs, [int64]$DeadlineMs, $ReadTotal, [int]$ParentPid, [int64]$ParentStartTicks, [int]$GpuPid, [int64]$GpuStartTicks, $UtcTicks = $null, [string]$AppPath = '', $SnapSeam = $null, [string]$GpuCsvPath = '') {
    $res = [ordered]@{ endedBy = $null; rows = 0; counterErrors = 0; gpuKilled = $false; created = $false; written = $false }
    if ($null -eq $UtcTicks) { $UtcTicks = { [DateTime]::UtcNow.Ticks } }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $u8 = [Text.UTF8Encoding]::new($false)
    try {
        $uf = [IO.File]::Open($CsvPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)
    } catch { throw ('cpu-util-occupied: ' + ([string]$_.Exception.Message -replace '\s+', ' ')) }
    $res.created = $true
    # sol r6 key B2 (adversary 25d5c970 A2): the deadline / parent-gone cleanup must never kill a process that reused nvidia-smi's pid. One handle
    # is opened at the start and held to the kill: Windows does not reuse a pid while a handle to its process is open, and the start time, the
    # exit check and Kill all go through that handle, so the identity checked once is the process killed (a mismatch holds nothing, kills nothing).
    $gHeld = $null; $wrote = $false
    if ($GpuPid -gt 0 -and $GpuStartTicks -ne 0) {
        try {
            $g0 = Get-Process -Id $GpuPid -ErrorAction Stop
            [void]$g0.Handle
            if ($g0.StartTime.ToUniversalTime().Ticks -eq $GpuStartTicks) { $gHeld = $g0 } else { $g0.Dispose() }
        } catch { }
    }
    try {
        $ub = $u8.GetBytes("utc,cpuTotalPct,appPid,appCpuCores,fromUtc,clockStepMs,intervalMs,counterMs`n")
        $uf.Write($ub, 0, $ub.Length); $uf.Flush()
        # adversary 793d5dee A1: a snapshot is dated by the bracket around its CPU-time reads ($br.a / .b, filled by Get-UtilSampleAppSnapshot; a
        # seam that fills none is bracketed by the whole call); intervalMs is the span between two such dates, and a bracket wider than 50 ms (or a
        # previous one) leaves intervalMs empty: the summary refuses a window holding an appCpuCores without one (cpu-app-interval-unbound)
        $snap = $SnapSeam
        if ($null -eq $snap) { $snap = { param($br, $sw) Get-UtilSampleAppSnapshot @(Get-Process -Name $AppName -ErrorAction SilentlyContinue) $AppPath $sw $br } }
        $w = [Diagnostics.Stopwatch]::StartNew()
        $ck = @{ u = $null; m = 0.0; e = 0.0; maxStep = 0.0 }
        $from = Read-UtilSampleClock $ck $w $UtcTicks
        $prevCm = $null
        $cmA = $w.Elapsed.TotalMilliseconds
        try { [void](& $ReadTotal); $cmB = $w.Elapsed.TotalMilliseconds; if ($cmB - $cmA -le 50) { $prevCm = ($cmA + $cmB) / 2 } } catch { }
        $br = @{}; $sA = $w.Elapsed.TotalMilliseconds; $prev = & $snap $br $w; $prevMs = $w.Elapsed.TotalMilliseconds; $sB = $prevMs
        if ($br.ContainsKey('a') -and $br.ContainsKey('b')) { $sA = [double]$br['a']; $sB = [double]$br['b'] }
        $prevSm = $null; if ($sB - $sA -le 50) { $prevSm = ($sA + $sB) / 2 }
        $next = $prevMs + $IntervalMs
        while ($true) {
            [void](Read-UtilSampleClock $ck $w $UtcTicks)
            if (Test-Path -LiteralPath $StopFile) { $res.endedBy = 'stop-file'; break }
            if ($w.ElapsedMilliseconds -ge $DeadlineMs) { $res.endedBy = 'deadline'; break }
            if ($ParentPid -gt 0) {
                $pp = Get-Process -Id $ParentPid -ErrorAction SilentlyContinue
                $ppSame = $null -ne $pp
                if ($ppSame -and $ParentStartTicks -ne 0) { try { $ppSame = $pp.StartTime.ToUniversalTime().Ticks -eq $ParentStartTicks } catch { $ppSame = $false } }
                if (-not $ppSame) { $res.endedBy = 'parent-gone'; break }
            }
            if ($w.Elapsed.TotalMilliseconds -lt $next) { Start-Sleep -Milliseconds 50; continue }
            # adversary b544cdb8 A2: after a stall (a paused VM, a starved scheduler) the next tick is the next boundary AFTER now, never the overdue
            # one plus one interval, which would emit a burst of near-zero-width rows that the summary then weights as whole intervals.
            $next += $IntervalMs
            $lo = Read-UtilSampleClock $ck $w $UtcTicks
            $total = ''; $cm = $null; $counterMs = ''
            $cmA = $w.Elapsed.TotalMilliseconds
            try { $total = ([double](& $ReadTotal)).ToString('0.###', $inv); $cmB = $w.Elapsed.TotalMilliseconds; if ($cmB - $cmA -le 50) { $cm = ($cmA + $cmB) / 2 } } catch { $res.counterErrors++ }
            if ($null -ne $cm -and $null -ne $prevCm) { $counterMs = ($cm - $prevCm).ToString('0.###', $inv) }
            $prevCm = $cm
            $br = @{}; $sA = $w.Elapsed.TotalMilliseconds; $cur = & $snap $br $w; $nowMs = $w.Elapsed.TotalMilliseconds; $sB = $nowMs
            if ($br.ContainsKey('a') -and $br.ContainsKey('b')) { $sA = [double]$br['a']; $sB = [double]$br['b'] }
            $sm = $null; if ($sB - $sA -le 50) { $sm = ($sA + $sB) / 2 }
            $hi = Read-UtilSampleClock $ck $w $UtcTicks
            if ($next -le $nowMs) { $next = $nowMs + $IntervalMs }
            $sec = 0.0; $both = 0
            foreach ($k in @($cur.Keys)) { if ($prev.ContainsKey($k)) { $sec += [math]::Max(0.0, $cur[$k][1] - $prev[$k][1]); $both++ } }
            $pids = (@($cur.Values | ForEach-Object { [int]$_[0] } | Sort-Object) -join ';')
            $dt = ($nowMs - $prevMs) / 1000.0; $ivMs = ''
            if ($null -ne $sm -and $null -ne $prevSm) { $dt = ($sm - $prevSm) / 1000.0; $ivMs = ($sm - $prevSm).ToString('0.###', $inv) }
            $prevSm = $sm
            $cores = ''
            if ($both -gt 0 -and $dt -gt 0) { $cores = ($sec / $dt).ToString('0.####', $inv) }
            # adversary f8fbeab3 A3: clockStepMs rounds UP, so 25.0004 ms is never written as the 25 the witness passes (the tail row below alike)
            $ub = $u8.GetBytes("$($hi.ToString('o', $inv)),$total,$pids,$cores,$($from.ToString('o', $inv)),$(([math]::Ceiling([double]$ck.maxStep * 1000) / 1000).ToString('0.###', $inv)),$ivMs,$counterMs`n")
            $uf.Write($ub, 0, $ub.Length); $uf.Flush()
            $res.rows++
            $prev = $cur; $prevMs = $nowMs; $from = $lo; $ck.maxStep = 0.0
        }
        # adversary 88e10edc A1: a clock step observed after the last row (a poll before the stop file, the deadline or the parent check ended the
        # loop) must not be dropped with the loop: when it is past the witness limit (25 ms) one tail row carries it, with no values, so the
        # witness refuses the window instead of finding every written row steady.
        $tl = Read-UtilSampleClock $ck $w $UtcTicks
        if ([double]$ck.maxStep -gt 25) {
            $ub = $u8.GetBytes("$($tl.ToString('o', $inv)),,,,$($from.ToString('o', $inv)),$(([math]::Ceiling([double]$ck.maxStep * 1000) / 1000).ToString('0.###', $inv)),,`n")
            $uf.Write($ub, 0, $ub.Length); $uf.Flush()
        }
        $wrote = $true
    } finally { try { $uf.Dispose() } catch { $wrote = $false } }
    # adversary fa1197b4 A1: a failed Write / Flush is a statement-terminating error, which leaves the try above but lets this function return, so
    # created alone is no ownership signal: written is set only once the last write and the close both succeeded (the child exits 0 on it alone)
    $res.written = $wrote
    if ($null -ne $gHeld) {
        # r4 adversary A3: gpu-util.csv's length is read just before this kill (through its own read handle; the job's hold shares read/write) and
        # written, with CreateNew, to <gpu csv>.killbytes, where the parent's Stop-UtilSampleAll reads it as that kill's bytesAtStop
        try { if ($res.endedBy -cne 'stop-file' -and -not $gHeld.HasExited) {
            if (-not [string]::IsNullOrEmpty($GpuCsvPath)) { try { $kf = [IO.File]::Open($GpuCsvPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite); try { $kb = $kf.get_Length() } finally { $kf.Dispose() }; $kw = [IO.File]::Open($GpuCsvPath + '.killbytes', [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None); try { $kx = $u8.GetBytes([string][int64]$kb); $kw.Write($kx, 0, $kx.Length) } finally { $kw.Dispose() } } catch { } }
            $gHeld.Kill(); $res.gpuKilled = $true } } catch { }
        try { $gHeld.Dispose() } catch { }
    }
    $res
}

# Ends one sampler process the job started, that pid only (Process.Kill without the tree): $Kill ends it at once (nvidia-smi never exits by itself),
# otherwise it gets $WaitMs to exit on its own (the stop file) before the kill. Bounded either way.
# adversary 9d648094: A7 exitedBeforeStop says the process had already ended when the stop came (a sampler that died early); A6 a Kill that throws
# is retried once; A9 $WaitMs is clamped to 0..60000.
function Stop-UtilSampleProcess($Proc, [int]$WaitMs, [bool]$Kill, $ExitedBefore = $null) {
    $s = [ordered]@{ stopped = $false; killed = $false; exitCode = $null; exitedBeforeStop = $false; why = $null; preStop = $null }
    if ($null -eq $Proc) { $s.why = 'not-started'; return $s }
    $WaitMs = [math]::Min(60000, [math]::Max(0, $WaitMs))
    try {
        # adversary e4bc0d80 B1: $ExitedBefore (the caller's HasExited read taken BEFORE it asked the process to stop) decides exitedBeforeStop when
        # given, so a child that exits on its own after seeing the stop file is a clean stop, not a sampler that died early
        # adversary fa1197b4 A3: preStop records that pre-stop observation, so a retry of an unsuccessful stop is judged by it (Stop-UtilSampleAll)
        $hx = [bool]$Proc.HasExited
        $s.preStop = $(if ($null -ne $ExitedBefore) { [bool]$ExitedBefore } else { $hx })
        if ($hx) { $s.exitedBeforeStop = $s.preStop }
        else {
            if ($Kill -or -not $Proc.WaitForExit($WaitMs)) {
                try { $Proc.Kill() } catch { $s.why = 'kill-retried: ' + ([string]$_.Exception.Message -replace '\s+', ' '); $Proc.Kill() }
                $s.killed = $true; [void]$Proc.WaitForExit($WaitMs)
            }
        }
        $s.stopped = $Proc.HasExited
        if ($s.stopped) { $s.exitCode = $Proc.ExitCode }
    } catch { $s.why = 'stop-failed: ' + ([string]$_.Exception.Message -replace '\s+', ' ') }
    $s
}

# adversary 9d648094 A6: true when both sides of a Stop-UtilSampleAll record are stopped or were never started; the job retries in its finally until it is.
function Test-UtilSampleStopped($Rec) {
    try {
        if ($null -eq $Rec) { return $false }
        foreach ($side in @($Rec.gpu, $Rec.cpu)) { if ($null -eq $side -or -not ($side.stopped -or $side.why -ceq 'not-started')) { return $false } }
        return $true
    } catch { return $false }
}

# Both samplers: nvidia-smi by its pid; the CPU child by its stop file ($WriteStop), then its pid if it outstays $WaitMs.
# adversary c0d9d471 A3: $Prev is the record of an earlier stop (the outer finally's retry passes it). A side that record already shows stopped is
# kept as it was, never stopped again: a CPU child that exited 0 on the first stop would otherwise read as exited before the retry's stop, which
# drops the ownership of a file it did create.
function Stop-UtilSampleAll($GpuStart, $CpuStart, $WriteStop, [int]$WaitMs, $Prev = $null, [string]$ChildKillBytesPath = '') {
    $r = [ordered]@{ gpu = $null; cpu = $null; stopFileWhy = $null }
    $pg = $null; $pc = $null
    try { if ($null -ne $Prev -and $null -ne $Prev.gpu -and $Prev.gpu.stopped) { $pg = $Prev.gpu } } catch { }
    try { if ($null -ne $Prev -and $null -ne $Prev.cpu -and $Prev.cpu.stopped) { $pc = $Prev.cpu; $r.stopFileWhy = $Prev.stopFileWhy } } catch { }
    # adversary fa1197b4 A3: a side the earlier stop did NOT end is stopped again, but judged by that earlier stop's pre-stop observation (preStop):
    # a process that ended between the two stops ended after the first request, which is not an early exit (a CPU child that exits 0 on the first
    # stop file still owns its CSV). An unknown earlier observation ($null) leaves the retry's own read, as before.
    $gpuExitedBefore = $null; $cpuExitedBefore = $null
    try { if ($null -eq $pg -and $null -ne $Prev -and $null -ne $Prev.gpu -and $Prev.gpu.Contains('preStop') -and $null -ne $Prev.gpu.preStop) { $gpuExitedBefore = [bool]$Prev.gpu.preStop } } catch { }
    try { if ($null -eq $pc -and $null -ne $Prev -and $null -ne $Prev.cpu -and $Prev.cpu.Contains('preStop') -and $null -ne $Prev.cpu.preStop) { $cpuExitedBefore = [bool]$Prev.cpu.preStop } } catch { }
    if ($null -ne $pg) { $r.gpu = $pg } else {
        # BENCH-GPU-CLOCKS-FLUSH-1 (measure, fail closed): gpu-util.csv's length through its own hold just before the kill and just after the exit, so
        # a summary can see rows nvidia-smi had not written when it was killed (the tail check in Get-UtilSampleGpuSummary refuses that window)
        # r3 (sol S4, fable A6): bytesAtStop is the FIRST stop's snapshot (a retry keeps the earlier record's, never re-reads it), and bytesAfterExit
        # is read only once this stop observed the exit (stopped); a stop that left nvidia-smi running records $null there, never a live length
        $usGpuProc = $(if ($null -ne $GpuStart) { $GpuStart.proc })
        # r3 adversary A4: the earlier stop's observation is kept even when it was unknown ($null); A6: a sampler Start-UtilSampleGpu already
        # killed carries the length read before that kill (bytesAtKill), and a process already ended before this stop has no pre-kill length
        $usBytesAtStop = $null; $usPrevAtStop = $false
        try { if ($null -ne $Prev -and $null -ne $Prev.gpu -and $Prev.gpu.Contains('bytesAtStop')) { $usBytesAtStop = $Prev.gpu.bytesAtStop; $usPrevAtStop = $true } } catch { }
        if (-not $usPrevAtStop) {
            # r4 adversary A6: a start that killed its process (killedAtStart) took the pre-kill read then; its value is kept even when unknown ($null)
            try { if ($null -ne $GpuStart -and (($GpuStart.Contains('killedAtStart') -and $GpuStart.killedAtStart) -or ($GpuStart.Contains('bytesAtKill') -and $null -ne $GpuStart.bytesAtKill))) { $usBytesAtStop = $GpuStart.bytesAtKill; $usPrevAtStop = $true } } catch { }
        }
        # r4 adversary A3: the CPU child kills nvidia-smi at its own deadline (a delayed parent); it reads gpu-util.csv's length just before that kill
        # and writes it to $ChildKillBytesPath (Invoke-UtilSampleCpuLoop), so a process that ended before this stop with no read of the job's own
        # has that pre-kill length here
        if (-not $usPrevAtStop -and -not [string]::IsNullOrEmpty($ChildKillBytesPath)) {
            try { if ($null -ne $usGpuProc -and $usGpuProc.HasExited -and (Test-Path -LiteralPath $ChildKillBytesPath -PathType Leaf)) { $usBytesAtStop = [int64]::Parse(([IO.File]::ReadAllText($ChildKillBytesPath)).Trim(), [Globalization.CultureInfo]::InvariantCulture); $usPrevAtStop = $true } } catch { }
        }
        if (-not $usPrevAtStop) { try { if ($null -ne $usGpuProc -and $null -ne $GpuStart.hold -and -not $usGpuProc.HasExited) { $usBytesAtStop = [int64]$GpuStart.hold.get_Length() } } catch { } }
        $r.gpu = Stop-UtilSampleProcess $usGpuProc $WaitMs $true $gpuExitedBefore
        $usBytesAfterExit = $null; try { if ($null -ne $usGpuProc -and $null -ne $GpuStart.hold -and $r.gpu.stopped) { $usBytesAfterExit = [int64]$GpuStart.hold.get_Length() } } catch { }
        # (a FileStream's Length is read through get_Length(): PowerShell turns a property getter's exception into $null, which [int64] makes 0)
        $r.gpu['bytesAtStop'] = $usBytesAtStop; $r.gpu['bytesAfterExit'] = $usBytesAfterExit
    }
    $cp = $(if ($null -ne $CpuStart) { $CpuStart.proc })
    if ($null -ne $pc) { $cp = $null }
    if ($null -ne $cp) {
        if ($null -eq $cpuExitedBefore) { try { $cpuExitedBefore = [bool]$cp.HasExited } catch { } }
        try { & $WriteStop } catch { $r.stopFileWhy = 'stop-file: ' + ([string]$_.Exception.Message -replace '\s+', ' ') }
    }
    if ($null -ne $pc) { $r.cpu = $pc } else { $r.cpu = Stop-UtilSampleProcess $cp $WaitMs $false $cpuExitedBefore }
    # adversary 01d6ad51 A3: gpu-util.csv's name is released only once nvidia-smi is stopped (or never started)
    try { if ($null -ne $GpuStart -and $null -ne $GpuStart.hold -and ($r.gpu.stopped -or $r.gpu.why -ceq 'not-started')) { $GpuStart.hold.Dispose() } } catch { }
    # BENCH-GPU-CLOCKS-FLUSH-1: and so is nvidia-smi.exe's (Open-UtilSampleNvidiaSmi's hold, kept in the start record as smiHold)
    try { if ($null -ne $GpuStart -and $null -ne $GpuStart.smiHold -and ($r.gpu.stopped -or $r.gpu.why -ceq 'not-started')) { $GpuStart.smiHold.Dispose() } } catch { }
    $r
}

# adversary 01d6ad51 A3: cpu-util.csv is the job's own only when its child was running when the job stopped it (a child whose CreateNew refused an
# occupied name exits at once, before any stop), so only then is it published.
# adversary f685c478 A2: "running when stopped" is not proof that THIS child created the file (a child stopped during pwsh startup can still refuse
# CreateNew and exit 1, leaving another writer's file). Ownership needs the child's positive signal: it exits 0 only after its CreateNew succeeded
# (res.created; a refusal throws, exit 1), so a non-zero or unknown exit code, a killed child, or one that ended before the stop owns nothing.
function Test-UtilSampleCpuOwned($Start, $StopRecord) {
    try {
        if ($null -eq $Start -or $Start.status -cne 'running' -or $null -eq $StopRecord -or $null -eq $StopRecord.cpu) { return $false }
        $c = $StopRecord.cpu
        return ([bool]$c.stopped -and -not $c.exitedBeforeStop -and -not $c.killed -and $null -ne $c.exitCode -and [int]$c.exitCode -eq 0)
    } catch { return $false }
}

# A sampler file's text, read shared (the writer may still hold it); $null when absent or unreadable.
function Read-UtilSampleText([string]$Path) {
    try {
        if (Test-Path -LiteralPath $Path -PathType Leaf) {
            $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
            try { return [IO.StreamReader]::new($fs, [Text.Encoding]::UTF8).ReadToEnd() } finally { $fs.Dispose() }
        }
    } catch { }
    $null
}

# A sampler CSV's lines, and whether its last line was cut off. An unterminated last line is kept only when $Complete accepts it: newline absence
# is not proof of a torn row, its content is (the Repair-PresentMonCsvTail rule). The file itself is never modified.
function Split-UtilSampleLines([string]$Text, $Complete) {
    $lines = [Collections.Generic.List[string]]::new(); $torn = $false
    if (-not [string]::IsNullOrEmpty($Text)) {
        $parts = $Text -split "`n"
        for ($i = 0; $i -lt $parts.Count; $i++) {
            $l = $parts[$i].TrimEnd("`r")
            if ($i -eq $parts.Count - 1) {
                if ($l.Length -eq 0) { break }
                if (-not (& $Complete $l)) { $torn = $true; break }
            }
            if ($l.Trim().Length -gt 0) { $lines.Add($l) }
        }
    }
    @{ lines = $lines; torn = $torn }
}

# One nvidia-smi row (timestamp, utilization.gpu, utilization.memory, clocks.sm, pstate, power.draw; csv,noheader,nounits). The timestamp is host-local
# wall time and becomes UTC through $Zone (an invalid local time is unparseable). '[N/A]' (any bracketed field) is not-supported: $null. $null when it is not a row.
function ConvertFrom-UtilSampleGpuRow([string]$Line, [TimeZoneInfo]$Zone) {
    $f = @($Line.Split(',') | ForEach-Object { $_.Trim() })
    if ($f.Count -ne 6) { return $null }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $local = [DateTime]::MinValue
    if (-not [DateTime]::TryParseExact($f[0], [string[]]@('yyyy/MM/dd HH:mm:ss.fff', 'yyyy/MM/dd HH:mm:ss'), $inv, [Globalization.DateTimeStyles]::None, [ref]$local)) { return $null }
    $utc = $null
    $local = [DateTime]::SpecifyKind($local, [DateTimeKind]::Unspecified)
    # adversary 9d648094 A3: a local time the zone repeats (the fall-back hour) has two UTC instants; it is unparseable, never guessed
    try { if ($Zone.IsAmbiguousTime($local)) { return $null } } catch { return $null }
    try { $utc = [TimeZoneInfo]::ConvertTimeToUtc($local, $Zone) } catch { return $null }
    $n = @{}
    foreach ($i in @(1, 2, 3, 5)) {
        $v = 0.0
        if ($f[$i] -match '^\[.*\]$') { $n[$i] = $null }
        elseif ([double]::TryParse($f[$i], [Globalization.NumberStyles]::Float, $inv, [ref]$v) -and -not [double]::IsNaN($v) -and -not [double]::IsInfinity($v)) { $n[$i] = $v }
        else { return $null }
    }
    $ps = $null
    if ($f[4] -cmatch '^P\d{1,2}$') { $ps = $f[4] } elseif ($f[4] -notmatch '^\[.*\]$') { return $null }
    [ordered]@{ stamp = $f[0]; utc = $utc; util = $n[1]; mem = $n[2]; sm = $n[3]; pstate = $ps; power = $n[5] }
}

# gpu-util.csv -> its rows. why: gpu-util-missing ($null text), nvidia-smi-no-rows, nvidia-smi-unparseable (no row parses), nvidia-smi-ambiguous (two
# rows share a timestamp: more than one GPU answered, and no row can be bound to the one checked).
function ConvertFrom-UtilSampleGpuCsv($Text, [TimeZoneInfo]$Zone) {
    $r = [ordered]@{ rows = [Collections.Generic.List[object]]::new(); lines = 0; unparseable = 0; tornTail = $false; why = $null }
    if ($null -eq $Text) { $r.why = 'gpu-util-missing'; return $r }
    $sp = Split-UtilSampleLines ([string]$Text) { param($l) $null -ne (ConvertFrom-UtilSampleGpuRow $l $Zone) }
    $r.tornTail = $sp.torn
    $seen = @{}
    foreach ($l in $sp.lines) {
        $r.lines++
        $row = ConvertFrom-UtilSampleGpuRow $l $Zone
        if ($null -eq $row) { $r.unparseable++; continue }
        if ($seen.ContainsKey($row.stamp)) { $r.why = 'nvidia-smi-ambiguous' }
        $seen[$row.stamp] = 1
        $r.rows.Add($row)
    }
    if (-not $r.why) { if ($r.lines -eq 0) { $r.why = 'nvidia-smi-no-rows' } elseif ($r.rows.Count -eq 0) { $r.why = 'nvidia-smi-unparseable' } }
    $r
}

# One cpu-util.csv row (utc,cpuTotalPct,appPid,appCpuCores,fromUtc,clockStepMs); empty numbers are $null. $null when it is not a row: fromUtc must
# be a UTC stamp at or before utc, and clockStepMs a finite number (sol r4 B1/B2: an interval without its stated start, or a row without its clock
# witness, is never a row).
# adversary 01d6ad51 A2: intervalMs (the monotonic span between the row's two snapshots, >= 0) is the row's duration weight; fromUtc..utc only
# bounds where that interval lies (it is wider when a read stalled), so it decides inclusion, never weight.
# adversary f685c478 A1: counterMs (empty, or the monotonic span between this row's counter read and the previous one, >= 0) is cpuTotalPct's weight.
function ConvertFrom-UtilSampleCpuRow([string]$Line) {
    $f = $Line.Split(',')
    if ($f.Count -ne 8) { return $null }
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $u = [DateTime]::MinValue; $fu = [DateTime]::MinValue; $step = 0.0; $iv = 0.0; $cmv = 0.0; $cm = $null
    if ($f[7].Length -gt 0) {
        if (-not [double]::TryParse($f[7], [Globalization.NumberStyles]::Float, $inv, [ref]$cmv) -or [double]::IsNaN($cmv) -or [double]::IsInfinity($cmv) -or $cmv -lt 0) { return $null }
        $cm = $cmv
    }
    if (-not [DateTime]::TryParse($f[0], $inv, [Globalization.DateTimeStyles]::RoundtripKind, [ref]$u) -or $u.Kind -ne [DateTimeKind]::Utc) { return $null }
    if (-not [DateTime]::TryParse($f[4], $inv, [Globalization.DateTimeStyles]::RoundtripKind, [ref]$fu) -or $fu.Kind -ne [DateTimeKind]::Utc -or $fu -gt $u) { return $null }
    if (-not [double]::TryParse($f[5], [Globalization.NumberStyles]::Float, $inv, [ref]$step) -or [double]::IsNaN($step) -or [double]::IsInfinity($step)) { return $null }
    # adversary 793d5dee A1: intervalMs is empty when a snapshot's CPU-time reads could not be dated (appCpuCores then has no bound interval)
    $ivn = $null
    if ($f[6].Length -gt 0) {
        if (-not [double]::TryParse($f[6], [Globalization.NumberStyles]::Float, $inv, [ref]$iv) -or [double]::IsNaN($iv) -or [double]::IsInfinity($iv) -or $iv -lt 0) { return $null }
        $ivn = $iv
    }
    if ($f[2].Length -gt 0 -and $f[2] -notmatch '^\d+(;\d+)*$') { return $null }
    $out = [ordered]@{ utc = $u; total = $null; pids = $f[2]; cores = $null; fromUtc = $fu; step = $step; intervalMs = $ivn; counterMs = $cm }
    foreach ($pair in @(@(1, 'total'), @(3, 'cores'))) {
        $s = $f[$pair[0]]; $v = 0.0
        if ($s.Length -eq 0) { continue }
        if ([double]::TryParse($s, [Globalization.NumberStyles]::Float, $inv, [ref]$v) -and -not [double]::IsNaN($v) -and -not [double]::IsInfinity($v)) { $out[$pair[1]] = $v } else { return $null }
    }
    $out
}

# cpu-util.csv -> its rows. why: cpu-util-missing ($null text), cpu-util-no-rows, cpu-util-unparseable (no header, or no row parses).
function ConvertFrom-UtilSampleCpuCsv($Text) {
    $r = [ordered]@{ rows = [Collections.Generic.List[object]]::new(); lines = 0; unparseable = 0; tornTail = $false; why = $null }
    if ($null -eq $Text) { $r.why = 'cpu-util-missing'; return $r }
    $sp = Split-UtilSampleLines ([string]$Text) { param($l) $null -ne (ConvertFrom-UtilSampleCpuRow $l) }
    $r.tornTail = $sp.torn
    $all = @($sp.lines)
    if ($all.Count -eq 0) { $r.why = 'cpu-util-no-rows'; return $r }
    if ($all[0] -cne 'utc,cpuTotalPct,appPid,appCpuCores,fromUtc,clockStepMs,intervalMs,counterMs') { $r.why = 'cpu-util-unparseable'; return $r }
    for ($i = 1; $i -lt $all.Count; $i++) {
        $r.lines++
        $row = ConvertFrom-UtilSampleCpuRow $all[$i]
        if ($null -eq $row) { $r.unparseable++ } else { $r.rows.Add($row) }
    }
    if ($r.rows.Count -eq 0) { if ($r.lines -eq 0) { $r.why = 'cpu-util-no-rows' } else { $r.why = 'cpu-util-unparseable' } }
    $r
}

# The measured Play window in UTC, from the app's own run log (adversary 9d648094 A1/A2: the display report's windowStartMs / windowEndMs are
# offsets on PresentMon's frame clock and span the app's whole capture, startup included, so they are not a Play window). The session is
# Get-CorePartitionPlaybackStart's rule (the playback_smoke.measured_session marker, else the first playback_smoke.summary session); the window
# opens at that session's playback_smoke.start stamp (UTC, the log sink's) and closes at the anchor plus elapsed_ms (the same session's first summary
# line, measured on the app's monotonic clock from the Play clock read), or at that summary line's own stamp when it is earlier. $null when any part
# is missing or the window is empty.
# sol r9 B1 (adversary e1ea9878 A1): both of those lines can be late, and equal delays agree exactly, so neither stamp can carry the end. The anchor is the
# stamp of the last "interaction_trace event=play.toggled.begin checked=1" line before the session's start line on the same thread tag: on_actionPlay_toggled
# logs it unconditionally on the GUI thread before the only call that reads the Play clock (MainWindow.cpp; test_util_sample_leg.py pins this), and the sink
# stamps a line before it writes it, from the one clock of every stamp here (CrashForensics.cpp writeLogLine), so no stall moves the anchor past the clock
# read and the window cannot run past Play. A stall between the anchor and the clock read ends the window that much early; it never adds a post-Play row.
# No such line, an unparseable stamp, or an anchor later than the start stamp (the wall clock stepped) is no window. A begin line before another session's
# start line was that session's Play, so it is not this session's anchor.
function Get-UtilSamplePlayWindow([string]$LogText) {
    try {
        if ([string]::IsNullOrEmpty($LogText)) { return $null }
        $lines = @($LogText -split "`r?`n")
        $sid = $null
        # adversary 693bf053 A3: only a line that starts with the log sink's prefix counts, so a marker quoted in another line's source-location suffix
        # (a build path such as "C:/b playback_smoke.measured_session id=1 x/MainWindow.cpp:1") is never taken for the measured-session or summary line
        # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r10 (r10 adversary advisory A1): the FIRST marker's whole id token, one plain decimal [0-9]+;
        # a malformed one (id=3x) is no window, never skipped for a later Play's marker (the Get-CorePartitionPlaybackStart rule)
        # r11 (r10 adversary A1 sibling): the FIRST record starting with the marker's (else the summary's) name is read whole or is the empty token (no window)
        $ux = '^\[[^\]]+\] \[[^\]]*\] \[[^\]]*\] '
        # r11 pass 11 (A3 sibling): the marker names the word id once, the summary the word session once
        # r12 (r12 adversary B1 + B3 siblings): counted in the record body only (a readable Qt location cut, any other ` (` tail -1), ASCII name characters
        $wc = { param([string]$x, [string]$w) $p = [regex]::Matches($x, ' \('); $o = $(if ($p.Count -gt 0) { $p[0].Index } else { -1 }); if ($o -ge 0 -and $x.Substring($o) -cmatch '^ \([0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)? -> [0-9]+(?:\.[0-9]+)?(?:e[+-][0-9]+)?\)"' -and $x.Substring(0, $o) -cmatch '(?:^(?=.{0,96}$)| (?=.{0,95}$))gui_fps_status_text="Playback: [0-9]+(?:\.[0-9])? fps$') { $o = $(if ($p.Count -gt 1) { $p[1].Index } else { -1 }) }; if ($o -ge 0) { if ($x.Substring($o) -cnotmatch '^ \(.+:(?:[0-9]+|%2)\)$') { return -1 }; $x = $x.Substring(0, $o) }; [regex]::Matches($x, '(?<!(?-i:[A-Za-z0-9_]))' + $w + '(?!(?-i:[A-Za-z0-9_]))', 'IgnoreCase, CultureInvariant').Count }
        foreach ($ln in $lines) { if ([regex]::IsMatch($ln, ($ux + 'playback_smoke\.measured_session(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant')) { $mm = [regex]::Match($ln, $ux + 'playback_smoke\.measured_session id=(\S*)'); $sid = $(if ($mm.Success -and (& $wc $ln 'id') -eq 1 -and (& $wc $ln 'session') -eq 0) { $mm.Groups[1].Value } else { '' }); break } }
        if ($null -eq $sid) { foreach ($ln in $lines) { if ([regex]::IsMatch($ln, ($ux + 'playback_smoke\.summary(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant')) { $mm = [regex]::Match($ln, $ux + 'playback_smoke\.summary session=(\S*)'); $sid = $(if ($mm.Success -and (& $wc $ln 'session') -eq 1) { $mm.Groups[1].Value } else { '' }); break } } }
        if ($null -eq $sid -or $sid -cnotmatch '^[0-9]+$') { return $null }
        $stamp = $null; $startTh = $null
        $begins = [Collections.Generic.Dictionary[string, string]]::new()
        foreach ($ln in $lines) {
            $mm = [regex]::Match($ln, '^\[(?<ts>[^\]]+)\] \[[^\]]*\] \[(?<th>[^\]]*)\] interaction_trace event=play\.toggled\.begin checked=1(\s|$)')
            if ($mm.Success) { $begins[$mm.Groups['th'].Value] = $mm.Groups['ts'].Value; continue }
            $mm = [regex]::Match($ln, '^\[(?<ts>[^\]]+)\] \[[^\]]*\] \[(?<th>[^\]]*)\] playback_smoke\.start session=(?<id>[0-9]+)(\s|$)')
            # r11 (r10 adversary A2 sibling): a start record not read whole (session= empty or 4x, no session first, a doubled space) may be another
            # Play's start, so no begin line before it can be shown to be the measured session's anchor: every begin seen so far is dropped
            # r18 (r18 adversary A2, `playback_smoke.start session=3 session=4`): read whole also means the body names the word session once
            if ($mm.Success -and (& $wc $ln 'session') -ne 1) { $mm = [regex]::Match('', 'x') }
            if (-not $mm.Success) { if ([regex]::IsMatch($ln, ($ux + 'playback_smoke\.start(?!(?-i:[A-Za-z0-9_]))'), 'IgnoreCase, CultureInvariant')) { $begins.Clear() }; continue }
            if ($mm.Groups['id'].Value -ceq $sid) { $stamp = $mm.Groups['ts'].Value; $startTh = $mm.Groups['th'].Value; break }
            [void]$begins.Remove($mm.Groups['th'].Value)
        }
        if ($null -eq $stamp -or -not $begins.ContainsKey($startTh)) { return $null }
        $el = $null; $sumStamp = $null
        foreach ($ln in $lines) { $mm = [regex]::Match($ln, '^\[(?<ts>[^\]]+)\] \[[^\]]*\] \[[^\]]*\] playback_smoke\.summary session=' + $sid + '\s[^\r\n]*?\belapsed_ms=(?<e>\d+(?:\.\d+)?)(\s|$)'); if ($mm.Success) { $el = $mm.Groups['e'].Value; $sumStamp = $mm.Groups['ts'].Value; break } }
        if ($null -eq $el) { return $null }
        $inv = [Globalization.CultureInfo]::InvariantCulture
        $pt = [DateTime]::MinValue; $ms = 0.0; $st = [DateTime]::MinValue; $at = [DateTime]::MinValue
        if (-not [DateTime]::TryParse($stamp, $inv, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$pt)) { return $null }
        if (-not [DateTime]::TryParse($begins[$startTh], $inv, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$at)) { return $null }
        if ($at -gt $pt) { return $null }
        if (-not [double]::TryParse($el, [Globalization.NumberStyles]::Float, $inv, [ref]$ms) -or [double]::IsInfinity($ms) -or $ms -le 0) { return $null }
        # adversary 693bf053 A1: the window's end is the start stamp plus a MONOTONIC elapsed_ms; the summary line's own wall-clock stamp must agree with it
        # (1 s: the sink's ms resolution and scheduling), else the host clock stepped inside the session, the CSV rows' clock no longer maps onto the log's,
        # and there is no window (the scalars say partial, never an ok number over a few of the rows)
        if (-not [DateTime]::TryParse($sumStamp, $inv, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$st)) { return $null }
        if ([math]::Abs((($st.Ticks - $pt.Ticks) / 1e4) - $ms) -gt 1000) { return $null }
        $s = [DateTime]::SpecifyKind($pt, [DateTimeKind]::Utc)
        $e = [DateTime]::SpecifyKind($at, [DateTimeKind]::Utc).AddTicks([int64][math]::Round($ms * 10000))
        # adversary f8fbeab3 A1: the summary line is logged after Play ended, so the window never runs past it either (a clock that ran slow for the session
        # puts the anchor's end after that stamp). The start stamp stays in the disagreement check above: it can be late, so it never carries the end.
        $se = [DateTime]::SpecifyKind($st, [DateTimeKind]::Utc)
        if ($se -lt $e) { $e = $se }
        if ($e -le $s) { return $null }
        return [ordered]@{ startUtc = $s; endUtc = $e; session = [int64]$sid }
    } catch { return $null }
}

# Mean and nearest-rank P95 of the non-null values (3 decimals); $null for none or a non-finite mean.
function Get-UtilSampleStats($Values) {
    $v = @($Values | Where-Object { $null -ne $_ } | ForEach-Object { [double]$_ })
    if ($v.Count -eq 0) { return @{ n = 0; mean = $null; p95 = $null } }
    $sum = 0.0
    foreach ($x in $v) { $sum += $x }
    $mean = $sum / $v.Count
    if ([double]::IsNaN($mean) -or [double]::IsInfinity($mean)) { return @{ n = $v.Count; mean = $null; p95 = $null } }
    $sorted = @($v | Sort-Object)
    @{ n = $v.Count; mean = [math]::Round($mean, 3); p95 = [math]::Round($sorted[[int][math]::Ceiling(0.95 * $sorted.Count) - 1], 3) }
}

# BENCH-GPU-CLOCKS-FLUSH-1: a number, or $null when it is absent, not a number or not finite (never 0).
# r3 (sol hardening): a boolean, an empty or non-numeric string is not a number either ($null, never the 0 or 1 a cast would make of it).
function ConvertTo-UtilSampleFinite($Value) {
    try {
        # adversary A10: nor a char or an enum (a cast would make 65 of 'A')
        if ($null -eq $Value -or $Value -is [bool] -or $Value -is [char] -or $Value -is [enum]) { return $null }
        $d = 0.0
        if ($Value -is [string]) { if (-not [double]::TryParse($Value, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$d)) { return $null } }
        else { $d = [double]$Value }
        if ([double]::IsNaN($d) -or [double]::IsInfinity($d)) { return $null }
        return $d
    } catch { return $null }
}

# BENCH-GPU-CLOCKS-FLUSH-1: median (the mean of the middle two for an even count) and maximum of the non-null values (3 decimals); each $null for none
# or a non-finite result.
function Get-UtilSampleMedianMax($Values) {
    $v = @(@($Values) | ForEach-Object { ConvertTo-UtilSampleFinite $_ } | Where-Object { $null -ne $_ } | Sort-Object)
    if ($v.Count -eq 0) { return @{ n = 0; median = $null; max = $null } }
    $k = [int][math]::Floor($v.Count / 2)
    $med = $(if ($v.Count % 2 -eq 1) { $v[$k] } else { ($v[$k - 1] + $v[$k]) / 2.0 })
    $med = ConvertTo-UtilSampleFinite $med; $mx = ConvertTo-UtilSampleFinite $v[$v.Count - 1]
    @{ n = $v.Count; median = $(if ($null -ne $med) { [math]::Round($med, 3) }); max = $(if ($null -ne $mx) { [math]::Round($mx, 3) }) }
}

# Duration-weighted mean of one field of interval rows (sol r4 B4): each row weighs the interval it measured (intervalMs, adversary 01d6ad51 A2),
# so a row that covers a 5 s stall weighs five times a 1 s row and the row after a stalled read weighs only its own span; rows with a $null value or
# no weight are left out. n is the rows used; mean $null for none or non-finite.
# adversary f685c478 A1: $WeightField names the interval the field measured: intervalMs (snapshot to snapshot) for appCpuCores, counterMs (counter
# read to counter read) for cpuTotalPct.
# adversary 91784c71 A2: that interval is monotonic, so the wall stamps fromUtc..utc (clipped to $Window) decide only whether the row counts, never its
# weight: a clock dithering under the witness limit would otherwise weigh rows by its own error.
function Get-UtilSampleWeightedMean($Rows, [string]$Field, $Window, [string]$WeightField = 'intervalMs') {
    $sv = 0.0; $sw = 0.0; $n = 0
    foreach ($row in @($Rows)) {
        $v = $row[$Field]
        if ($null -eq $v) { continue }
        if ($null -eq $row[$WeightField]) { continue }
        $a = $row.fromUtc; $b = $row.utc
        if ($null -ne $Window) { if ($a -lt $Window.startUtc) { $a = $Window.startUtc }; if ($b -gt $Window.endUtc) { $b = $Window.endUtc } }
        if (-not (($b - $a).TotalMilliseconds -gt 0)) { continue }
        $wt = [double]$row[$WeightField]
        if (-not ($wt -gt 0)) { continue }
        $sv += [double]$v * $wt; $sw += $wt; $n++
    }
    if ($n -eq 0) { return @{ n = 0; mean = $null } }
    $mean = $sv / $sw
    if ([double]::IsNaN($mean) -or [double]::IsInfinity($mean)) { return @{ n = $n; mean = $null } }
    @{ n = $n; mean = [math]::Round($mean, 3) }
}

# $IntervalRows (adversary e4bc0d80 B2, sol r4 B1): a CPU row is the mean over its stated interval (fromUtc..utc), so it counts only when that whole
# interval lies inside the window. GPU rows keep the stamp-only rule (nvidia-smi does not publish its sample period).
function Select-UtilSampleWindowRows($Rows, $Window, [bool]$IntervalRows = $false) {
    if ($null -eq $Window) { return @($Rows) }
    $all = @($Rows)
    $out = [Collections.Generic.List[object]]::new()
    for ($i = 0; $i -lt $all.Count; $i++) {
        $u = $all[$i].utc
        if ($u -lt $Window.startUtc -or $u -gt $Window.endUtc) { continue }
        if ($IntervalRows -and ($null -eq $all[$i].fromUtc -or $all[$i].fromUtc -lt $Window.startUtc)) { continue }
        $out.Add($all[$i])
    }
    @($out)
}

# sol r4 B2: the clock witness for a window. An ordered excursion (the host clock stepped out and back) keeps every stamp in order, so stamp order
# alone cannot verify that a sample stamped inside the window was taken there. The CPU child reads the wall clock against its monotonic clock on
# every poll and states the largest step, or the spread of its offsets from its first read, per row (clockStepMs). $null (verified) when the running child's
# rows cover the window with no gap, in order, and no value passed 25 ms; sample-clock-unverified for a step, a spread or out-of-order stamps;
# sample-clock-unwitnessed for no running child, no rows, a gap between rows or rows that do not cover the window. The job stores it on the window
# (clockWhy); both summaries refuse a window without a $null clockWhy. Residual by design: an excursion that starts and ends between two polls (about
# 50 ms) is not seen, and a spread under the limit decides only a row within 25 ms of the window's end edge (Dot B4: any two accepted reads differ by at
# most clockStepMs, and only that edge is computed from another read's stamp). sol r8 key B1: the 25 ms leaves a steady host its session: 340 ppm for
# the 73 s of a real leg, and this VM measured 22 ppm.
function Get-UtilSampleClockWitness($Parsed, $Start, $Window) {
    try {
        if ($null -eq $Window) { return $null }
        if ($null -eq $Start -or $Start.status -cne 'running' -or $null -eq $Parsed -or $Parsed.why -or $Parsed.rows.Count -eq 0) { return 'sample-clock-unwitnessed' }
        # adversary a00b7766 A2: a row the child wrote that does not parse (a stepped clock writes fromUtc after utc) may carry the very step the
        # witness looks for, so any unparseable row leaves the clock unverified; and a row's interval start never moves backwards on a steady clock
        if ($Parsed.Contains('unparseable') -and $Parsed.unparseable -gt 0) { return 'sample-clock-unverified' }
        # adversary fa1197b4 A1: a torn last row is dropped by the split, and it too may be the row that carries the step (the child writes whole
        # flushed lines and is read only after it exited 0, so a clean stop never leaves one)
        if ($Parsed.Contains('tornTail') -and $Parsed.tornTail) { return 'sample-clock-unverified' }
        $rows = @($Parsed.rows)
        if (-not (Test-UtilSampleClockSteady $rows)) { return 'sample-clock-unverified' }
        for ($i = 0; $i -lt $rows.Count; $i++) {
            if ($null -eq $rows[$i].step -or $rows[$i].step -gt 25) { return 'sample-clock-unverified' }
            if ($i -gt 0 -and $rows[$i].fromUtc -lt $rows[$i - 1].fromUtc) { return 'sample-clock-unverified' }
            if ($i -gt 0 -and $rows[$i].fromUtc -gt $rows[$i - 1].utc) { return 'sample-clock-unwitnessed' }
        }
        if ($rows[0].fromUtc -gt $Window.startUtc -or $rows[$rows.Count - 1].utc -lt $Window.endUtc) { return 'sample-clock-unwitnessed' }
        return $null
    } catch { return 'sample-clock-unwitnessed' }
}

# adversary 1697fe31 A2: nvidia-smi stamps host-local wall time, so its rows map onto UTC only through the zone they were stamped in, which a zone
# read at summary time is not (the host zone can change after the capture). The job reads the host zone fresh (ClearCachedData) when the samplers
# start and again at the stop; Resolve-UtilSampleCaptureZone turns the two into the capture zone, or a typed refusal: host-zone-changed (the zone
# changed inside the capture: no single mapping) or host-zone-unknown (a read failed). Residual by design: a change and its undo between the reads.
function Get-UtilSampleHostZone { [TimeZoneInfo]::ClearCachedData(); [TimeZoneInfo]::Local.ToSerializedString() }
function Resolve-UtilSampleCaptureZone([string]$AtStart, [string]$AtStop) {
    if ([string]::IsNullOrEmpty($AtStart) -or [string]::IsNullOrEmpty($AtStop)) { return @{ zone = $null; why = 'host-zone-unknown' } }
    if ($AtStart -cne $AtStop) { return @{ zone = $null; why = 'host-zone-changed' } }
    try { return @{ zone = [TimeZoneInfo]::FromSerializedString($AtStart); why = $null } } catch { return @{ zone = $null; why = 'host-zone-unknown' } }
}

# The window's clock verdict for a summary: $Window.clockWhy when the job stored one, else sample-clock-unwitnessed (fail closed).
function Get-UtilSampleWindowClockWhy($Window) {
    try { if ($Window.Contains('clockWhy')) { return $Window.clockWhy } } catch { }
    'sample-clock-unwitnessed'
}

# adversary e4bc0d80 B3: true when the rows' stamps rise strictly and no step between two rows is longer than 10 s. A host clock excursion (stepped
# forward and back) inside the window leaves the endpoints agreeing but the stamps out of order or far apart, and a window cut by stamp would then drop
# genuine Play samples while saying ok; such a stream has no verified mapping onto the log's clock.
function Test-UtilSampleClockSteady($Rows) {
    try {
        $prev = $null
        foreach ($row in @($Rows)) {
            if ($null -ne $prev) {
                $dt = ($row.utc - $prev).TotalMilliseconds
                if ($dt -le 0 -or $dt -gt 10000) { return $false }
            }
            $prev = $row.utc
        }
        return $true
    } catch { return $false }
}

# gpuUtilStatus: ok | partial(no_window) | skipped_wake_risk | unavailable(<token>). Statistics are utilization.gpu over the rows inside the window.
# adversary 9d648094 A7: $Stop (the gpu side of the stop record, optional) with exitedBeforeStop is unavailable(nvidia-smi-exited-early): a sampler
# that died mid-window leaves rows that do not cover it. A8: a non-finite mean is unavailable(non-finite), never ok with no number.
# BENCH-GPU-CLOCKS-FLUSH-1: over the same rows inside the window, smMhz {median, max} (clocks.sm) and powerW {mean, max} (power.draw); rowGapMs {n, median,
# max} between consecutive rows inside it; tail {bytesAtStop, bytesAfterExit (the stop record's gpu-util.csv lengths), lastRowLagMs (the window's end
# minus the last row's stamp)}. A window whose last row lags its end by more than max(500 ms, 2 x the median row gap) was cut short (rows nvidia-smi
# never wrote before it was killed): unavailable(gpu-tail-not-flushed), with no statistics, never ok over a truncated window.
function Get-UtilSampleGpuSummary($Parsed, $Start, $Window, $Stop = $null) {
    $s = [ordered]@{ status = 'unavailable(start-not-reached)'; mean = $null; p95 = $null; rowsInWindow = 0; rowsTotal = 0; disclosure = $null; skipReason = $null
        smMhz = $null; powerW = $null; rowGapMs = $null; tail = $null }
    try {
        if ($null -eq $Start) { return $s }
        $s.disclosure = $Start.wakeDisclosure
        if ($Start.status -ceq 'skipped_wake_risk') { $s.status = 'skipped_wake_risk'; $s.skipReason = $Start.reason; return $s }
        # r3 adversary A6: the stop record's byte measurements are carried for a refused start too (a sampler Start-UtilSampleGpu killed)
        $s.tail = [ordered]@{ bytesAtStop = $null; bytesAfterExit = $null; lastRowLagMs = $null }
        try { if ($null -ne $Stop) { $s.tail.bytesAtStop = $Stop.bytesAtStop; $s.tail.bytesAfterExit = $Stop.bytesAfterExit } } catch { }
        if ($Start.status -cne 'running') { $s.status = "unavailable($($Start.reason))"; return $s }
        $s.rowsTotal = $Parsed.rows.Count
        if ($null -ne $Stop -and $Stop.exitedBeforeStop) { $s.status = 'unavailable(nvidia-smi-exited-early)'; return $s }
        # adversary 693bf053 A2: a stop that left the process alive (both Kills threw) means the file may still be growing: a typed failure, never ok
        if ($null -ne $Stop -and -not $Stop.stopped -and $Stop.why -cne 'not-started') { $s.status = 'unavailable(nvidia-smi-stop-failed)'; return $s }
        if ($Parsed.why) { $s.status = "unavailable($($Parsed.why))"; return $s }
        if ($null -ne $Window) { $cw = Get-UtilSampleWindowClockWhy $Window; if ($cw) { $s.status = "unavailable($cw)"; return $s } }
        if ($null -ne $Window -and -not (Test-UtilSampleClockSteady $Parsed.rows)) { $s.status = 'unavailable(sample-clock-unverified)'; return $s }
        $in = @(Select-UtilSampleWindowRows $Parsed.rows $Window)
        $s.rowsInWindow = $in.Count
        $gaps = [Collections.Generic.List[double]]::new()
        for ($i = 1; $i -lt $in.Count; $i++) { $gaps.Add(($in[$i].utc - $in[$i - 1].utc).TotalMilliseconds) }
        $gm = Get-UtilSampleMedianMax $gaps
        $s.rowGapMs = [ordered]@{ n = $gm.n; median = $gm.median; max = $gm.max }
        $all = @($Parsed.rows)
        $lagRaw = $null
        if ($null -ne $Window -and $all.Count -gt 0) { $lagRaw = ConvertTo-UtilSampleFinite ($Window.endUtc - $all[$all.Count - 1].utc).TotalMilliseconds }
        if ($null -ne $lagRaw) { $s.tail.lastRowLagMs = [math]::Round([double]$lagRaw, 3) }
        # r3 (sol S5): the tail gate comes first and does not depend on utilization being supported (or on any row being inside the window): a
        # truncated window is gpu-tail-not-flushed with no statistics (adversary A7: the cadence figures included), never not-supported /
        # no-rows-in-window; adversary A9: the raw lag is compared, not its rounded copy
        $lim = 500.0; if ($null -ne $gm.median) { $lim = [math]::Max(500.0, 2.0 * [double]$gm.median) }
        if ($null -ne $lagRaw -and [double]$lagRaw -gt $lim) { $s.status = 'unavailable(gpu-tail-not-flushed)'; $s.rowGapMs = $null; return $s }
        # and the clock / power figures are their own measurements: kept when utilization is not supported or not finite
        $sm = Get-UtilSampleMedianMax @($in | ForEach-Object { $_.sm })
        $s.smMhz = [ordered]@{ median = $sm.median; max = $sm.max }
        $pw = @($in | ForEach-Object { $_.power })
        $s.powerW = [ordered]@{ mean = (Get-UtilSampleStats $pw).mean; max = (Get-UtilSampleMedianMax $pw).max }
        $st = Get-UtilSampleStats @($in | ForEach-Object { $_.util })
        if ($st.n -eq 0) {
            if ($in.Count -eq 0) { $s.status = 'unavailable(no-rows-in-window)' } else { $s.status = 'unavailable(not-supported)' }
            return $s
        }
        if ($null -eq $st.mean) { $s.status = 'unavailable(non-finite)'; return $s }
        $s.mean = $st.mean; $s.p95 = $st.p95
        if ($null -eq $Window) { $s.status = 'partial(no_window)' } else { $s.status = 'ok' }
    } catch { $s.status = 'unavailable(summary-failed)' }
    $s
}

# cpu status: ok | partial(no_window) | unavailable(<token>). cpuTotalMean over the rows inside the window; appCpuMeanCores over those that measured the app.
# adversary 9d648094 A7: $Stop (the cpu side, optional): exitedBeforeStop is unavailable(cpu-sampler-exited-early); a non-zero exit after the stop
# is unavailable(cpu-sampler-exit-<code>). A8: both means non-finite is unavailable(non-finite).
function Get-UtilSampleCpuSummary($Parsed, $Start, $Window, $Stop = $null) {
    $s = [ordered]@{ status = 'unavailable(start-not-reached)'; totalMean = $null; appCoresMean = $null; appPids = $null; rowsInWindow = 0; rowsTotal = 0 }
    try {
        if ($null -eq $Start) { return $s }
        if ($Start.status -cne 'running') { $s.status = "unavailable($($Start.reason))"; return $s }
        $s.rowsTotal = $Parsed.rows.Count
        if ($null -ne $Stop) {
            if ($Stop.exitedBeforeStop) { $s.status = 'unavailable(cpu-sampler-exited-early)'; return $s }
            if (-not $Stop.stopped -and $Stop.why -cne 'not-started') { $s.status = 'unavailable(cpu-sampler-stop-failed)'; return $s }
            if ($Stop.stopped -and -not $Stop.killed -and $null -ne $Stop.exitCode -and [int]$Stop.exitCode -ne 0) { $s.status = "unavailable(cpu-sampler-exit-$([int]$Stop.exitCode))"; return $s }
            # adversary f685c478 A2: a file whose child gave no ownership signal (killed, or no exit code) is not summarised
            if (-not (Test-UtilSampleCpuOwned $Start ([ordered]@{ cpu = $Stop }))) { $s.status = 'unavailable(cpu-util-unowned)'; return $s }
        }
        if ($Parsed.why) { $s.status = "unavailable($($Parsed.why))"; return $s }
        if ($null -ne $Window) { $cw = Get-UtilSampleWindowClockWhy $Window; if ($cw) { $s.status = "unavailable($cw)"; return $s } }
        if ($null -ne $Window -and -not (Test-UtilSampleClockSteady $Parsed.rows)) { $s.status = 'unavailable(sample-clock-unverified)'; return $s }
        $in = @(Select-UtilSampleWindowRows $Parsed.rows $Window $true)
        $s.rowsInWindow = $in.Count
        # adversary f685c478 A1: a cpuTotalPct whose own counter interval is not bound (no counterMs) fails closed, never a guessed weight
        if (@($in | Where-Object { $null -ne $_['total'] -and $null -eq $_['counterMs'] }).Count -gt 0) { $s.status = 'unavailable(cpu-counter-interval-unbound)'; return $s }
        # adversary 793d5dee A1: likewise an appCpuCores whose snapshot interval is not bound (no intervalMs)
        if (@($in | Where-Object { $null -ne $_['cores'] -and $null -eq $_['intervalMs'] }).Count -gt 0) { $s.status = 'unavailable(cpu-app-interval-unbound)'; return $s }
        # sol r4 B4: duration-weighted, so a stalled tick's long row is not counted as one short interval; A1: each by the interval it measured
        $tot = Get-UtilSampleWeightedMean $in 'total' $Window 'counterMs'
        $cor = Get-UtilSampleWeightedMean $in 'cores' $Window 'intervalMs'
        $s.totalMean = $tot.mean; $s.appCoresMean = $cor.mean
        $ids = @($in | ForEach-Object { if ($_.pids) { $_.pids.Split(';') } } | Where-Object { $_ } | ForEach-Object { [int]$_ } | Sort-Object -Unique)
        if ($ids.Count -gt 0) { $s.appPids = ($ids -join ';') }
        if ($tot.n -eq 0 -and $cor.n -eq 0) {
            if ($in.Count -eq 0) { $s.status = 'unavailable(no-rows-in-window)' } else { $s.status = 'unavailable(counter-unavailable)' }
            return $s
        }
        if ($null -eq $tot.mean -and $null -eq $cor.mean) { $s.status = 'unavailable(non-finite)'; return $s }
        if ($null -eq $Window) { $s.status = 'partial(no_window)' } else { $s.status = 'ok' }
    } catch { $s.status = 'unavailable(summary-failed)' }
    $s
}

# The summary.json scalars. utilSampleStatus: ok (both usable, with a window; a skipped_wake_risk GPU side is a designed outcome and counts as
# usable), partial (one usable, or no window), unavailable (neither). utilSampleReason names every side that is not ok ('+'-joined), or $null.
function Get-UtilSampleScalars($Gpu, $Cpu, [bool]$HasWindow) {
    $o = [ordered]@{ utilSampleStatus = 'unavailable'; utilSampleReason = 'scalars-failed'; gpuUtilStatus = $null; gpuUtilMean = $null; gpuUtilP95 = $null; gpuRowsInWindow = $null
        gpuRowsTotal = $null; gpuUtilDisclosure = $null; cpuTotalMean = $null; appCpuMeanCores = $null; cpuRowsInWindow = $null; cpuRowsTotal = $null
        gpuSmClockMhzMedian = $null; gpuSmClockMhzMax = $null; gpuPowerWMean = $null; gpuPowerWMax = $null; gpuRowGapMsMedian = $null; gpuRowGapMsMax = $null; gpuTailLagMs = $null
        gpuTailBytesAtStop = $null; gpuTailBytesAfterExit = $null }
    try {
        $gs = 'unavailable(summary-failed)'; $cs = 'unavailable(summary-failed)'
        if ($null -ne $Gpu) {
            $gs = [string]$Gpu.status
            $o.gpuUtilMean = $Gpu.mean; $o.gpuUtilP95 = $Gpu.p95; $o.gpuRowsInWindow = $Gpu.rowsInWindow; $o.gpuRowsTotal = $Gpu.rowsTotal; $o.gpuUtilDisclosure = $Gpu.disclosure
            # BENCH-GPU-CLOCKS-FLUSH-1: the clocks / power / cadence / tail figures (a non-finite one is $null, never 0)
            try {
                $o.gpuSmClockMhzMedian = ConvertTo-UtilSampleFinite $Gpu.smMhz.median; $o.gpuSmClockMhzMax = ConvertTo-UtilSampleFinite $Gpu.smMhz.max
                $o.gpuPowerWMean = ConvertTo-UtilSampleFinite $Gpu.powerW.mean; $o.gpuPowerWMax = ConvertTo-UtilSampleFinite $Gpu.powerW.max
                $o.gpuRowGapMsMedian = ConvertTo-UtilSampleFinite $Gpu.rowGapMs.median; $o.gpuRowGapMsMax = ConvertTo-UtilSampleFinite $Gpu.rowGapMs.max
                $o.gpuTailLagMs = ConvertTo-UtilSampleFinite $Gpu.tail.lastRowLagMs
                # r3 (sol S4): the gpu-util.csv lengths at the kill and after the observed exit reach summary.json
                $o.gpuTailBytesAtStop = ConvertTo-UtilSampleFinite $Gpu.tail.bytesAtStop; $o.gpuTailBytesAfterExit = ConvertTo-UtilSampleFinite $Gpu.tail.bytesAfterExit
            } catch { }
        }
        if ($null -ne $Cpu) {
            $cs = [string]$Cpu.status
            $o.cpuTotalMean = $Cpu.totalMean; $o.appCpuMeanCores = $Cpu.appCoresMean; $o.cpuRowsInWindow = $Cpu.rowsInWindow; $o.cpuRowsTotal = $Cpu.rowsTotal
        }
        $o.gpuUtilStatus = $gs
        $why = [Collections.Generic.List[string]]::new()
        if (-not $HasWindow) { $why.Add('no_window') }
        $gpuUsable = $gs -ceq 'ok' -or $gs -ceq 'partial(no_window)' -or $gs -ceq 'skipped_wake_risk'
        $cpuUsable = $cs -ceq 'ok' -or $cs -ceq 'partial(no_window)'
        if ($gs -ceq 'skipped_wake_risk') { $why.Add("gpu:skipped_wake_risk($($Gpu.skipReason))") } elseif (-not $gpuUsable) { $why.Add("gpu:$gs") }
        if (-not $cpuUsable) { $why.Add("cpu:$cs") }
        if ($gpuUsable -and $cpuUsable) { if ($HasWindow) { $o.utilSampleStatus = 'ok' } else { $o.utilSampleStatus = 'partial' } }
        elseif ($gpuUsable -or $cpuUsable) { $o.utilSampleStatus = 'partial' }
        else { $o.utilSampleStatus = 'unavailable' }
        $o.utilSampleReason = $(if ($why.Count -gt 0) { $why -join '+' } else { $null })
    } catch { $o.utilSampleStatus = 'unavailable'; $o.utilSampleReason = 'scalars-failed' }
    $o
}

# A typed refusal when a sampler anchor is not exactly one site of the expanded text (Edit-DualVenueTemplate's EOL rule).
function Edit-UtilSampleText([string]$Text, [string]$Old, [string]$New, [string]$Purpose) {
    $eol = if ($Text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $oldText = [regex]::Replace($Old, "\r?\n", $eol)
    $newText = [regex]::Replace($New, "\r?\n", $eol)
    $first = $Text.IndexOf($oldText, [StringComparison]::Ordinal)
    if ($first -lt 0 -or $Text.IndexOf($oldText, $first + 1, [StringComparison]::Ordinal) -ge 0) { throw "DUAL_VENUE_UTIL_SAMPLE_ANCHOR_MISSING the job template has no single site to $Purpose" }
    $Text.Substring(0, $first) + $newText + $Text.Substring($first + $oldText.Length)
}

# CUDA-HEADROOM-UTIL-SAMPLER-1: a -UtilSample leg gains five bracketed regions, on the expanded text and only when asked, so every other job is the
# text it always was. Each anchor must be exactly one site (DUAL_VENUE_UTIL_SAMPLE_ANCHOR_MISSING otherwise):
#   1. right before the MEASURED smoke launch line (never a pre-launch; after the session-locked and keep-alive PresentMon stop sites, which exit
#      before it): start nvidia-smi (Start-UtilSampleGpu, the wake rule) and the CPU sampler child (Start-UtilSampleCpu);
#   2. right after that launch's done line, before every later PresentMon stop site and the PresentMon wait: stop both (Stop-UtilSampleAll);
#   3. before the SUCCESS summary: the windowed statistics, then both CSVs published beside presentmon.csv (Publish-UtilSampleFiles, once);
#   4. one summary line per scalar after the summary's cpuFrames line;
#   5. at the top of the job's outer finally: every exit that did not reach (3) stops whatever still runs and publishes the CSVs.
# FAIL OPEN: no region throws out, sets an exit code or touches a verdict. $utilSampleEmit is the ONE seam -UtilSample reaches the job through:
# test_util_sample_leg turns it off in a copy of the generator and requires the job without -UtilSample.
$utilSampleEmit = [bool]$UtilSample
if ($utilSampleEmit) {
    $usOpen = '# CUDA-HEADROOM-UTIL-SAMPLER-1 >>>'
    $usClose = '# CUDA-HEADROOM-UTIL-SAMPLER-1 <<<'
    $usEol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $usChild = (Get-CorePartitionFunctionSource @(${function:Read-UtilSampleClock}, ${function:Get-UtilSampleAppSnapshot}, ${function:Invoke-UtilSampleCpuLoop}) "`n") + "`n" + @'
$pc = $null
try { $pc = [Diagnostics.PerformanceCounter]::new('Processor', '% Processor Time', '_Total') } catch { }
$rt = { if ($null -eq $pc) { throw 'counter-unavailable' }; $pc.NextValue() }
$us = Invoke-UtilSampleCpuLoop ([string]$env:MLV_US_CSV) ([string]$env:MLV_US_STOP) ([string]$env:MLV_US_APP) 1000 ([int64]$env:MLV_US_DEADLINE_MS) $rt ([int]$env:MLV_US_PARENT) ([int64]$env:MLV_US_PARENT_START) ([int]$env:MLV_US_GPU_PID) ([int64]$env:MLV_US_GPU_START) $null ([string]$env:MLV_US_APP_PATH) $null ([string]$env:MLV_US_GPU_CSV)
if ($null -ne $us -and $us.created -and $us.written) { exit 0 }
exit 6
'@
    $usChild = (@($usChild -split "\r?\n" | ForEach-Object { $_.TrimStart() } | Where-Object { $_ -ne '' -and -not $_.StartsWith('#') }) -join "`n")
    $usEncoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($usChild))
    if ($usEncoded.Length -gt 32000) { throw "DUAL_VENUE_UTIL_SAMPLE_CHILD_TOO_LONG the encoded CPU sampler is $($usEncoded.Length) chars (limit 32000, one command line)" }
    $usAffinity = [int64]0
    if ($CorePartitionHelperMask) { $usAffinity = ConvertFrom-CorePartitionMask $CorePartitionHelperMask 'CorePartitionHelperMask' }
    $usFunctions = Get-CorePartitionFunctionSource @(${function:New-UtilSampleDeadline}, ${function:Get-UtilSampleTimeLeftMs}, ${function:Get-UtilSampleLateWhy}, ${function:Test-UtilSampleProbeLeft}, ${function:Get-UtilSampleSmiWalk}, ${function:Open-UtilSampleNvidiaSmi}, ${function:Get-UtilSampleImageId}, ${function:Get-UtilSampleDgpuState}, ${function:New-UtilSampleOwnedFile}, ${function:Start-UtilSampleGpu}, ${function:Start-UtilSampleCpu}, ${function:Stop-UtilSampleProcess}, ${function:Test-UtilSampleStopped}, ${function:Stop-UtilSampleAll}, ${function:Test-UtilSampleCpuOwned},${function:Read-UtilSampleText}, ${function:Split-UtilSampleLines}, ${function:ConvertFrom-UtilSampleGpuRow}, ${function:ConvertFrom-UtilSampleGpuCsv}, ${function:ConvertFrom-UtilSampleCpuRow}, ${function:ConvertFrom-UtilSampleCpuCsv}, ${function:Get-UtilSamplePlayWindow},${function:Get-UtilSampleStats}, ${function:ConvertTo-UtilSampleFinite}, ${function:Get-UtilSampleMedianMax}, ${function:Get-UtilSampleWeightedMean}, ${function:Select-UtilSampleWindowRows}, ${function:Get-UtilSampleClockWitness}, ${function:Get-UtilSampleHostZone}, ${function:Resolve-UtilSampleCaptureZone}, ${function:Get-UtilSampleWindowClockWhy}, ${function:Test-UtilSampleClockSteady}, ${function:Get-UtilSampleGpuSummary}, ${function:Get-UtilSampleCpuSummary}, ${function:Get-UtilSampleScalars}) "`n"
    $usLaunchLine = "Write-JobTrace 'step smoke-launch start (app launch + load + playback)'"
    $usDoneLine = 'Write-JobTrace "step smoke-launch done rc=$smokeRc"'
    $usStart = $usOpen + "`n" + $usFunctions + "`n" + "`$utilSampleBackend = '$(([string]$Backend).ToLowerInvariant())'`n`$utilSampleAffinity = [int64]$usAffinity`n`$utilSampleEncoded = '$usEncoded'`n" + @'
$utilSampleGpuCsv = Join-Path $legOut 'gpu-util.csv'
$utilSampleCpuCsv = Join-Path $legOut 'cpu-util.csv'
$utilSampleStopFile = Join-Path $Work 'util-sample.stop'
$utilSampleGpuStart = [ordered]@{ status = 'unavailable'; reason = 'start-threw'; proc = $null; pid = $null; startTicks = $null }
$utilSampleCpuStart = [ordered]@{ status = 'unavailable'; reason = 'start-threw'; proc = $null; pid = $null }
$utilSampleStopped = $false
$utilSampleStopRecord = $null
$utilSampleGpuPublished = $false
$utilSampleCpuPublished = $false
$utilSampleScalars = $null
$utilSampleZoneAtStart = $null
$utilSampleZoneAtStop = $null
# Both CSVs beside presentmon.csv, each once, at the first site (the success summary, else the outer finally) where it is the job's own; a failure
# is a trace line. adversary 1697fe31 A3: each side keeps its own flag, so a CPU file not yet owned at the success summary (its stop failed) is
# published by the outer finally once the retried stop proves the child's clean exit. adversary c979b531 A1: a flag is set only after its copy
# succeeded, so a copy that failed (a sharing violation) is tried again by the finally's call.
function Publish-UtilSampleFiles {
    # sol r4 B3: only a file this job created is published (the GPU side's CreateNew; the CPU side's child exit 0 after its CreateNew, adversary
    # f685c478 A2); an occupied name never is
    try { if (-not $script:utilSampleGpuPublished -and $utilSampleGpuStart.owned -and (Test-Path -LiteralPath $utilSampleGpuCsv -PathType Leaf)) { [void](Publish-AttrCudaFileCopy -Source $utilSampleGpuCsv -Destination (Join-Path $Pub 'gpu-util.csv')); $script:utilSampleGpuPublished = $true } } catch { Write-JobTrace "step util-sample publish file=gpu-util.csv error=$([string]$_.CategoryInfo.Reason)" }
    try { if (-not $script:utilSampleCpuPublished -and (Test-UtilSampleCpuOwned $utilSampleCpuStart $utilSampleStopRecord) -and (Test-Path -LiteralPath $utilSampleCpuCsv -PathType Leaf)) { [void](Publish-AttrCudaFileCopy -Source $utilSampleCpuCsv -Destination (Join-Path $Pub 'cpu-util.csv')); $script:utilSampleCpuPublished = $true } } catch { Write-JobTrace "step util-sample publish file=cpu-util.csv error=$([string]$_.CategoryInfo.Reason)" }
}
# adversary 1697fe31 A2: the host zone nvidia-smi will stamp in, read before it starts (and again at the stop)
try { $utilSampleZoneAtStart = Get-UtilSampleHostZone } catch { }
# BENCH-GPU-CLOCKS-FLUSH-1: ONE pre-launch deadline for the GPU side, started here, before the resolver, and passed to every pre-launch probe
$utilSampleGpuPreLaunchMs = 15000
$utilSampleGpuDeadline = New-UtilSampleDeadline $utilSampleGpuPreLaunchMs
try { $utilSampleGpuStart = Start-UtilSampleGpu $utilSampleBackend (Open-UtilSampleNvidiaSmi -Deadline $utilSampleGpuDeadline) $utilSampleGpuCsv ${function:Get-UtilSampleDgpuState} $utilSampleGpuDeadline } catch { }
$utilSampleGpuPid = 0; $utilSampleGpuTicks = [int64]0
if ($null -ne $utilSampleGpuStart.pid) { $utilSampleGpuPid = [int]$utilSampleGpuStart.pid }
if ($null -ne $utilSampleGpuStart.startTicks) { $utilSampleGpuTicks = [int64]$utilSampleGpuStart.startTicks }
# bounded: the smoke process timeout + 90 s, on the child's own monotonic clock
try { $utilSampleCpuStart = Start-UtilSampleCpu "$env:ProgramFiles\PowerShell\7\pwsh.exe" $utilSampleEncoded $utilSampleCpuCsv $utilSampleStopFile ([IO.Path]::GetFileNameWithoutExtension($exePath)) $utilSampleAffinity ([int64](30000 + [double]$SmokeProcessTimeoutMs + 60000)) $utilSampleGpuPid $utilSampleGpuTicks ([string]$exePath) $(if ($utilSampleGpuStart.owned) { $utilSampleGpuCsv } else { '' }) } catch { }
Write-JobTrace "step util-sample start gpu=$($utilSampleGpuStart.status) gpuReason=$($utilSampleGpuStart.reason) gpuPid=$($utilSampleGpuStart.pid) dState=$($utilSampleGpuStart.dState) cpu=$($utilSampleCpuStart.status) cpuReason=$($utilSampleCpuStart.reason) cpuPid=$($utilSampleCpuStart.pid) cpuAffinity=$($utilSampleCpuStart.affinityObserved) cpuPriority=$($utilSampleCpuStart.priorityObserved)"
'@ + "`n" + $usClose + "`n"
    $text = Edit-UtilSampleText $text ($usLaunchLine + "`n") ($usStart + $usLaunchLine + "`n") 'start the samplers before the measured launch at'
    $usStop = $usOpen + "`n" + @'
try {
    $utilSampleStopRecord = Stop-UtilSampleAll $utilSampleGpuStart $utilSampleCpuStart { [void](Publish-AttrCudaText -Path $utilSampleStopFile -Value 'stop') } 5000 -ChildKillBytesPath ($utilSampleGpuCsv + '.killbytes')
    $utilSampleStopped = Test-UtilSampleStopped $utilSampleStopRecord
    try { $utilSampleZoneAtStop = Get-UtilSampleHostZone } catch { }
    Write-JobTrace "step util-sample stop site=smoke-launch-done gpuStopped=$($utilSampleStopRecord.gpu.stopped) gpuKilled=$($utilSampleStopRecord.gpu.killed) gpuBytesAtStop=$($utilSampleStopRecord.gpu.bytesAtStop) gpuBytesAfterExit=$($utilSampleStopRecord.gpu.bytesAfterExit) cpuStopped=$($utilSampleStopRecord.cpu.stopped) cpuKilled=$($utilSampleStopRecord.cpu.killed) cpuExit=$($utilSampleStopRecord.cpu.exitCode) stopFile=$($utilSampleStopRecord.stopFileWhy)"
} catch { Write-JobTrace "step util-sample stop site=smoke-launch-done error=$([string]$_.CategoryInfo.Reason)" }
'@ + "`n" + $usClose + "`n"
    $text = Edit-UtilSampleText $text ($usDoneLine + "`n") ($usDoneLine + "`n" + $usStop) 'stop the samplers after the measured launch at'
    $usMetricsAnchor = '# A SUCCESS summary.json, which the failure paths above all write but the success path did not:'
    $usMetrics = $usOpen + "`n" + @'
# r4 adversary A2: a first stop that left nvidia-smi running is retried here (up to twice, on its own count; the outer finally keeps its two), BEFORE
# the summary is computed, so summary.json carries the stop record those retries end with: the first pre-kill length, and the length after the exit
# once a retry observes it. Only an unstopped GPU side starts a retry (the CPU side's retries stay the finally's).
try {
    for ($utilSampleSummaryTry = 0; $utilSampleSummaryTry -lt 2 -and $null -ne $utilSampleStopRecord -and $null -ne $utilSampleStopRecord.gpu -and -not ($utilSampleStopRecord.gpu.stopped -or $utilSampleStopRecord.gpu.why -ceq 'not-started'); $utilSampleSummaryTry++) {
        $utilSampleStopRecord = Stop-UtilSampleAll $utilSampleGpuStart $utilSampleCpuStart { [void](Publish-AttrCudaText -Path $utilSampleStopFile -Value 'stop') } 5000 $utilSampleStopRecord ($utilSampleGpuCsv + '.killbytes')
        $utilSampleStopped = Test-UtilSampleStopped $utilSampleStopRecord
        Write-JobTrace "step util-sample stop site=summary try=$utilSampleSummaryTry gpuStopped=$($utilSampleStopRecord.gpu.stopped) gpuBytesAtStop=$($utilSampleStopRecord.gpu.bytesAtStop) gpuBytesAfterExit=$($utilSampleStopRecord.gpu.bytesAfterExit) cpuStopped=$($utilSampleStopRecord.cpu.stopped)"
    }
} catch { Write-JobTrace "step util-sample stop site=summary error=$([string]$_.CategoryInfo.Reason)" }
try {
    $utilSampleWindow = Get-UtilSamplePlayWindow $rawLog
    $utilSampleStopGpu = $null; $utilSampleStopCpu = $null
    if ($null -ne $utilSampleStopRecord) { $utilSampleStopGpu = $utilSampleStopRecord.gpu; $utilSampleStopCpu = $utilSampleStopRecord.cpu }
    # adversary f685c478 A2: cpu-util.csv is read only when its child proved it created it (exit 0 after CreateNew); otherwise it is unowned, which
    # also leaves the clock witness unwitnessed for both summaries
    $utilSampleCpuText = $null
    $utilSampleCpuOwned = Test-UtilSampleCpuOwned $utilSampleCpuStart $utilSampleStopRecord
    if ($utilSampleCpuOwned) { $utilSampleCpuText = Read-UtilSampleText $utilSampleCpuCsv }
    $utilSampleCpuParsed = ConvertFrom-UtilSampleCpuCsv $utilSampleCpuText
    if (-not $utilSampleCpuOwned) { $utilSampleCpuParsed.why = 'cpu-util-unowned' }
    # sol r4 B2: the CPU child's clock witness decides whether the window maps onto the sample stamps, for both summaries
    if ($null -ne $utilSampleWindow) { $utilSampleWindow['clockWhy'] = Get-UtilSampleClockWitness $utilSampleCpuParsed $utilSampleCpuStart $utilSampleWindow }
    # adversary 1697fe31 A2: the GPU rows are read in the zone they were stamped in (the zone at the start, unchanged at the stop), never the zone now
    $utilSampleZone = Resolve-UtilSampleCaptureZone $utilSampleZoneAtStart $utilSampleZoneAtStop
    $utilSampleGpuParsed = ConvertFrom-UtilSampleGpuCsv (Read-UtilSampleText $utilSampleGpuCsv) $(if ($null -ne $utilSampleZone.zone) { $utilSampleZone.zone } else { [TimeZoneInfo]::Utc })
    if ($utilSampleZone.why) { $utilSampleGpuParsed.why = $utilSampleZone.why }
    $utilSampleGpu = Get-UtilSampleGpuSummary $utilSampleGpuParsed $utilSampleGpuStart $utilSampleWindow $utilSampleStopGpu
    $utilSampleCpu = Get-UtilSampleCpuSummary $utilSampleCpuParsed $utilSampleCpuStart $utilSampleWindow $utilSampleStopCpu
    $utilSampleScalars = Get-UtilSampleScalars $utilSampleGpu $utilSampleCpu ($null -ne $utilSampleWindow)
} catch { }
if ($null -eq $utilSampleScalars) { $utilSampleScalars = Get-UtilSampleScalars $null $null $false }
Publish-UtilSampleFiles
Write-JobTrace "step util-sample summary status=$($utilSampleScalars['utilSampleStatus']) reason=$($utilSampleScalars['utilSampleReason']) gpu=$($utilSampleScalars['gpuUtilStatus']) gpuRows=$($utilSampleScalars['gpuRowsInWindow'])/$($utilSampleScalars['gpuRowsTotal']) cpuRows=$($utilSampleScalars['cpuRowsInWindow'])/$($utilSampleScalars['cpuRowsTotal'])"
'@ + "`n" + $usClose + "`n"
    $text = Edit-UtilSampleText $text $usMetricsAnchor ($usMetrics + $usMetricsAnchor) 'compute the sampler scalars before the success summary at'
    $usMetricsAt = $text.IndexOf($usMetricsAnchor, [StringComparison]::Ordinal)
    $usKeysAnchor = '    cpuFrames = $gpuSummary.cpuFrames' + $usEol
    $usKeysAt = $text.IndexOf($usKeysAnchor, $usMetricsAt, [StringComparison]::Ordinal)
    if ($usKeysAt -lt 0) { throw 'DUAL_VENUE_UTIL_SAMPLE_ANCHOR_MISSING the success summary has no cpuFrames line to put the sampler scalars after' }
    $usKeyNames = @('utilSampleStatus', 'utilSampleReason', 'gpuUtilStatus', 'gpuUtilMean', 'gpuUtilP95', 'gpuRowsInWindow', 'gpuRowsTotal', 'gpuUtilDisclosure', 'cpuTotalMean', 'appCpuMeanCores', 'cpuRowsInWindow', 'cpuRowsTotal',
        'gpuSmClockMhzMedian', 'gpuSmClockMhzMax', 'gpuPowerWMean', 'gpuPowerWMax', 'gpuRowGapMsMedian', 'gpuRowGapMsMax', 'gpuTailLagMs', 'gpuTailBytesAtStop', 'gpuTailBytesAfterExit')
    $usKeyLines = @("    $usOpen") + @($usKeyNames | ForEach-Object { "    $_ = `$utilSampleScalars['$_']" }) + @("    $usClose")
    $text = $text.Substring(0, $usKeysAt + $usKeysAnchor.Length) + (($usKeyLines -join $usEol) + $usEol) + $text.Substring($usKeysAt + $usKeysAnchor.Length)
    $usFinallyAnchor = "    if (`$OwnerClipDir) {`n        Close-AttrCudaOwnerFootageWorkspace -Handles `$ownerViewHandles -Views @(`$ownerViews)`n"
    $usFinally = "    $usOpen`n" + @'
    if (Test-Path -LiteralPath 'variable:utilSampleStopped') {
        try {
            # adversary 9d648094 A6: a stop that left a sampler running (a Kill that threw twice) is retried here, up to twice, on every exit
            for ($utilSampleTry = 0; -not $utilSampleStopped -and $utilSampleTry -lt 2; $utilSampleTry++) {
                $utilSampleStopRecord = Stop-UtilSampleAll $utilSampleGpuStart $utilSampleCpuStart { [void](Publish-AttrCudaText -Path $utilSampleStopFile -Value 'stop') } 5000 $utilSampleStopRecord ($utilSampleGpuCsv + '.killbytes')
                $utilSampleStopped = Test-UtilSampleStopped $utilSampleStopRecord
                Write-JobTrace "step util-sample stop site=finally try=$utilSampleTry gpuStopped=$($utilSampleStopRecord.gpu.stopped) gpuBytesAtStop=$($utilSampleStopRecord.gpu.bytesAtStop) gpuBytesAfterExit=$($utilSampleStopRecord.gpu.bytesAfterExit) cpuStopped=$($utilSampleStopRecord.cpu.stopped)"
            }
            Publish-UtilSampleFiles
        } catch { Write-JobTrace "step util-sample finally error=$([string]$_.CategoryInfo.Reason)" }
    }
'@ + "`n    $usClose`n"
    $text = Edit-UtilSampleText $text $usFinallyAnchor ($usFinally + $usFinallyAnchor) 'stop and publish the samplers in the outer finally at'
    # fable r4 hardening: the worst stop path, not the usual one: region 2 (gpu kill + 5 s wait; cpu 5 s wait, kill, 5 s wait) is 15 s, and the
    # outer finally retries that twice more when a side is still running (30 s)
    # r3 adversary A12: plus the GPU pre-launch deadline ($utilSampleGpuPreLaunchMs, 15 s) the start now spends before the measured launch.
    # r4 adversary A1 / Grok G4: the worst sampler time, summed from its parts (test_r4_adv_a1_g4_the_time_budget_is_the_sum_of_its_parts pins each
    # part against the code it counts, and the sum):
    #   preLaunch         15 s  the one GPU pre-launch deadline; the image read's retries run inside it (none is issued with under 1000 ms left)
    #   refusedStartWait   5 s  Start-UtilSampleGpu's WaitForExit(5000) after it kills a refused start, which runs after that deadline
    #   stopPasses        75 s  five stop passes of 15 s each (gpu kill + 5 s wait; cpu 5 s wait, kill, 5 s wait): region 2, up to two GPU retries
    #                           before the summary (r4 A2), and up to two in the outer finally
    #   margin            10 s  the synchronous work between them (trace lines, the CSV reads and parses, the publication copies)
    $usBudgetSec = [ordered]@{ preLaunch = 15; refusedStartWait = 5; stopPasses = 5 * 15; margin = 10 }
    $timeBudget['utilSampleSec'] = [int](($usBudgetSec.Values | Measure-Object -Sum).Sum)
    $timeBudget['jobTimeoutSec'] = [int]($timeBudget.jobTimeoutSec + $timeBudget['utilSampleSec'])
}

$outDir = Split-Path -Parent $OutFile
if ($outDir -and -not (Test-Path -LiteralPath $outDir)) { New-Item -ItemType Directory -Path $outDir -Force | Out-Null }
[IO.File]::WriteAllText($OutFile, $text, [Text.UTF8Encoding]::new($false))

# DUAL-VENUE-EVIDENCE-1 r2: the clip's CONTENT identity for the receipt's subject digest, from the bytes the resolver
# already cross-checked (an owner clip) or the caller's authenticated fixture hash. One part: that part's sha256.
# Several parts: the sha256 of the part sha256s joined by LF in index order. Never a path; not part of the emitted
# job's bytes.
$clipContentSha256 = if ($isFixtureRehearsal) {
    $FixtureSha256.ToLowerInvariant()
} else {
    $partShas = @($ownerPartsForJob | Sort-Object { [int]$_.index } | ForEach-Object { ([string]$_.sha256).ToLowerInvariant() })
    if ($partShas.Count -eq 1) { $partShas[0] } else {
        $hasher = [System.Security.Cryptography.SHA256]::Create()
        try { ([BitConverter]::ToString($hasher.ComputeHash([Text.Encoding]::UTF8.GetBytes(($partShas -join "`n")))) -replace '-', '').ToLowerInvariant() } finally { $hasher.Dispose() }
    }
}

[pscustomobject]@{
    outFile = $OutFile
    sourceCommit = $SourceCommit
    buildManifestSha256 = $BuildManifestSha256.ToLowerInvariant()
    clipId = $ClipId
    clipContentSha256 = $clipContentSha256
    playSeconds = $PlaySeconds
    fixtureRehearsal = $isFixtureRehearsal
    displayMode = $DisplayMode
    swapInterval = $(if ($SwapInterval -ge 0) { $SwapInterval } else { $null })
    playbackConform = $(if ($PlaybackConform -ne '') { $PlaybackConform } else { $null })
    cudaLaunchTimingMinMs = $(if ($CudaLaunchTimingMinMs -ge 0) { $CudaLaunchTimingMinMs } else { $null })
    presentTrace = [bool]$PresentTrace
    firstPresentCapture = [bool]$FirstPresentCapture
    unpaced = [bool]$Unpaced
    disablePrepPointwiseFast = [bool]$DisablePrepPointwiseFast
    prepConflatedMove = [bool]$PrepConflatedMove
    disableReconReleaseDeferred = [bool]$DisableReconReleaseDeferred
    dueWakeDeliveryPost = [bool]$DueWakeDeliveryPost
    midPlayWindowToggles = [bool]$MidPlayWindowToggles
    reconOmpThreads = $(if ($ReconOmpThreads -gt 0) { $ReconOmpThreads } else { $null })
    prepOmpThreads = $(if ($PrepOmpThreads -gt 0) { $PrepOmpThreads } else { $null })
    scope =$(if ([string]::IsNullOrEmpty($Scope)) { 'none' } else { $Scope })
    scopeIntervalMs = $(if ($ScopeIntervalMs -ge 0) { $ScopeIntervalMs } else { $null })
    scopesDuringPlayback = $(if ([string]::IsNullOrEmpty($ScopesDuringPlayback)) { $null } else { $ScopesDuringPlayback })
    # DUAL-VENUE-EVIDENCE-1: what this generation was authored for (not part of the emitted job's bytes).
    venue = $Venue
    backend = $Backend
    forceLookAssist = [bool]$ForceLookAssist
    lookFlavor = $LookFlavor
    agentRoot = $AgentRoot
    scratchRoot = $venueScratchRoot
    exeName = $exeName
    reconName = $reconName
    rangeHeadSha = $SourceCommit
    llrawprocBlobId = $llrawprocBlobId
    smokeRunnerClosureDigest = $smokeRunnerClosureDigest
    smokeRunnerClosureDirName = $smokeRunnerClosureDirName
    # Submit with um-run -TimeoutSec <recommendedJobTimeoutSec>; the derivation is in timeBudget.
    recommendedJobTimeoutSec = $timeBudget.jobTimeoutSec
    smokeProcessTimeoutMs = $timeBudget.smokeProcessTimeoutMs
    # false = this SourceCommit's runner re-reads the owner clip itself (see the warning above).
    runnerVerifiedClipBinding = $runnerAcceptsVerifiedClipBinding
    # CPU-LOOK-LEG-PACE-ABORT-1: true = this cpu leg passes -CpuPlayPaceInformational (its time budget covers the CPU ceiling).
    cpuPlayPaceInformational = [bool]$cpuPlayPaceInformational
    timeBudget = $timeBudget
}
