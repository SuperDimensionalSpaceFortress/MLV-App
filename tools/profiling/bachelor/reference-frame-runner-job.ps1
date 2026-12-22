# reference-frame-runner-job.ps1 -- GENERATOR (runs locally; nothing here runs on a venue).
# VENUE-REFERENCE-FRAME-JOB-1. Emits ONE job that runs tools/profiling/capture-reference-frame.ps1 on a venue
# (Bachelor, or Ultra-Magnus when Bachelor is held) against a STAGED build, on one consented clip, under the output-budget
# gate profile, and publishes the reference-frame candidate it produced.
#
# THE GAP THIS CLOSES (OUTPUT-BUDGET-KNOWN-GOOD-PROPOSAL-1 design, NO_GO, 2026-10-19). No tracked venue job ran the capture
# script, and the script's argv did not match the gate's wb_locked profile (start frame 0 where the gate compares the clip's
# startFrame, no Look Assist or processing flags), so no known-good capture could be produced on a venue. This job is the
# missing consumer; capture-reference-frame.ps1 takes the profile as its own -StartFrame / -DisableLookAssist /
# -PlaybackProcessing arguments (defaults unchanged for every existing caller).
#
# WHAT IT DOES NOT DO. It never promotes anything: the candidate keeps status "candidate-unreviewed" (the capture script says
# so itself, and this job never writes "reviewed_instrumented_known_good"). It never weakens the capture script's receipt
# check -- source_advanced, the run nonce and exit 43 are the capture script's own, and the job treats any non-zero capture exit
# as a failed capture. It never writes venue-clip-consent.json: consent is READ through Get-DvClipAdmission, from the tracked
# file as COMMITTED (the owner's blanket record included, DualVenueRunner.psm1 Get-DvClipAdmission), and a clip it does not admit
# is refused here, with a typed code, before any job is written. It launches nothing at generation time.
#
# TWO COMMITS, NEVER ONE. -SourceCommit is the commit the staged build was built from (the build under test: it can be older than
# the gate-profile arguments). -ToolsCommit (default: HEAD of -RepoRoot) is the commit whose committed bytes supply the capture
# script, its dependency and the gate spec. A -ToolsCommit whose capture script predates -StartFrame / -DisableLookAssist /
# -PlaybackProcessing is refused (REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE) rather than failing at parameter binding on a venue.
# So is a -ToolsCommit whose gui-smoke-length-gate.ps1 does not declare the guard the job calls in its own process (r15, adversary r14 pass A3 on ec0bd66e:
# Test-GuiSmokeParentEnvironment, judging the inherited names the job scrubs, with an -Environment table): REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD,
# rather than exit 227 at captureSetup on a venue, which lost the capture's own acceptance or exit 44. That includes a gate script whose dot-source fails
# before the guard exists, or whose guard the no-argument call cannot bind (r16, adversary r15 pass A1 and A2 on 0387711e), or whose top level writes a name
# the capture has bound when it dot-sources the gate (r18, adversary r17 pass A2 on 204ef128: `$Seconds = 'abc'` into the capture's [int]$Seconds).
# An 'off' job judges the names it scrubs by running the bundled capture itself up to the statement after its guard (r18, below), so a -ToolsCommit
# whose capture has no such statement on a line of its own is refused too: REFERENCE_FRAME_CAPTURE_SCRIPT_GUARD_NOT_JUDGEABLE. So is one whose guard
# statement shares its first line with the statement before it (r19: the guard statement's lines hand the guard the inherited values).
#
# THE BUNDLE IS AN EXPLICIT, PINNED MANIFEST -- the pattern of attr3-stage-smoke-runner-job.ps1. The capture script is not
# launchable alone: it dot-sources gui-smoke-length-gate.ps1 through $PSScriptRoot. The closure (below, $CaptureClosure) is a
# fixed list. Every file's exact COMMITTED bytes (never the working tree) travel INLINE in the emitted job, base64-encoded, each
# with its baked sha256. On the venue the job decodes and verifies EVERY file before a single byte is written, writes them into
# its own fresh work directory, re-verifies each on disk, and re-verifies again immediately before launching the capture.
# Completeness is checked at generation time by a LITERAL REGEX over the committed capture script: every
# `Join-Path $PSScriptRoot '<name>'` it contains must name a bundle member, or the generator refuses
# (REFERENCE_FRAME_BUNDLE_INCOMPLETE). It is not Assert-AttrCudaClosureComplete's AST census (step 4 says why that one cannot be
# used here), so a load site spelled any other way is not seen by it; test_reference_frame_runner_job.py pins the same set.
#
# `<jobId>.job.ps1 -VerifyOnly` runs the read-only prefix (name safety, base64 decode, hash for every bundle file) and exits
# without creating or publishing anything.
#
# THE GATE PROFILE IS READ FROM THE COMMITTED SPEC, never typed: tools/gates/output-budget.json at -ToolsCommit supplies the
# profile (disableLookAssist, playbackProcessing, qualityMode) and the clip's startFrame, and the spec's sha256 is recorded in the
# job's result. A clip the spec does not name has no gate frame and is refused.
#
# RECEIPT PROFILES ARE REFUSED UNTIL THEY ARE SUPPORTED (CoS 81b6c553 on PR #529, r4). A profile whose playbackProcessing is 'receipt'
# (committed_receipt), or that names a receipt of its own, needs the committed .marxml the canonical gate passes as --receipt
# (compare-output-budget.ps1 hands its smoke runner spec.receipt.path). This job carries no receipt and capture-reference-frame.ps1 has no
# -Receipt, so it could only RECORD such a profile, never apply it. The generator refuses it (REFERENCE_FRAME_RECEIPT_PROFILE_UNSUPPORTED,
# nothing written), and an emitted job whose processing mode is 'receipt' refuses before it decodes, writes or launches anything (226
# receiptProfile). Hash-pinned receipt transport is the follow-up that would lift this.
#
# THE JOB'S IDENTITY IS ITS EFFECTIVE CONFIGURATION (r4). The job id -- and so its work tree and outbox name -- carries a digest of the build,
# the clip and its parts, the bundle, the gate profile id, the spec's sha256, every profile value the capture is given, -Seconds and
# -PresentedFrames. Two jobs that would capture differently never share a work tree or an outbox. The same configuration is the same job: a
# resubmission reuses the id, and the owned-root creation sets an unproven tree already standing there aside.
#
# THE CLIP IS A CLIP ID. Its parts are resolved by tools/gates/resolve_consented_clip.py (the one resolver; no path is ever typed
# or printed), carried in the job as base64, and each part's length and sha256 are re-checked on the venue before anything runs.
#
# NOTHING THIS JOB PUBLISHES NAMES A SOURCE PATH (F-01 footage-path-disclosure; the rule of playback-attr-3-cuda-job.ps1,
# ATTR3-FOOTAGE-BIND-1 PR-B). The capture writes its manifest (clip.path), its stdout and the app's log into the published outbox,
# so the capture is never handed the owner's path. The job pins each ORIGINAL part read-only (FileShare.Read, held until the
# capture has exited), builds the neutral owner-clip view of it under its own work directory (AttrCudaOwnerFootage.psm1: a file
# symbolic link where the venue can make one, else a verified byte copy, never a hard link), hashes each part THROUGH its view
# while pinned, proves the views intact before and after the capture, and passes -Clip only the view. The workspace is closed
# (handles released, view entries removed by identity) on every exit path after it was opened -- the bundle re-hash, the capture directory and
# the command build included (r4): a throw in that window is a typed step failure (219 / 227), never an untyped exit that leaves a view behind.
# A view that changed while the app read it (225) voids the capture: result.json says capture-failed AND the candidate manifest the capture
# wrote is stamped invalid in place (status 'invalid', invalid, invalid_reasons), a best effort, and a sibling marker,
# reference-frame-candidate.invalid, is written first and independently of the stamp; a reader honours the marker whatever the manifest says. If neither
# layer can be written the manifest is moved out of the candidate name (numbered .INVALID target); that last resort is best effort too: if the move
# throws (CANDIDATE_NOT_QUARANTINED, result.json candidateQuarantined=false) the manifest keeps the candidate name, and the job still exits 225.
#
# GPU PLAYBACK RECON IS A GENERATOR PARAMETER, NOT A PROFILE FIELD (REFERENCE-FRAME-GPU-PLAYBACK-RECON-ARG-1). -GpuPlaybackRecon off|on
# (default off) makes the capture run with the CUDA playback recon the speed legs use, so a pixel-parity compare of two builds can cover the GPU
# path. It is a parameter because the profiles in tools/gates/output-budget.json cannot carry it: tools/gates/output_budget.py accepts exactly
# the eight profile keys it knows (exact_keys) and requires every (clip, profile) pair, so a ninth key or a new profile would change the
# canonical output-budget gate. 'on' hands the capture, in the ONE -ExtraEnv hashtable beside the profile's quality mode, MLVAPP_GPU_PLAYBACK_RECON=1,
# MLVAPP_GPU_PLAYBACK_RECON_BACKEND=cuda and MLVAPP_GPU_PLAYBACK_RECON_DLL=<the igpu_recon_cuda.dll the job deployed beside the staged exe>
# (the names and values playback-attr-3-cuda-job.ps1 gives its speed legs). Any other value is refused (REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID), and an
# 'on' job whose -AgentRoot is not the committed venue table's agentRoot for its -Venue is refused (REFERENCE_FRAME_GPU_RECON_AGENTROOT_NOT_VENUE_ROOT; exact ordinal
# compare after trimming trailing '\' only; only -OfflineTestMode may name another root), because it stages under <root>\work and a root inside an outbox would be indexed.
# A root with an 'outbox' path component stays refused as a second net (REFERENCE_FRAME_GPU_RECON_AGENTROOT_IN_OUTBOX; reachable under -OfflineTestMode only).
# 'on' is part of the job identity (so a GPU-recon job never shares a work tree or an outbox with a CPU one) and result.json records it as
# captureParameters.gpuPlaybackRecon. 'on' REQUESTS the GPU recon; it does not prove it ran (a venue environment that suppresses CUDA, such as
# MLVAPP_GPU_FAULT_INJECT, or any fallback leaves the capture on the CPU), so an 'on' job accepts the capture as a candidate only when the app's own
# playback_smoke.gpu_summary for the SAME session as the final playback_smoke.summary shows cpu_frames == 0 and at least one frame on a recon
# route (the rule playback-attr-3-cuda-job.ps1 applies to its speed legs). Anything else is step reconEvidence, exit 228: result.json says
# capture-failed with gpuReconEvidence.reason, and the candidate manifest is voided (marker, then stamp, then move). Those layers are best effort, so
# an 'on' job does not depend on them (key blocker B1): it captures into $Work\capture-staging, outside every outbox, and releases the capture into
# <outbox>\<job>.artifacts\capture ONLY when it is a PROVEN candidate (r7: no voiding layer, alone or together, is a release ticket; a stamp-only void was the door).
# Every other capture is HELD in staging (result.json captureStaging.held), so an unproven capture is never indexable, whatever fails. A proven capture's manifest is
# rewritten while it is held so that artifact.path names the published image, and the directory is then published by one rename (key blocker B2).
# 'off' SETS THE RECON OFF FOR THE APP CHILD (REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1, defect A2 of REFERENCE-FRAME-GPU-PLAYBACK-RECON-ARG-1). The venue agent's
# environment is the job's, and capture-reference-frame.ps1 sets only the -ExtraEnv keys it is given, so an ambient MLVAPP_GPU_PLAYBACK_RECON=1 used to reach the app of
# an 'off' job, whose capture then ran on the GPU under the 'off' identity. An 'off' job therefore hands the capture MLVAPP_GPU_PLAYBACK_RECON = '0' in its ONE
# -ExtraEnv (beside the profile's quality mode). '0' and not an empty value: the app reads '0' as off (MainWindow.cpp playback_recon_requested_by_environment,
# RenderFrameThread.cpp gpuPlaybackReconEnvRequested), while an EMPTY value falls back to the OpenGL compute route. With the switch at '0' an ambient
# MLVAPP_GPU_PLAYBACK_RECON_BACKEND / _DLL requests no recon. The raw worker's own GPU recon switch, MLVAPP_GPU_EXPORT, is set to '0' beside it (it runs CUDA recon
# into displayed HQ Dual ISO frames whatever the playback switch says). A tooling commit whose capture script has no [hashtable]$ExtraEnv is refused
# (REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE), since every job now hands it one. 'off' is recorded the way 'on' is: the identity carries gpuPlaybackRecon=off (so a fixed 'off' job never
# shares a work tree or an outbox with a job emitted before this card, whose capture may have inherited the recon) and result.json captureParameters.gpuPlaybackRecon.
# r3 (adversary A5 on cc0944cb): -ExtraEnv only REQUESTS the off values of the capture script, so an 'off' job also sets both switches to '0' in its OWN process before
# it launches the capture; the capture's process and the app inherit them whatever the capture does with -ExtraEnv. The boundary that remains is the tooling commit's
# own code: a capture script that itself sets a switch back ON is not an ambient leak but the pinned tooling's behaviour (its bytes are in the bundle digest, and so
# in the job identity). r3 (adversary A2 on cc0944cb): every value the job records (-DisableLookAssist, -PlaybackProcessing, -PresentedFrames, and the rest) is
# passed explicitly, never left to the capture's default, and the generator refuses a capture script that would not BIND every one of them.
#
# NOT COVERED HERE (named, not hidden): no display wake and no PresentMon. If the venue's display is asleep the capture fails
# visibly (typed, non-zero) rather than producing a frame; the live run is OUTPUT-BUDGET-KNOWN-GOOD-PROPOSAL-2.
#
# Usage:
#   pwsh -NoProfile -File "<repo>\tools\profiling\bachelor\reference-frame-runner-job.ps1" `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-hex> -ClipId M16-1243 -OutFile <path>\<jobId>.job.ps1
# then submit the emitted job through um-run.ps1 like every other venue job (NA-7: um-run is the only writer to a venue share).
#
# Exit codes: 0 emitted; 21 refused (RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=<token>, nothing written; a receipt profile is
# CODE=REFERENCE_FRAME_RECEIPT_PROFILE_UNSUPPORTED).
# The EMITTED job: 0 a candidate; a failed capture exits the capture's own code (all below 100: 43 its receipt check, 70 no exit code;
# one outside 1-199 is folded to 199); a failed step exits its own 2xx code, which no capture code reaches (204 bundleDecode,
# 206 artifactNameSafety, 208 buildVerify, 209 deploy, 218 footageVerify, 219 bundleReverify, 220 bundleWrite, 222 admissionMode,
# 223 publishResult, 224 footageView, 225 footageViewIntact, 226 receiptProfile, 227 captureSetup, 228 reconEvidence: -GpuPlaybackRecon on and
# the app's gpu_summary does not show the recon ran). The capture's raw code is result.json
# captureExitCode and the RESULT line's CAPTURE_EXIT (REFERENCE-FRAME-JOB-EXIT-CODE-SPACE-1).

[CmdletBinding()]
param(
    # The commit the STAGED BUILD was built from (cache file names, the build manifest's sourceCommit, the capture's recorded identity).
    # Every pattern below is anchored at \z and case-sensitive (Options = 'None'; adversary A1 on 11337b8f): ValidatePattern ignores case by default, and
    # '$' also matches before a final line feed, so 'wb_locked' + LF passed and ended the job's capture command line before -StartFrame and -ExtraEnv.
    [Parameter(Mandatory = $true)][ValidatePattern('^[0-9a-f]{40}\z', Options = 'None')][string]$SourceCommit,
    # The commit whose COMMITTED bytes supply the capture script, its dependencies and tools/gates/output-budget.json. It is NOT the build's
    # commit: the build under test may be older than the capture script's gate-profile arguments (the June-era build the known-good bridge needs).
    # Default: the HEAD of -RepoRoot, the tooling checkout this generator runs from.
    [ValidatePattern('^([0-9a-f]{40})?\z', Options = 'None')][string]$ToolsCommit = '',
    # The sha the assembler printed (MANIFEST_SHA256=) for the staged build: the job authenticates the cache's build.json
    # against it BEFORE reading a field of it, exactly as playback-attr-3-cuda-job.ps1 does.
    [Parameter(Mandatory = $true)][ValidatePattern('^[0-9a-f]{64}\z', Options = 'None')][string]$BuildManifestSha256,
    [Parameter(Mandatory = $true)][ValidatePattern('^[A-Za-z0-9_-]{1,40}\z', Options = 'None')][string]$ClipId,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [ValidateSet('bachelor', 'ultra-magnus')][string]$Venue = 'bachelor',
    # The gate profile id in tools/gates/output-budget.json (wb_locked is the one the gate's wb arm compares). A profile that needs a committed
    # receipt (committed_receipt) is refused: this job cannot hand the capture a receipt yet.
    [ValidatePattern('^[a-z0-9_]{1,40}\z', Options = 'None')][string]$GateProfile = 'wb_locked',
    # capture-reference-frame.ps1's own -Seconds (its fail-closed timeout) and -PresentedFrames (-1 = auto: the smallest N that plays the floor).
    [ValidateRange(10, 3600)][int]$Seconds = 30,
    [ValidateRange(-1, 100000)][int]$PresentedFrames = -1,
    # 'on' runs the capture with the CUDA GPU playback recon enabled (header: GPU PLAYBACK RECON IS A GENERATOR PARAMETER). Checked below, not by
    # ValidateSet, so a bad value is a typed refusal (exit 21) and not a parameter-binding error.
    [string]$GpuPlaybackRecon = 'off',
    # Default: the venue table's agentRoot.
    [string]$AgentRoot = '',
    [string]$RepoRoot = '',
    # TEST SEAMS. Refused unless -OfflineTestMode (production reads the consent and the venue table only as committed). A job
    # generated in offline-test mode refuses to run on any host (it is not evidence), except under -VerifyOnly.
    [switch]$OfflineTestMode,
    [string]$ConsentPath = '',
    [string]$VenueTablePath = ''
)

# --- ISOLATION (begin) ---
# EVERY RUN IS A PROCESS OF ITS OWN (r7: adversary pass-16 A1-A5 on e538cbe1 and pass-15 A2 on 5a263262, one class found one input per pass since pass 13). Run
# with & in a caller's session, the generator shared that process with the caller's code: its functions, aliases and $PSDefaultParameterValues ran or bound
# inside the run (a default -Verbose on Import-Module, a Test-Path that re-entered the generator), its other runspaces read the scrubbed git environment or wrote
# GIT_DIR into it mid-run, a git the run started wrote its diagnostics to its console, and the py launcher re-read its selection (PY_PYTHON3) at every Python
# step. A per-process lock could only order those runs. So the generator's body never runs in a caller's process: this block starts THIS script again in a
# child pwsh of its own, -NoProfile -NonInteractive (no profile, so none of the caller's functions, aliases or defaults; one runspace; an environment that is a
# snapshot taken at its start, which nothing in the caller's process can change afterwards), reads ALL of the child's stdout and stderr (so nothing the child
# or a process it starts writes reaches the caller or its console), waits for it to exit, and only then emits: the child's typed RESULT line, and for an
# emitted job its result object, rebuilt from the base64 JSON record the child prints. The child is recognised by BOTH its marker variable and its exact
# command line (pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File <this script>): a process started that way exists only to run this script,
# so it is isolated by construction whoever set the marker. An untyped failure of the child (no RESULT line, a throw) is rethrown here, path-free, with the
# first REFERENCE_FRAME_* token of its error text (REFERENCE_FRAME_GENERATOR_FAILED when it has none). This block runs in the caller's session, so it is
# language and .NET calls ONLY, no command lookup at all (test_the_part_of_the_generator_that_runs_in_the_callers_session_runs_no_command): no function, alias
# or default of the caller's session can reach it, and it never writes the caller's environment (the child's marker is set in its ProcessStartInfo alone).
# r7 adversary pass-17 on 5cdbc92f, the isolation's own contract:
#  - A5: the child runs whatever file is at this path when it starts, which can differ from the text this session loaded. The marker's value is therefore the
#    sha256 of the LOADED text ($MyInvocation's script block, never a re-read of the file), a process is the child only when its own loaded text has that hash,
#    and the session accepts only an emitted record that names it: anything else after a clean exit is REFERENCE_FRAME_GENERATOR_CHANGED (typed, exit 21).
#  - A1: a process recognised as the child still prints the public RESULT line, so a direct CLI run with the marker set keeps the public contract.
#  - A2: the child starts in the caller's current FILESYSTEM location (the session's, not the process's working directory), so a relative -RepoRoot, -OutFile,
#    -ConsentPath or -VenueTablePath resolves where the caller's own Resolve-Path would resolve it.
#  - A3: PowerShell binds the caller's $PSDefaultParameterValues into $PSBoundParameters, indistinguishable from a value the caller typed, so a default for one
#    of this script's own parameters would be forwarded as if typed (an 'on' job with a 3600 s timeout from a '*:GpuPlaybackRecon' default). A run whose
#    session holds such a default (its command part matches this script's name or path, its parameter part one of the parameters below, wildcards as
#    PowerShell matches them; not when the dictionary is Disabled) is refused, typed, REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS, before the child starts.
$referenceFrameChildMarker = 'MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD'
$referenceFrameChildPrefix = @('-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File')
$referenceFrameParameters = @('SourceCommit', 'ToolsCommit', 'BuildManifestSha256', 'ClipId', 'OutFile', 'Venue', 'GateProfile', 'Seconds', 'PresentedFrames', 'GpuPlaybackRecon',
                              'AgentRoot', 'RepoRoot', 'OfflineTestMode', 'ConsentPath', 'VenueTablePath')
# THE FREE-TEXT PARAMETERS REACH THE CHILD ON ITS STANDARD INPUT, NEVER ON ITS COMMAND LINE (adversary pass-21 A3 on 004bde6a, pass-22 A1 on 76f90f51): as
# `-Name:value` tokens, -AgentRoot (' ' * 32760), which the base read as blank, made the command line too long to start, and -RepoRoot '$false' reached the
# child's pwsh -File binder as the boolean ('False'). These five carry any text, so the session writes them, by name, as ONE line of name:base64(UTF-8 value)
# pairs to the child's standard input (and sets the second marker below, so only a child the session started reads it); every other parameter is a
# switch, an integer, or a string its own ValidatePattern/ValidateSet confines to characters no binder re-reads, and stays on the command line.
$referenceFrameStdinParameters = @('GpuPlaybackRecon', 'AgentRoot', 'RepoRoot', 'ConsentPath', 'VenueTablePath')
$referenceFrameChildStdinMarker = 'MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD_STDIN'
$referenceFrameSelfSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.UTF8Encoding]::new($false).GetBytes([string]$MyInvocation.MyCommand.ScriptBlock.Ast.Extent.Text))).ToLowerInvariant()
$referenceFrameIsChild = $false
# THE MARKER ALSO CARRIES A NONCE OF THIS INVOCATION (adversary pass-21 A2 on 004bde6a: a child that only repeated an earlier run's genuine success record,
# with another -Seconds, was accepted, since nothing bound the record to this invocation). The value is '<sha256 of the loaded text>:<32 hex>'; the session
# mints the hex fresh for each run, the child copies it into its record, and the session accepts only a record that carries its own.
$referenceFrameMarkerValue = [Environment]::GetEnvironmentVariable($referenceFrameChildMarker)
$referenceFrameChildNonce = ''
if ($referenceFrameMarkerValue -is [string] -and $referenceFrameMarkerValue.Length -eq $referenceFrameSelfSha256.Length + 33 -and
    $referenceFrameMarkerValue.StartsWith($referenceFrameSelfSha256 + ':', [StringComparison]::Ordinal) -and
    $referenceFrameMarkerValue.Substring($referenceFrameSelfSha256.Length + 1) -cmatch '^[0-9a-f]{32}\z') {
    $referenceFrameChildNonce = $referenceFrameMarkerValue.Substring($referenceFrameSelfSha256.Length + 1)
    $referenceFrameCommandLine = [Environment]::GetCommandLineArgs()
    if ($referenceFrameCommandLine.Length -gt $referenceFrameChildPrefix.Length + 1) {
        $referenceFrameIsChild = $true
        for ($index = 0; $index -lt $referenceFrameChildPrefix.Length; $index++) {
            if (-not [string]::Equals($referenceFrameCommandLine[$index + 1], $referenceFrameChildPrefix[$index], [StringComparison]::Ordinal)) { $referenceFrameIsChild = $false }
        }
        if ($referenceFrameIsChild) {
            try {
                $referenceFrameIsChild = [string]::Equals([IO.Path]::GetFullPath($referenceFrameCommandLine[$referenceFrameChildPrefix.Length + 1]), [IO.Path]::GetFullPath($PSCommandPath), [StringComparison]::OrdinalIgnoreCase)
            } catch { $referenceFrameIsChild = $false }
        }
    }
}
if (-not $referenceFrameIsChild) {
    $callerDefaults = $PSDefaultParameterValues
    # read as the binder reads it (adversary pass-18 on 64279fce): A3, any TRUE Disabled value (1, 'x', $true) turns every default off, so none is refused then;
    # A2, a key may name the command by the name it was invoked with (an alias of this script), so that name is matched too
    if ($callerDefaults -is [System.Collections.IDictionary] -and -not [System.Management.Automation.LanguagePrimitives]::IsTrue($callerDefaults['Disabled'])) {
        $scriptNames = @([IO.Path]::GetFileName($PSCommandPath), $PSCommandPath, [string]$MyInvocation.InvocationName)
        foreach ($defaultKey in @($callerDefaults.Keys)) {
            $defaultText = [string]$defaultKey
            $defaultColon = $defaultText.LastIndexOf(':')
            if ($defaultColon -le 0) { continue }
            $commandPattern = [System.Management.Automation.WildcardPattern]::new($defaultText.Substring(0, $defaultColon).Trim(), [System.Management.Automation.WildcardOptions]::IgnoreCase)
            $parameterPattern = [System.Management.Automation.WildcardPattern]::new($defaultText.Substring($defaultColon + 1).Trim(), [System.Management.Automation.WildcardOptions]::IgnoreCase)
            $commandMatches = $false
            foreach ($scriptName in $scriptNames) { if ($commandPattern.IsMatch($scriptName)) { $commandMatches = $true } }
            $parameterMatches = $false
            foreach ($parameterName in $referenceFrameParameters) { if ($parameterPattern.IsMatch($parameterName)) { $parameterMatches = $true } }
            if ($commandMatches -and $parameterMatches) {
                'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS'
                exit 21
            }
        }
    }
    # WHAT THE BINDER BOUND, NOT WHAT THE DICTIONARY HOLDS NOW (adversary pass-19 A1 on 5c25bcdb): a default whose value is a script block runs DURING binding,
    # before any statement of this script, and can change the dictionary there (set Disabled, remove its own key, replace the variable), so the scan above
    # reads a dictionary that no longer shows the default it bound ('*:Seconds' = { $PSDefaultParameterValues['Disabled'] = 1; 3600 } bound Seconds=3600 and
    # was read as disabled). The binder records every parameter it bound from a default (CmdletParameterBinderController.BoundDefaultParameters, which this
    # run's own command processor holds): a parameter of this script in that record is refused, the same typed code. A binder record this session cannot
    # read (another PowerShell's internals) proves nothing, so it is refused too, never assumed empty. .NET reflection only, no command (ISOLATION above).
    $boundDefaultsRead = $false
    $boundDefaultNames = @()
    try {
        $memberFlags = [Reflection.BindingFlags]'NonPublic,Public,Instance'
        $runtime = $PSCmdlet.CommandRuntime
        $pipeline = $runtime.GetType().GetProperty('PipelineProcessor', $memberFlags).GetValue($runtime)
        foreach ($processor in @($pipeline.GetType().GetProperty('Commands', $memberFlags).GetValue($pipeline))) {
            if (-not [object]::ReferenceEquals($processor.GetType().GetProperty('Command', $memberFlags).GetValue($processor), $PSCmdlet)) { continue }
            $binder = $processor.GetType().GetProperty('CmdletParameterBinderController', $memberFlags).GetValue($processor)
            $boundDefaults = $binder.GetType().GetProperty('BoundDefaultParameters', $memberFlags).GetValue($binder)
            if ($boundDefaults -is [System.Collections.IEnumerable]) {
                $boundDefaultNames = @(foreach ($boundDefault in $boundDefaults) { [string]$boundDefault })
                $boundDefaultsRead = $true
            }
        }
    } catch { $boundDefaultsRead = $false }
    $boundDefaultRefused = -not $boundDefaultsRead
    foreach ($boundDefaultName in $boundDefaultNames) {
        foreach ($parameterName in $referenceFrameParameters) { if ([string]::Equals($boundDefaultName, $parameterName, [StringComparison]::OrdinalIgnoreCase)) { $boundDefaultRefused = $true } }
    }
    if ($boundDefaultRefused) {
        'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS'
        exit 21
    }
    $childExit = -1
    $childStarted = $false
    $childStdout = ''
    $childStderr = ''
    try {
        $childPwsh = if ([OperatingSystem]::IsWindows()) { 'pwsh.exe' } else { 'pwsh' }
        $childStart = [System.Diagnostics.ProcessStartInfo]::new([IO.Path]::Combine($PSHOME, $childPwsh))
        foreach ($argument in $referenceFrameChildPrefix) { $childStart.ArgumentList.Add($argument) }
        $childStart.ArgumentList.Add($PSCommandPath)
        # every other parameter the caller bound, by name, as `-Name:value` (one token: pwsh -File binds a value that starts with '-' or holds spaces or quotes
        # exactly); an empty value is `-Name` then an empty token, since `-Name:` alone binds nothing; a switch is passed only when it is on. The five free-text
        # parameters go on the child's standard input instead ($referenceFrameStdinParameters, above).
        # THE CHILD WRITES NO FILE OF THE CALLER'S; THE SESSION WRITES THE VERIFIED BYTES (adversary pass-18 A1 on 64279fce: a child running other code, A5
        # below, wrote the requested job before the session refused it). The child's -OutFile is the NULL DEVICE, so whatever code it runs writes nothing a
        # caller can see; the child's record carries the job's exact bytes and their sha256, and only a verified record is written to -OutFile, by the session,
        # as the base wrote it (the file created or overwritten in place, its directory created when missing; the open and the write are separate steps, below).
        # r8, adversary pass-20 on cd967270: r7/r8 had the child write a staging file the session renamed onto -OutFile. Every finding was a property of that file:
        # A1, the deletes that cleaned it up were pathname deletes outside the owner-footage census; A2, the rename replaced a previous job before its bytes were
        # verified; A3, a refused run deleted, by the public name, a concurrent run's verified job; A4, a reader holding the staging file kept the rename and
        # the delete out, so it stayed behind; A6, a folder whose ACL allows overwriting the existing job but not adding a file refused the new staging leaf the
        # base never needed. With no staging file and no delete, none of them has a file to act on, and pass-19 A2, A4 and A5 (the staging file rewritten
        # before the rename, a staging leaf past 255 characters, a staging file a held destination left behind) have none either.
        # The child names the path it wrote (the null device) in its RESULT line and result object, and the session puts the caller's -OutFile in its place
        # (adversary pass-19 A3 on 5c25bcdb: a public path handed over in an environment variable was printed by a direct child-form run that wrote elsewhere).
        $callerLocation = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
        $finalOutFile = [IO.Path]::GetFullPath([string]$OutFile, $callerLocation)
        $childOutFile = if ([OperatingSystem]::IsWindows()) { '\\.\NUL' } else { '/dev/null' }
        $childInputPairs = [System.Collections.Generic.List[string]]::new()
        foreach ($name in $referenceFrameParameters) {
            if (-not $PSBoundParameters.ContainsKey($name)) { continue }
            $value = $PSBoundParameters[$name]
            if ($value -is [System.Management.Automation.SwitchParameter]) {
                if ($value.IsPresent) { $childStart.ArgumentList.Add("-$name") }
                continue
            }
            if ($referenceFrameStdinParameters -ccontains $name) {
                $childInputPairs.Add($name + ':' + [Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes([string]$value)))
                continue
            }
            $valueText = if ($value -is [int]) { $value.ToString([Globalization.CultureInfo]::InvariantCulture) } else { [string]$value }
            if ([string]::Equals($name, 'OutFile', [StringComparison]::Ordinal)) { $valueText = $childOutFile }
            if ($valueText.Length -eq 0) { $childStart.ArgumentList.Add("-$name"); $childStart.ArgumentList.Add('') } else { $childStart.ArgumentList.Add("-${name}:$valueText") }
        }
        $childNonce = [Guid]::NewGuid().ToString('N')
        $childStart.Environment[$referenceFrameChildMarker] = $referenceFrameSelfSha256 + ':' + $childNonce
        $childStart.Environment[$referenceFrameChildStdinMarker] = '1'
        $childStart.StandardInputEncoding = [Text.UTF8Encoding]::new($false)
        $childStart.WorkingDirectory = $callerLocation
        $childStart.UseShellExecute = $false
        $childStart.CreateNoWindow = $true
        $childStart.RedirectStandardInput = $true
        $childStart.RedirectStandardOutput = $true
        $childStart.RedirectStandardError = $true
        $childStart.StandardOutputEncoding = [Text.UTF8Encoding]::new($false)
        $childStart.StandardErrorEncoding = [Text.UTF8Encoding]::new($false)
        $childProcess = [System.Diagnostics.Process]::Start($childStart)
        $childStarted = $true
        try {
            # both output streams are drained BEFORE the input is written (adversary r10 pass A5 on d3253915: a line longer than a pipe holds, -AgentRoot of
            # 32760 spaces, written first, and a child that wrote more than a pipe holds before reading it, blocked both sides)
            $childStderrRead = $childProcess.StandardError.ReadToEndAsync()
            $childStdoutRead = $childProcess.StandardOutput.ReadToEndAsync()
            # the one parameter line (ASCII), then end of input; the child reads it before it prints anything, and a child that exits without reading it (other
            # code, a binding error) breaks the pipe, which changes nothing here: its exit and output decide, below
            try {
                $childProcess.StandardInput.Write([string]::Join(',', $childInputPairs) + "`n")
                $childProcess.StandardInput.Flush()
            } catch { $null = $_ }
            try { $childProcess.StandardInput.Close() } catch { $null = $_ }
            $childStdout = $childStdoutRead.Result
            $childStderr = $childStderrRead.Result
            $childProcess.WaitForExit()
            $childExit = $childProcess.ExitCode
        } finally { $childProcess.Dispose() }
    } catch { $childExit = -1 }
    # a child that could not be started (adversary pass-18 A5 on 64279fce: the caller's location removed just before the start; any failure before it, such as an
    # -OutFile that is no path) is a typed refusal, and nothing was written
    if (-not $childStarted) {
        'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHILD_UNSTARTABLE'
        exit 21
    }
    $childRefused = $null
    $childRefusedRecord = $null
    $childEmitted = $null
    foreach ($childLine in $childStdout.Split("`n")) {
        $childLine = $childLine.TrimEnd("`r")
        # the first refusal line, whatever follows CODE= (adversary pass-19 A6 on 5c25bcdb: Stop-Refused prints an admission reason as the venue table holds it,
        # and a reason with a leading space missed a `CODE=\S` pattern, so the refusal was rethrown untyped)
        if ($null -eq $childRefused -and $childLine.StartsWith('RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=', [StringComparison]::Ordinal)) { $childRefused = $childLine }
        # the LAST record line of each kind (adversary pass-20 A5 on cd967270: a reason holding a line break and the record prefix printed a record-looking line
        # BEFORE the real one; Stop-Refused and the emitter each print their record as their last line before they exit, so the last one is theirs)
        if ($childLine.StartsWith('REFERENCE_FRAME_CHILD_REFUSED=', [StringComparison]::Ordinal)) { $childRefusedRecord = $childLine.Substring('REFERENCE_FRAME_CHILD_REFUSED='.Length) }
        if ($childLine.StartsWith('REFERENCE_FRAME_CHILD_EMITTED=', [StringComparison]::Ordinal)) { $childEmitted = $childLine.Substring('REFERENCE_FRAME_CHILD_EMITTED='.Length) }
    }
    # Stop-Refused also prints its line as base64 of UTF-8 (A6, the class: a reason holding a line break or a carriage return reached the caller cut at it);
    # that record, when it decodes to a refusal line, is the refusal exactly as an in-process run printed it
    if ($null -ne $childRefusedRecord) {
        try {
            $childRefusedText = [Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromBase64String($childRefusedRecord))
            if ($childRefusedText.StartsWith('RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=', [StringComparison]::Ordinal)) { $childRefused = $childRefusedText }
        } catch { $null = $_ }
    }
    # ONE OUTCOME, THEN ONE EXIT: the session writes -OutFile only for a verified record, and deletes nothing in any outcome
    $sessionOutput = [System.Collections.Generic.List[object]]::new()
    $sessionExit = 21
    $sessionThrow = $null
    if ($childExit -eq 21 -and $null -ne $childRefused) {
        $sessionOutput.Add($childRefused)
    } elseif ($childExit -eq 0 -and $null -ne $childEmitted) {
        # the record is { generator: <sha256 of the child's loaded text>, jobSha256: <sha256 of the job bytes>, jobBytes: <the job bytes, base64>, line: <the
        # RESULT line>, object: <the result object> }: strings, integers and one array of { name, sha256 } (files); a record whose generator is not this
        # session's loaded text came from other code (A5) and is not accepted, nor is one whose bytes do not hash to its jobSha256, nor one whose line and
        # jobFile do not name the null device this session handed the child as -OutFile (A3 above)
        $childLineOut = $null
        $childObjectOut = $null
        $childJobBytes = $null
        $childSuffix = ' JOB=' + $childOutFile
        try {
            $childDocument = [System.Text.Json.JsonDocument]::Parse([Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromBase64String($childEmitted)))
            try {
                $kind = [System.Text.Json.JsonValueKind]
                if (-not [string]::Equals($childDocument.RootElement.GetProperty('generator').GetString(), $referenceFrameSelfSha256, [StringComparison]::Ordinal)) { throw 'generator' }
                if (-not [string]::Equals($childDocument.RootElement.GetProperty('nonce').GetString(), $childNonce, [StringComparison]::Ordinal)) { throw 'nonce' }
                $childJobSha256 = $childDocument.RootElement.GetProperty('jobSha256').GetString()
                $childJobBytes = [Convert]::FromBase64String($childDocument.RootElement.GetProperty('jobBytes').GetString())
                if (-not [string]::Equals([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($childJobBytes)).ToLowerInvariant(), $childJobSha256, [StringComparison]::Ordinal)) { throw 'jobBytes' }
                $childLineOut = $childDocument.RootElement.GetProperty('line').GetString()
                if (-not $childLineOut.EndsWith($childSuffix, [StringComparison]::Ordinal)) { throw 'line' }
                $childLineOut = $childLineOut.Substring(0, $childLineOut.Length - $childSuffix.Length) + ' JOB=' + [string]$OutFile
                # THE RESULT OBJECT HAS THE GENERATOR'S OWN SHAPE (adversary pass-22 A3 on 76f90f51, its shape variant: object.files as the string 'wrong-shape'
                # was returned as a scalar files field with exit 0): exactly the emitter's fields in its order, each a string or an integer, except files, an
                # array of rows that are each exactly { name, sha256 }, both strings. Anything else is not this generator's record.
                $childShape = 'jobFile,jobId,jobIdentitySha256,sourceCommit,toolsCommit,clipId,venue,gateProfile,startFrame,gpuPlaybackRecon,bundleDigest,files,agentRoot'
                $childFields = [ordered]@{}
                foreach ($childProperty in $childDocument.RootElement.GetProperty('object').EnumerateObject()) {
                    $childValue = $childProperty.Value
                    if ($childFields.Contains($childProperty.Name)) { throw 'object' }
                    if ([string]::Equals($childProperty.Name, 'files', [StringComparison]::Ordinal)) {
                        if ($childValue.ValueKind -ne $kind::Array) { throw 'files' }
                        $childItems = [System.Collections.Generic.List[object]]::new()
                        foreach ($childItem in $childValue.EnumerateArray()) {
                            if ($childItem.ValueKind -ne $kind::Object) { throw 'files' }
                            $childItemFields = [ordered]@{}
                            foreach ($childItemProperty in $childItem.EnumerateObject()) {
                                if ($childItemProperty.Value.ValueKind -ne $kind::String -or $childItemFields.Contains($childItemProperty.Name)) { throw 'files' }
                                $childItemFields[$childItemProperty.Name] = $childItemProperty.Value.GetString()
                            }
                            if (-not [string]::Equals([string]::Join(',', [string[]]@($childItemFields.Keys)), 'name,sha256', [StringComparison]::Ordinal)) { throw 'files' }
                            # an ordered dictionary, as an in-process run returned each row (adversary pass-21 A4 on 004bde6a: a pscustomobject row has no Contains)
                            $childItems.Add($childItemFields)
                        }
                        $childFields[$childProperty.Name] = $childItems.ToArray()
                    }
                    # startFrame is the one integer, every other field a string (adversary r10 pass A3 on d3253915: startFrame "120" was accepted)
                    elseif ([string]::Equals($childProperty.Name, 'startFrame', [StringComparison]::Ordinal)) {
                        if ($childValue.ValueKind -ne $kind::Number) { throw 'object' }
                        $childFields[$childProperty.Name] = $childValue.GetInt32()
                    }
                    elseif ($childValue.ValueKind -eq $kind::String) { $childFields[$childProperty.Name] = $childValue.GetString() }
                    else { throw 'object' }
                }
                if (-not [string]::Equals([string]::Join(',', [string[]]@($childFields.Keys)), $childShape, [StringComparison]::Ordinal)) { throw 'object' }
                if (-not [string]::Equals([string]$childFields['jobFile'], $childOutFile, [StringComparison]::Ordinal)) { throw 'jobFile' }
                # THE RECORD IS THE RECORD OF THIS REQUEST (adversary pass-22 A3 on 76f90f51, its replay variant: a replaced child printed the genuine record of
                # an earlier same-head -Seconds 60 run with only its nonce changed to this run's, and a -Seconds 30 request published the 60-second job). Every
                # value of this request the record states is the requested value, in all three places the record states it: the RESULT line, rebuilt from this
                # request and the object and compared whole; the result object's source, clip, venue, gate profile and recon (its tools commit and agent root
                # too when the caller gave them); and the job's own bytes, which assign each of these, its seconds, presented frames, build manifest and admission
                # mode, and the object's job id, identity, tools commit and agent root, on exactly one line each (a column-0 assignment). A value the child
                # derives (the default tools commit and agent root, the gate profile's start frame, what it read from the repository) is bound to the bytes the
                # session writes, never re-derived here: this block runs no command. The start frame is the spec's, not the request's, and the job's code may
                # pass another (the token-map mutation of test_a_change_to_the_job_s_own_code_changes_its_identity), so the job's line is not compared with it.
                $childStartFrame = [Convert]::ToString($childFields['startFrame'], [Globalization.CultureInfo]::InvariantCulture)
                $childAdmission = if ($OfflineTestMode) { 'offline-test' } else { 'production' }
                $childReconNote = if ([string]::Equals($GpuPlaybackRecon, 'on', [StringComparison]::Ordinal)) { ' GPU_PLAYBACK_RECON=on' } else { '' }
                $childRequested = [ordered]@{ sourceCommit = $SourceCommit; clipId = $ClipId; venue = $Venue; gateProfile = $GateProfile; gpuPlaybackRecon = $GpuPlaybackRecon }
                if (-not [string]::IsNullOrEmpty($ToolsCommit)) { $childRequested['toolsCommit'] = $ToolsCommit }
                if (-not [string]::IsNullOrWhiteSpace($AgentRoot)) { $childRequested['agentRoot'] = $AgentRoot }
                foreach ($childName in $childRequested.Keys) {
                    if (-not ($childFields[$childName] -is [string]) -or -not [string]::Equals($childFields[$childName], [string]$childRequested[$childName], [StringComparison]::Ordinal)) { throw 'request' }
                }
                $childExpectedLine = 'RESULT=REFERENCE_FRAME_JOB_EMITTED SOURCE=' + $SourceCommit + ' TOOLS=' + [string]$childFields['toolsCommit'] + ' CLIP=' + $ClipId +
                    ' VENUE=' + $Venue + ' GATE_PROFILE=' + $GateProfile + ' START_FRAME=' + $childStartFrame + ' ADMISSION=' + $childAdmission +
                    ' BUNDLE_DIGEST=' + [string]$childFields['bundleDigest'] + $childReconNote + ' JOB=' + [string]$OutFile
                if (-not [string]::Equals($childLineOut, $childExpectedLine, [StringComparison]::Ordinal)) { throw 'request' }
                $childAssignments = [ordered]@{
                    '$JobId = ' = "'" + [string]$childFields['jobId'] + "'"
                    '$JobIdentitySha256 = ' = "'" + [string]$childFields['jobIdentitySha256'] + "'"
                    '$AgentRoot = ' = "'" + [string]$childFields['agentRoot'] + "'"
                    '$SourceCommit = ' = "'" + $SourceCommit + "'"
                    '$ToolsCommit = ' = "'" + [string]$childFields['toolsCommit'] + "'"
                    '$BuildManifestSha256 = ' = "'" + $BuildManifestSha256 + "'"
                    '$ClipId = ' = "'" + $ClipId + "'"
                    '$Venue = ' = "'" + $Venue + "'"
                    '$AdmissionMode = ' = "'" + $childAdmission + "'"
                    '$GateProfileId = ' = "'" + $GateProfile + "'"
                    # r13, adversary r11 pass-2 A5 on 15fb5be1: the genuine 'off' record with object.gpuPlaybackRecon and the RESULT line edited to 'on'
                    # passed both checks above, so an 'on' request published the 'off' job; the job's own recon assignment is bound here too
                    '$GpuPlaybackRecon = ' = "'" + $GpuPlaybackRecon + "'"
                    '$Seconds = ' = $Seconds.ToString([Globalization.CultureInfo]::InvariantCulture)
                    '$PresentedFrames = ' = $PresentedFrames.ToString([Globalization.CultureInfo]::InvariantCulture)
                }
                $childSeen = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::Ordinal)
                foreach ($childJobLine in [Text.UTF8Encoding]::new($false, $true).GetString($childJobBytes).Split("`n")) {
                    $childJobLine = $childJobLine.TrimEnd("`r")
                    foreach ($childPrefix in $childAssignments.Keys) {
                        if (-not $childJobLine.StartsWith($childPrefix, [StringComparison]::Ordinal)) { continue }
                        if (-not [string]::Equals($childJobLine, $childPrefix + $childAssignments[$childPrefix], [StringComparison]::Ordinal)) { throw 'request' }
                        $childSeen[$childPrefix] = 1 + $(if ($childSeen.ContainsKey($childPrefix)) { $childSeen[$childPrefix] } else { 0 })
                    }
                }
                foreach ($childPrefix in $childAssignments.Keys) {
                    if (-not $childSeen.ContainsKey($childPrefix) -or $childSeen[$childPrefix] -ne 1) { throw 'request' }
                }
                # EVERY WRITE OF A BOUND NAME, AS POWERSHELL READS THE JOB (r16, adversary r16 pass A2 on 49b39df0: ' $Seconds = 60' after the column-0 line was
                # no prefix match, so it was never counted, and the job then passed 60 under the 30-second identity). The job bytes are parsed, never run, and
                # every assignment (any operator, letter case, scope prefix or type constraint, alone or in a multiple assignment), ++ / -- and foreach
                # variable that targets one of the names above is counted: exactly one each, and it is the column-0 line already compared. Boundary: a write
                # by a command (Set-Variable and the like) or a changed call is other code, the replaced-child class this record check does not close.
                $childTokens = $null
                $childParseErrors = $null
                $childAst = [System.Management.Automation.Language.Parser]::ParseInput([Text.UTF8Encoding]::new($false, $true).GetString($childJobBytes), [ref]$childTokens, [ref]$childParseErrors)
                if (@($childParseErrors).Count -ne 0) { throw 'request' }
                $childWrites = [System.Collections.Generic.List[object]]::new()
                $childDotSourced = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                foreach ($childCall in @($childAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.CommandAst] -and
                        $node.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Dot }, $true))) {
                    $childCalled = $childCall.GetCommandName()
                    if (-not [string]::IsNullOrEmpty($childCalled)) { [void]$childDotSourced.Add([regex]::Replace($childCalled, '^(?i:global|local|script|private):', '')) }
                }
                foreach ($childNode in @($childAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.AssignmentStatementAst] -or
                        $node -is [System.Management.Automation.Language.UnaryExpressionAst] -or $node -is [System.Management.Automation.Language.ForEachStatementAst] }, $true))) {
                    $childTargets = if ($childNode -is [System.Management.Automation.Language.AssignmentStatementAst]) { @($childNode.Left) }
                                    elseif ($childNode -is [System.Management.Automation.Language.ForEachStatementAst]) { @($childNode.Variable) }
                                    elseif (@('PlusPlus', 'MinusMinus', 'PostfixPlusPlus', 'PostfixMinusMinus') -ccontains [string]$childNode.TokenKind) { @($childNode.Child) }
                                    else { @() }
                    # a node with no target yields nothing at all (not an empty array), so the queue is filled one item at a time
                    $childQueue = [System.Collections.Generic.Queue[object]]::new()
                    foreach ($childPart in @($childTargets)) { if ($null -ne $childPart) { $childQueue.Enqueue($childPart) } }
                    $childTargets = $childQueue
                    while ($childTargets.Count -gt 0) {
                        $childTarget = $childTargets.Dequeue()
                        $childInner = if ($childTarget -is [System.Management.Automation.Language.ArrayLiteralAst]) { @($childTarget.Elements) }
                                      elseif ($childTarget -is [System.Management.Automation.Language.ParenExpressionAst]) { @($childTarget.Pipeline) }
                                      elseif ($childTarget -is [System.Management.Automation.Language.PipelineAst]) { @($childTarget.PipelineElements) }
                                      elseif ($childTarget -is [System.Management.Automation.Language.CommandExpressionAst]) { @($childTarget.Expression) }
                                      elseif ($childTarget -is [System.Management.Automation.Language.AttributedExpressionAst]) { @($childTarget.Child) }
                                      else { $null }
                        if ($null -ne $childInner) { foreach ($childPart in $childInner) { $childTargets.Enqueue($childPart) }; continue }
                        if ($childTarget -is [System.Management.Automation.Language.VariableExpressionAst]) {
                            # only a write that reaches the job's own scope: one with a script: or global: prefix, or one whose nearest enclosing script block
                            # is the job's top level, a script block literal (it can be dot-sourced) or a function the job dot-sources. A function's own local
                            # (the genuine job's `$seconds = [math]::Max(...)` inside a helper) is not the job's $Seconds.
                            # r16 (adversary r16 pass A2 on 6d097faf: `$seconds = & { $seconds = ...; $seconds }` in a helper was counted, so that genuine
                            # tooling was refused): every enclosing script block is walked out to the job's top level, and the write is local, so not
                            # counted, as soon as one of them runs in a scope of its own: a function body the job never dot-sources, or a `& { }` literal.
                            # Any other literal (dot-sourced, ForEach-Object's, one stored or passed on) runs in its caller's scope or may, so it counts.
                            $childReaches = $childTarget.VariablePath.IsScript -or $childTarget.VariablePath.IsGlobal
                            if (-not $childReaches) {
                                $childReaches = $true
                                $childScope = $childNode.Parent
                                while ($null -ne $childScope -and -not [object]::ReferenceEquals($childScope, $childAst)) {
                                    if ($childScope -is [System.Management.Automation.Language.ScriptBlockAst]) {
                                        $childOwner = $childScope.Parent
                                        if ($childOwner -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
                                            -not $childDotSourced.Contains([regex]::Replace([string]$childOwner.Name, '^(?i:global|local|script|private):', ''))) { $childReaches = $false; break }
                                        if ($childOwner -is [System.Management.Automation.Language.ScriptBlockExpressionAst] -and $childOwner.Parent -is [System.Management.Automation.Language.CommandAst] -and
                                            $childOwner.Parent.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Ampersand -and
                                            [object]::ReferenceEquals($childOwner.Parent.CommandElements[0], $childOwner)) { $childReaches = $false; break }
                                    }
                                    $childScope = $childScope.Parent
                                }
                            }
                            if ($childReaches) {
                                $childWrites.Add([pscustomobject]@{ name = [regex]::Replace([string]$childTarget.VariablePath.UserPath, '^(?i:global|local|script|private|variable):', ''); node = $childNode })
                            }
                        }
                    }
                }
                foreach ($childPrefix in $childAssignments.Keys) {
                    $childBoundName = $childPrefix.Substring(1, $childPrefix.Length - 4)
                    $childHits = @(foreach ($childWrite in $childWrites) { if ([string]::Equals($childWrite.name, $childBoundName, [StringComparison]::OrdinalIgnoreCase)) { $childWrite } })
                    if ($childHits.Count -ne 1 -or $childHits[0].node -isnot [System.Management.Automation.Language.AssignmentStatementAst] -or $childHits[0].node.Extent.StartColumnNumber -ne 1 -or
                        -not [string]::Equals($childHits[0].node.Extent.Text, $childPrefix + $childAssignments[$childPrefix], [StringComparison]::Ordinal)) { throw 'request' }
                }
                # THE OBJECT'S FILES ARE THE JOB'S BUNDLE (adversary r10 pass A3 on d3253915: files [], a repeated row and a row whose sha256 was any string were
                # accepted, so the returned object could contradict the job it names): each bundle entry line of the job bytes, in order, is one files row with
                # the same name and sha256 (64 lower-case hex), and there is at least one.
                $childBundle = [regex]::Matches([Text.UTF8Encoding]::new($false, $true).GetString($childJobBytes),
                    "(?m)^    \[pscustomobject\]@\{ name = '((?:[^']|'')*)'; sha256 = '([0-9a-f]{64})'; base64 = '")
                $childFiles = @($childFields['files'])
                if ($childBundle.Count -lt 1 -or $childFiles.Count -ne $childBundle.Count) { throw 'files' }
                for ($childIndex = 0; $childIndex -lt $childFiles.Count; $childIndex++) {
                    if (-not [string]::Equals([string]$childFiles[$childIndex]['name'], ($childBundle[$childIndex].Groups[1].Value -creplace "''", "'"), [StringComparison]::Ordinal) -or
                        -not [string]::Equals([string]$childFiles[$childIndex]['sha256'], $childBundle[$childIndex].Groups[2].Value, [StringComparison]::Ordinal)) { throw 'files' }
                }
                # THE OBJECT'S BUNDLE DIGEST IS THE DIGEST OF THOSE ROWS, AND ITS START FRAME ONE A GATE SPEC ADMITS (r11, adversary r10 pass-2 A2 on d5df4dd2,
                # its metadata-only siblings: object.bundleDigest 'not-a-digest', or object.startFrame -1, each with the RESULT line rewritten to match and the
                # job bytes genuine, was accepted). The digest is recomputed here from the verified rows exactly as Get-AttrCudaClosureDigestHex derives it (sha256
                # of the ordinally sorted '<sha256>  <name>' lines, LF-joined with a trailing LF, lower-case hex), in-process and with no command; the gate spec
                # refuses a start frame below 0 (REFERENCE_FRAME_GATE_START_FRAME_INVALID), so no genuine record carries one.
                $childDigestLines = [string[]]@(foreach ($childFile in $childFiles) { [string]$childFile['sha256'] + '  ' + [string]$childFile['name'] })
                [Array]::Sort($childDigestLines, [StringComparer]::Ordinal)
                $childDigest = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(($childDigestLines -join "`n") + "`n"))).ToLowerInvariant()
                if (-not [string]::Equals([string]$childFields['bundleDigest'], $childDigest, [StringComparison]::Ordinal)) { throw 'bundleDigest' }
                if ([int]$childFields['startFrame'] -lt 0) { throw 'startFrame' }
                $childFields['jobFile'] = [string]$OutFile
                $childObjectOut = [pscustomobject]$childFields
            } finally { $childDocument.Dispose() }
        } catch { $childLineOut = $null }
        if ($childLineOut -is [string] -and $childLineOut.StartsWith('RESULT=REFERENCE_FRAME_JOB_EMITTED ', [StringComparison]::Ordinal)) {
            # THE WRITTEN BYTES ARE THE VERIFIED BYTES (adversary pass-19 A2 on 5c25bcdb; pass-20 A2/A3 on cd967270): they come from the verified record, held in
            # this session's memory, and nothing on disk stands between the record and -OutFile. The write is the base's own: the directory created when missing,
            # then the file created or overwritten in place (a folder that allows overwriting the existing job and not adding a file still takes it, pass-20 A6).
            # A TYPED REFUSAL ONLY WHILE NOTHING IS WRITTEN (adversary pass-21 A1 on 004bde6a, pass-22 A2 on 76f90f51): WriteAllBytes opened the job (which
            # truncates it) and then wrote, so a write that failed after the open (a full disk, a quota, a byte-range lock) lost the previous job, and a folder
            # created for the job stayed, under the typed "nothing written" refusal. The open is now its own step: an open that fails while no folder was created
            # has changed nothing and is the typed refusal REFERENCE_FRAME_JOB_PUBLISH_FAILED; a failure after the open, or after this session created the job's
            # folder, throws untyped (REFERENCE_FRAME_JOB_WRITE_FAILED), as the base threw on every failed write. The session deletes nothing.
            $childPublished = $false
            $childWriteFailed = $false
            $childStream = $null
            # A FOLDER COUNTS AS CREATED ONLY IF ONE NOW EXISTS THAT DID NOT (adversary r10 pass A4 on d3253915: the flag was set before CreateDirectory ran, so a
            # creation that failed having created nothing, under a parent that is a file or denies adding a folder, threw untyped).
            # AND ONLY IF THIS RUN'S OWN CALL CREATED IT (r17, adversary r16 pass A3 on cf62b0fa: "exists afterwards" is not "created by
            # this run": a second run that created the missing folder between this run's look and its CreateDirectory, which returns the existing folder, made
            # this run claim the folder, and an open that then failed on that run's handle threw untyped). Each missing level, outermost first, is created by the
            # Windows call that FAILS when the folder already exists (CreateDirectoryW, reached through the runtime's own binding Interop.Kernel32.CreateDirectory:
            # [IO.Directory]::CreateDirectory hands back an existing folder as if it had made it, and the session may neither run a command nor rename or delete
            # a path). A level counts as this run's only when that call succeeded; a level whose call failed while the folder exists was made by another run and
            # is used as it is. On a runtime without that binding the base's CreateDirectory runs, and a level that exists afterwards counts as this run's (the
            # r10 rule, which fails toward the untyped throw).
            $childFolderCreated = $false
            try {
                $finalDirectory = [IO.Path]::GetDirectoryName($finalOutFile)
                $childLevels = [System.Collections.Generic.List[string]]::new()
                $childProbe = $finalDirectory
                while (-not [string]::IsNullOrEmpty($childProbe) -and -not [IO.Directory]::Exists($childProbe)) { $childLevels.Insert(0, $childProbe); $childProbe = [IO.Path]::GetDirectoryName($childProbe) }
                $createDirectoryExclusive = $null
                if ($childLevels.Count -gt 0) {
                    try { $createDirectoryExclusive = [object].Assembly.GetType('Interop+Kernel32').GetMethod('CreateDirectory', [Reflection.BindingFlags]'NonPublic, Static') } catch { $createDirectoryExclusive = $null }
                    if ($null -ne $createDirectoryExclusive -and (@($createDirectoryExclusive.GetParameters()).Count -ne 2 -or $createDirectoryExclusive.ReturnType -ne [bool])) { $createDirectoryExclusive = $null }
                }
                foreach ($childLevel in $childLevels) {
                    if ($null -ne $createDirectoryExclusive) {
                        $createArguments = [object[]]::new(2)
                        $createArguments[0] = [string]$childLevel
                        if ([bool]$createDirectoryExclusive.Invoke($null, $createArguments)) { $childFolderCreated = $true; continue }
                        $createError = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
                        if ([IO.Directory]::Exists($childLevel)) { continue }
                        throw [ComponentModel.Win32Exception]::new($createError)
                    }
                    try { [void][IO.Directory]::CreateDirectory($childLevel) } finally { if ([IO.Directory]::Exists($childLevel)) { $childFolderCreated = $true } }
                }
                $childStream = [IO.FileStream]::new($finalOutFile, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::Read)
            } catch { $childWriteFailed = $childFolderCreated }
            if ($null -ne $childStream) {
                try {
                    $childStream.Write($childJobBytes, 0, $childJobBytes.Length)
                    $childStream.Dispose()
                    $childPublished = $true
                } catch {
                    $childWriteFailed = $true
                    try { $childStream.Dispose() } catch { $null = $_ }
                }
            }
            if ($childPublished) {
                $sessionOutput.Add($childLineOut)
                $sessionOutput.Add($childObjectOut)
                $sessionExit = 0
            } elseif ($childWriteFailed) {
                $sessionThrow = 'REFERENCE_FRAME_JOB_WRITE_FAILED the job could not be written after its destination was opened or its folder created'
            } else {
                $sessionOutput.Add('RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_JOB_PUBLISH_FAILED')
            }
        } else {
            $sessionOutput.Add('RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED')
        }
    } elseif ($childExit -eq 0) {
        # a clean exit with no record of THIS generator: the child ran other code (the file changed after this session loaded it), whatever it wrote
        $sessionOutput.Add('RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED')
    } else {
        $childToken = [regex]::Match($childStderr, 'REFERENCE_FRAME_[A-Z0-9_]+').Value
        if ($childToken.Length -eq 0) { $childToken = 'REFERENCE_FRAME_GENERATOR_FAILED' }
        $sessionThrow = "$childToken the generator's isolated run failed untyped (exit $childExit)"
    }
    if ($null -ne $sessionThrow) { throw $sessionThrow }
    foreach ($sessionItem in $sessionOutput) { $sessionItem }
    exit $sessionExit
}
# the child: the marker is not passed on to anything it starts. -OutFile is the path it writes (the session's null device, or the requested job for a direct
# run), and its RESULT line and result object name exactly that path (adversary pass-19 A3 on 5c25bcdb)
[Environment]::SetEnvironmentVariable($referenceFrameChildMarker, [NullString]::Value)
# A CHILD THE SESSION STARTED (the second marker is '1') reads its free-text parameters from the one line on its standard input (adversary pass-21 A3 on
# 004bde6a, pass-22 A1 on 76f90f51; header of the parameter list above), each a parameter of that list the command line did not bind, as its exact UTF-8
# text; anything else on that line is the typed refusal REFERENCE_FRAME_GENERATOR_CHILD_PARAMETERS. Only such a child prints the internal records (the
# emitted job's bytes, which carry the owner parts' source paths, and the base64 refusal): a direct child-form run prints its public RESULT line alone
# (adversary pass-21 A5 on 004bde6a).
$referenceFrameSessionChild = [string]::Equals([Environment]::GetEnvironmentVariable($referenceFrameChildStdinMarker), '1', [StringComparison]::Ordinal)
[Environment]::SetEnvironmentVariable($referenceFrameChildStdinMarker, [NullString]::Value)
if ($referenceFrameSessionChild) {
    $referenceFrameInputLine = [Console]::In.ReadLine()
    if ($null -eq $referenceFrameInputLine) { $referenceFrameInputLine = '' }
    foreach ($referenceFrameInputPair in $referenceFrameInputLine.TrimEnd("`r").Split(',', [StringSplitOptions]::RemoveEmptyEntries)) {
        $referenceFrameInputColon = $referenceFrameInputPair.IndexOf(':')
        $referenceFrameInputName = if ($referenceFrameInputColon -gt 0) { $referenceFrameInputPair.Substring(0, $referenceFrameInputColon) } else { '' }
        $referenceFrameInputValue = $null
        if ($referenceFrameStdinParameters -ccontains $referenceFrameInputName -and -not $PSBoundParameters.ContainsKey($referenceFrameInputName)) {
            try { $referenceFrameInputValue = [Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromBase64String($referenceFrameInputPair.Substring($referenceFrameInputColon + 1))) } catch { $referenceFrameInputValue = $null }
        }
        if ($null -eq $referenceFrameInputValue) {
            'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHILD_PARAMETERS'
            exit 21
        }
        # language and .NET only, like the rest of this block (test_the_part_of_the_generator_that_runs_in_the_callers_session_runs_no_command)
        $PSBoundParameters[$referenceFrameInputName] = $referenceFrameInputValue
        $ExecutionContext.SessionState.PSVariable.Set($referenceFrameInputName, $referenceFrameInputValue)
    }
}
# --- ISOLATION (end) ---

$ErrorActionPreference = 'Stop'
# Every native call here (git, the Python validator and resolver) reads $LASTEXITCODE itself and turns a failure into a typed refusal. A caller's
# $PSNativeCommandUseErrorActionPreference = $true would make a non-zero exit THROW first (with Stop above), so a refusal became an untyped error (adversary A4
# on cc0944cb). Pinned off for this script's own scope.
$PSNativeCommandUseErrorActionPreference = $false
# NO RECORD OF ANY OTHER STREAM (adversary pass-15 A1 on 5a263262): the module imports' verbose records reached a caller that merged its streams. The run's
# only output is its RESULT line (and the emitted record), so every other stream stays off in the child as well, whatever the session it runs in (ISOLATION).
$VerbosePreference = 'SilentlyContinue'
$DebugPreference = 'SilentlyContinue'
$WarningPreference = 'SilentlyContinue'
$InformationPreference = 'SilentlyContinue'
$ProgressPreference = 'SilentlyContinue'
# GIT IS AN APPLICATION (adversary pass-15 A1 on 5a263262): every `& git` of this generator, and of the modules it imports, would resolve a `git` function or
# alias before git.exe. The child has no profile and none of the caller's functions (ISOLATION), so this holds there by construction; it is still checked, typed,
# before any git runs, and Resolve-ReferenceFramePython looks up only applications for the same reason.
$gitCommandFound = $null
try { $gitCommandFound = Get-Command git -ErrorAction SilentlyContinue | Select-Object -First 1 } catch { $gitCommandFound = $null }
if ($null -eq $gitCommandFound -or $gitCommandFound.CommandType -ne [System.Management.Automation.CommandTypes]::Application) {
    Write-Output 'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GIT_NOT_AN_APPLICATION'
    exit 21
}
# THE CALLER'S SESSION KEEPS ITS GIT ENVIRONMENT (adversary pass-12 A4 on 5f2bb0c2; pass-13 A1, pass-14 A1, pass-16 A2/A3): the block below sets the git
# environment of the process it runs in, which every git the run starts inherits. That process is the child (ISOLATION above), never a caller's: r4-r6 recorded
# the caller's GIT_* variables, scrubbed them under a per-process lock and put them back, and every pass found another way for the caller's process to observe
# or change them while the lock was held. The child's environment is its own and ends with it, so nothing is recorded, locked or put back.
# --- GIT ENVIRONMENT (begin; a test runs this block as it stands, so it stays self-contained) ---
# THE AMBIENT GIT ENVIRONMENT NEVER STEERS WHAT IS READ (adversary A4 on dfa94523; A8, the same class). Every git this generator starts -- directly, through
# AttrCudaArtifacts.psm1 and DualVenueRunner.psm1, and through the Python clip resolver -- inherits this process's environment. Replace objects are turned off
# (a replace ref on the tooling commit made git read another tree, whose spec then passed the blob proof under the recorded commit; a blob replace made
# cat-file return other bytes), and every trace is turned OFF (git appends its trace to whatever file one names, the tracked consent file included).
# A trace is set to '0', never removed (adversary A2 on ecf8ffd5): Trace2 falls back to the system and global config ([trace2] eventTarget / normalTarget /
# perfTarget) when its variable is unset, so removing an explicit GIT_TRACE2_EVENT=0 turned the config's target on; '0' overrides any config target.
# EVERY inherited GIT_* variable is removed (adversary pass-7 A5 and pass-8 A1 on 43b899b6, the same class, found one name at a time): an inherited GIT_DIR sent
# the default HEAD lookup, and every blob read after it, to another repository, and GIT_REDIRECT_STDOUT=off emptied git's output, so a valid repository's HEAD
# read as unresolved. The generator needs none of them; it then sets only its own: replace objects off, the four trace variables at '0', and no prompt.
# Reading is READ-ONLY by construction too (adversary A1 on fbe63bbc: removing every GIT_* variable also removed a caller's GIT_NO_LAZY_FETCH=1, so a partial
# clone fetched a missing blob from its promisor remote, writing the object store, before a refusal): the generator sets GIT_NO_LAZY_FETCH=1 (a missing
# object is an error, never a fetch) and GIT_OPTIONAL_LOCKS=0 (no optional index refresh) itself, whatever the caller had. Git older than 2.44 ignores
# GIT_NO_LAZY_FETCH (adversary pass-10 A1 on 24c6bc6d), so the git this generator runs is PROVEN to know it before any read (Assert-ReferenceFrameGitNoLazyFetch,
# below): a git that does not is refused, typed.
# A FETCH IS IMPOSSIBLE WHATEVER GIT RUNS THE READ (adversary pass-13 A3 on c13b81b9: the probe proves the git found AT PROBE TIME; the git at that path can be
# replaced by an older one before a later read, and that read fetched). GIT_ALLOW_PROTOCOL names the only transports git may use, overriding every protocol.*
# configuration, and it is honoured since git 2.6.1, older than partial clone itself (2.19): set to 'none', a name no transport git ships has, every lazy fetch
# ("could not fetch ... from promisor remote") fails without writing the object store, so no read depends on which git is found. The generator fetches nothing
# and starts no transport. Boundary: a promisor remote the repository's own config sends through a helper named 'none' is the repository itself, as above.
# No inherited GIT_* value is kept (adversary pass-10 A4 on 24c6bc6d: a kept GIT_CONFIG_NOSYSTEM that was not a boolean made every git exit 128).
# NO READ RUNS A PROGRAM THE AMBIENT CONFIGURATION NAMES (adversary pass-10 A2 on 24c6bc6d: removing every GIT_* also removed a caller's GIT_CONFIG_COUNT override
# of core.attributesFile, so a clean filter the global config named ran in DualVenueRunner's `hash-object` of the consent file and wrote a file). A filter is
# selected by ATTRIBUTES, so the generator's git reads NO attributes file: the in-tree .gitattributes come from the EMPTY TREE (GIT_ATTR_SOURCE=4b825dc6...,
# git's well-known empty tree, which every SHA-1 repository resolves; adversary pass-11 A3 on 34c6ac66: GIT_ATTR_SOURCE=HEAD read a COMMITTED `filter=audit` row
# whose driver the user config named, so a filter still ran), never from the system attributes file (GIT_ATTR_NOSYSTEM) and never from core.attributesFile
# (set to /dev/null, an empty file to git on every platform, as command-level configuration, which outranks every config file). With no attribute, git's
# line-ending normalisation is core.autocrlf's alone: an LF checkout (what the committed `text eol=lf` rows produce) hashes to its LF blob, and a checkout git
# cannot match is refused as dirty (fail closed). Boundary: $GIT_DIR/info/attributes and the repository's own config are the repository itself, read as they are.
# This sets the environment of the generator's own child process (ISOLATION), never a caller's.
foreach ($gitVariable in @([Environment]::GetEnvironmentVariables().Keys | ForEach-Object { [string]$_ })) {
    # [NullString]::Value, never $null: PowerShell hands $null to a .NET string parameter as '', which SETS the variable empty (an empty GIT_DIR is
    # "not a git repository") instead of removing it
    if ($gitVariable.StartsWith('GIT_', [StringComparison]::OrdinalIgnoreCase)) { [Environment]::SetEnvironmentVariable($gitVariable, [NullString]::Value) }
}
[Environment]::SetEnvironmentVariable('GIT_NO_REPLACE_OBJECTS', '1')
foreach ($gitVariable in @('GIT_TRACE', 'GIT_TRACE2', 'GIT_TRACE2_EVENT', 'GIT_TRACE2_PERF')) { [Environment]::SetEnvironmentVariable($gitVariable, '0') }
[Environment]::SetEnvironmentVariable('GIT_TERMINAL_PROMPT', '0')
[Environment]::SetEnvironmentVariable('GIT_NO_LAZY_FETCH', '1')
[Environment]::SetEnvironmentVariable('GIT_OPTIONAL_LOCKS', '0')
[Environment]::SetEnvironmentVariable('GIT_ALLOW_PROTOCOL', 'none')
[Environment]::SetEnvironmentVariable('GIT_ATTR_SOURCE', '4b825dc642cb6eb9a060e54bf8d69288fbee4904')
[Environment]::SetEnvironmentVariable('GIT_ATTR_NOSYSTEM', '1')
[Environment]::SetEnvironmentVariable('GIT_CONFIG_COUNT', '1')
[Environment]::SetEnvironmentVariable('GIT_CONFIG_KEY_0', 'core.attributesFile')
[Environment]::SetEnvironmentVariable('GIT_CONFIG_VALUE_0', '/dev/null')
# --- GIT ENVIRONMENT (end) ---

foreach ($seam in 'ConsentPath', 'VenueTablePath') {
    if ($PSBoundParameters.ContainsKey($seam) -and -not $OfflineTestMode) {
        throw "REFERENCE_FRAME_TEST_SEAM_IN_PRODUCTION -$seam is a test-only override and is refused without -OfflineTestMode: consent and the venue table are read only from the committed tracked files"
    }
}

# A refusal is typed, path-free, and happens before anything is generated: nothing below this function has written a file.
# The line is printed as it is, then once more as base64 of UTF-8 for the session (ISOLATION; adversary pass-19 A6 on 5c25bcdb): a code is printed as the
# venue table or consent reader gave it, and the session passes on exactly this text whatever characters it holds.
function Stop-Refused([string]$Code) {
    if ([string]::IsNullOrWhiteSpace($Code)) { $Code = 'REFERENCE_FRAME_REFUSAL_UNTYPED' }
    $refusedLine = "RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=$Code"
    Write-Output $refusedLine
    # the internal record only to the session that started this child (ISOLATION end; adversary pass-21 A5 on 004bde6a, its sibling at this function)
    if ($referenceFrameSessionChild) { Write-Output ('REFERENCE_FRAME_CHILD_REFUSED=' + [Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes($refusedLine))) }
    exit 21
}

# THE GIT THIS GENERATOR RUNS NEVER FETCHES (adversary pass-10 A1 on 24c6bc6d). GIT_NO_LAZY_FETCH=1 (above) stops a partial clone fetching a missing object only
# in git 2.44 or newer; an older git ignores it and fetches, writing the object store. The option --no-lazy-fetch arrived with the variable, and a git that
# does not know an option refuses it (exit 129) instead of running, so `git --no-lazy-fetch version` (no repository: it reads and fetches nothing) proves the
# variable is honoured. It is run for both ways a git is found here: PowerShell's command lookup (& git: AttrCudaArtifacts' reads) and CreateProcess
# (Invoke-DvGit, Start-Process), which can resolve 'git' to another program. Either failing is a typed refusal before any read. The Python clip resolver finds
# its git a third way (CreateProcess from python.exe searches PYTHON's own directory first; adversary pass-11 A2 on 34c6ac66: a git 2.43 beside python.exe), so
# the same probe is run through that interpreter, the way the resolver starts git, before the first Python step (Assert-ReferenceFramePythonGitNoLazyFetch).
# No deadline is added: like every other git this generator starts, the probe is waited for until it exits (git version returns at once).
function Assert-ReferenceFrameGitNoLazyFetch {
    $exit = -1
    try { $null = & git --no-lazy-fetch version 2>&1; $exit = $LASTEXITCODE } catch { $exit = -1 }
    if ($exit -ne 0) { Stop-Refused 'REFERENCE_FRAME_GIT_NO_LAZY_FETCH_UNSUPPORTED' }
    $exit = -1
    try {
        $psi = [System.Diagnostics.ProcessStartInfo]::new('git')
        foreach ($argument in @('--no-lazy-fetch', 'version')) { $psi.ArgumentList.Add($argument) }
        $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        $psi.RedirectStandardInput = $true; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
        $process = [System.Diagnostics.Process]::Start($psi)
        try {
            $process.StandardInput.Close()
            $stderr = $process.StandardError.ReadToEndAsync()
            [void]$process.StandardOutput.ReadToEnd()
            [void]$stderr.Result
            $process.WaitForExit()
            $exit = $process.ExitCode
        } finally { $process.Dispose() }
    } catch { $exit = -1 }
    if ($exit -ne 0) { Stop-Refused 'REFERENCE_FRAME_GIT_NO_LAZY_FETCH_UNSUPPORTED' }
}
Assert-ReferenceFrameGitNoLazyFetch

# ORDINAL membership (adversary A1 and A3 on d9f7baaa): PowerShell's -ceq / -cin / -cnotin compare culture-aware, so a value carrying a zero-width or other
# ignorable character ('off' + U+200B) equals an allowed one there and its raw spelling would reach the job's identity, its text and result.json. Only the exact
# characters of an allowed value are accepted.
function Test-ReferenceFrameOrdinalMember([string]$Value, [string[]]$Allowed) {
    foreach ($candidate in $Allowed) { if ([string]::Equals($Value, $candidate, [StringComparison]::Ordinal)) { return $true } }
    return $false
}
if (-not (Test-ReferenceFrameOrdinalMember $GpuPlaybackRecon @('off', 'on'))) { Stop-Refused 'REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID' }

$dvDir = Join-Path $PSScriptRoot '..\dual-venue'
# EVERY FILE THE GENERATOR READS FAILS TYPED (adversary pass-13 A4 on c13b81b9: [IO.File]::ReadAllBytes of a bundle temp file another process held open threw
# outside a catch, so the caller got an exception, not exit 21 and a RESULT code). Each read of the generator's own files and of git's output -- these module
# imports, every Resolve-Path, the module-source reads and every [IO.File] read -- is inside a try whose catch refuses, typed; the census test counts them.
try {
    Import-Module (Join-Path $dvDir 'DualVenueRunner.psm1') -Force
    Import-Module (Join-Path $PSScriptRoot 'AttrCudaArtifacts.psm1') -Force
} catch { Stop-Refused 'REFERENCE_FRAME_TOOLING_MODULE_UNREADABLE' }

if ([string]::IsNullOrWhiteSpace($RepoRoot)) { $RepoRoot = Join-Path $PSScriptRoot '..\..\..' }
try { $RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path } catch { throw 'REFERENCE_FRAME_REPOROOT_INVALID -RepoRoot does not resolve to an existing path' }
if ([string]::IsNullOrWhiteSpace($ToolsCommit)) {
    # EVERY PROCESS THIS GENERATOR STARTS FAILS TYPED (adversary pass-12 A2 on 5f2bb0c2): with Stop above, a native program that cannot START (renamed or removed
    # after a probe found it) throws instead of setting an exit code, so each launch below is caught and refused, typed, like a non-zero exit.
    try { $ToolsCommit = ([string](& git -C $RepoRoot rev-parse --verify HEAD 2>$null)).Trim() } catch { $ToolsCommit = '' }
    if ($ToolsCommit -cnotmatch '^[0-9a-f]{40}$') { Stop-Refused 'REFERENCE_FRAME_TOOLS_COMMIT_UNRESOLVED' }
}

# --- 1. consent: the ONE gate, from the committed files, before anything is resolved or generated ---------------------------------
$sourceArgs = @{ RepoRoot = $RepoRoot }
if ($OfflineTestMode) {
    $sourceArgs['OfflineTestMode'] = $true
    if ($PSBoundParameters.ContainsKey('ConsentPath')) { $sourceArgs['ConsentPath'] = $ConsentPath }
    if ($PSBoundParameters.ContainsKey('VenueTablePath')) { $sourceArgs['VenueTablePath'] = $VenueTablePath }
}
# a consent or venue-table file that cannot be read (held open, gone) is a typed refusal (header: EVERY FILE THE GENERATOR READS FAILS TYPED; adversary pass-14 A8)
$sources = $null
try { $sources = Resolve-DvAdmissionSources @sourceArgs } catch { Stop-Refused 'REFERENCE_FRAME_ADMISSION_SOURCES_UNREADABLE' }
if (-not $sources.ok) { Stop-Refused ([string]$sources.reason) }
try { $table = ConvertFrom-DvVenueTableText $sources.tableText } catch { Stop-Refused 'VENUE_TABLE_INVALID' }
if ($null -eq $table.venues.PSObject.Properties[$Venue]) { Stop-Refused 'VENUE_UNKNOWN' }
$admission = Get-DvClipAdmission -ClipId $ClipId -Venue $Venue -Table $table -ConsentText ([string]$sources.consentText) -RepoRoot $RepoRoot
if (-not $admission.admitted) { Stop-Refused ([string]$admission.reason) }
$admissionMode = if ($OfflineTestMode) { 'offline-test' } else { 'production' }

# --- 2. the gate profile and the clip's start frame, from the spec COMMITTED at -ToolsCommit ----------------------------------------
# The committed gate spec is read the way the canonical loader reads it (tools/gates/output_budget.py load_json and validate_spec; adversary A2 and A3 on
# 70af5ced). ConvertFrom-Json is lenient where that loader refuses: it read 0170 as 120, kept the last of two duplicate keys, admitted comments and trailing
# commas, and PowerShell's property lookup found a key in any letter case. So the bytes are decoded as strict UTF-8 and parsed by System.Text.Json (RFC 8259:
# no leading zero, sign, comment, trailing comma, NaN or BOM); any object that holds two keys equal ignoring case is refused (the duplicate load_json refuses,
# and the case variant its exact-key checks refuse); the profile and the clip are the ONE object of the root's profiles / clips array whose id is that exact
# string; and every field is read by its exact name (ordinal) in its JSON type: startFrame a JSON integer in [0, 2147483647] (TryGetInt32 refuses 120.0 and 1e2,
# as is_int refuses a float), playbackProcessing and qualityMode JSON strings (checked ordinally / anchored at \z), disableLookAssist a JSON boolean.
# A receipt profile is refused, never recorded and dropped (header: RECEIPT PROFILES ARE REFUSED UNTIL THEY ARE SUPPORTED).
function Read-ReferenceFrameGateSpec([byte[]]$Bytes, [string]$ProfileId, [string]$ClipId) {
    $kind = [System.Text.Json.JsonValueKind]
    $document = $null
    # r15 (adversary r14 pass A1 on d9749c9e, and its class): EVERY STRING THE READER COMPARES IS DECODED FROM ITS RAW JSON TEXT, never by System.Text.Json's
    # decoder. A JSON string may escape a lone UTF-16 surrogate ("\uD800"); Python's loader keeps it (a str holds one), so it is canonical, while JsonProperty.Name
    # gives two different lone surrogates the same name (a false duplicate) and GetString, ValueEquals, NameEquals and TryGetProperty throw on one. The token
    # is the raw text between its quotes (the document has already parsed, so every escape in it is valid), and each escape is replaced by the one UTF-16 code
    # unit or character it names: two strings are the same exactly when Python's are (a surrogate pair is one code point there and the same two units here).
    function ConvertFrom-ReferenceFrameJsonStringToken([string]$Token) {
        $inner = $Token.Substring(1, $Token.Length - 2)
        if ($inner.IndexOf([char]0x5C) -lt 0) { return $inner }
        return [regex]::Replace($inner, '\\(?:u([0-9A-Fa-f]{4})|(.))', [System.Text.RegularExpressions.MatchEvaluator]{
            param($escape)
            if ($escape.Groups[1].Success) { return [string][char][Convert]::ToUInt16($escape.Groups[1].Value, 16) }
            $plain = [int][char]$escape.Groups[2].Value
            foreach ($pair in @(@(0x22, 0x22), @(0x5C, 0x5C), @(0x2F, 0x2F), @(0x62, 0x08), @(0x66, 0x0C), @(0x6E, 0x0A), @(0x72, 0x0D), @(0x74, 0x09))) {
                if ($plain -eq $pair[0]) { return [string][char]$pair[1] }
            }
            throw 'REFERENCE_FRAME_GATE_SPEC_ESCAPE_INVALID'
        })
    }
    try {
        # r14 (adversary r14 pass on da9ee82f A5): no depth limit narrower than the document itself. The default MaxDepth (64) refused canonical JSON the
        # canonical loader accepts (arrays nested 65 deep in a field the job does not read); a document cannot nest deeper than it has bytes, and the scan
        # below keeps an explicit list of open containers, not recursion.
        $jsonText = [Text.UTF8Encoding]::new($false, $true).GetString($Bytes)
        $documentOptions = [System.Text.Json.JsonDocumentOptions]::new()
        $documentOptions.MaxDepth = [Math]::Max(64, $Bytes.Length + 1)
        $document = [System.Text.Json.JsonDocument]::Parse($jsonText, $documentOptions)
        # The member names, read by ONE linear scan of the parsed text's tokens (a string, or a brace, bracket or comma; numbers and literals carry neither):
        # an EXACT duplicate key is refused anywhere (load_json's _pairs refuses it at every depth); a CASE VARIANT only in the root and in every row of its
        # profiles and clips arrays, where the canonical validator admits only its exact key set (exact_keys for the root and each profile, the allowed set for
        # each clip), so two keys equal ignoring case are never canonical there and the reader's ordinal lookups must not pick one of them. Deeper objects are
        # free-form for the canonical validator (r14, adversary r14 pass A2 on ec0bd66e: {"a":null,"A":null} inside clip evidenceStatus is canonical).
        # rowNames[table] holds, in document order, the names of each OBJECT row of the root's profiles / clips array (the receipt-key check below).
        $open = [System.Collections.Generic.List[hashtable]]::new()
        $rowNames = @{ profiles = [System.Collections.Generic.List[object]]::new(); clips = [System.Collections.Generic.List[object]]::new() }
        $expectName = $false
        foreach ($token in [regex]::Matches($jsonText, '"[^"\\]*(?:\\.[^"\\]*)*"|[{}\[\],]')) {
            $top = if ($open.Count -gt 0) { $open[$open.Count - 1] } else { $null }
            $first = [int]$token.Value[0]
            if ($first -eq 0x22) {
                if ($null -ne $top -and $top.isObject -and $expectName) {
                    $name = ConvertFrom-ReferenceFrameJsonStringToken $token.Value
                    if (-not $top.names.Add($name)) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' } }
                    if ($null -ne $top.caseless -and -not $top.caseless.Add($name)) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' } }
                    $top.last = $name
                    $expectName = $false
                }
            } elseif ($first -eq 0x7B) {
                $caseless = $null
                if ($null -eq $top -or (-not $top.isObject -and $null -ne $top.rowsOf)) {
                    $caseless = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
                    if ($null -ne $top) { $rowNames[$top.rowsOf].Add($caseless) }
                }
                $open.Add(@{ isObject = $true; names = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal); caseless = $caseless; last = $null })
                $expectName = $true
            } elseif ($first -eq 0x5B) {
                $rowsOf = $null
                if ($open.Count -eq 1 -and $top.isObject) {
                    foreach ($keyedTable in @('profiles', 'clips')) { if ([string]::Equals([string]$top.last, $keyedTable, [StringComparison]::Ordinal)) { $rowsOf = $keyedTable } }
                }
                $open.Add(@{ isObject = $false; rowsOf = $rowsOf })
                $expectName = $false
            } elseif ($first -eq 0x7D -or $first -eq 0x5D) {
                $open.RemoveAt($open.Count - 1)
                $expectName = $false
            } else {
                $expectName = $null -ne $top -and $top.isObject
            }
        }
        $root = $document.RootElement
        if ($root.ValueKind -ne $kind::Object) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' } }
        $selected = @{}
        foreach ($table in @(@('profiles', $ProfileId, 'REFERENCE_FRAME_GATE_PROFILE_UNKNOWN'), @('clips', $ClipId, 'REFERENCE_FRAME_CLIP_NOT_IN_GATE_SPEC'))) {
            $rows = New-Object System.Text.Json.JsonElement
            if (-not $root.TryGetProperty($table[0], [ref]$rows) -or $rows.ValueKind -ne $kind::Array) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' } }
            $objectIndex = -1
            $found = @(foreach ($row in $rows.EnumerateArray()) {
                if ($row.ValueKind -ne $kind::Object) { continue }
                $objectIndex++
                $id = New-Object System.Text.Json.JsonElement
                if ($row.TryGetProperty('id', [ref]$id) -and $id.ValueKind -eq $kind::String -and
                    [string]::Equals((ConvertFrom-ReferenceFrameJsonStringToken $id.GetRawText()), [string]$table[1], [StringComparison]::Ordinal)) { , @($row, $objectIndex) }
            })
            if ($found.Count -eq 0) { return [pscustomobject]@{ ok = $false; code = [string]$table[2] } }
            if ($found.Count -ne 1) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' } }
            $selected[$table[0]] = $found[0][0]
            # the profile's receipt check comes before the clip is selected, as it always has
            if ($table[0] -ceq 'profiles') {
                $profile = $found[0][0]
                $processing = New-Object System.Text.Json.JsonElement
                $hasProcessing = $profile.TryGetProperty('playbackProcessing', [ref]$processing) -and $processing.ValueKind -eq $kind::String
                $receiptKey = $rowNames['profiles'][$found[0][1]].Contains('receipt')
                if ($receiptKey -or ($hasProcessing -and [string]::Equals((ConvertFrom-ReferenceFrameJsonStringToken $processing.GetRawText()), 'receipt', [StringComparison]::Ordinal))) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_RECEIPT_PROFILE_UNSUPPORTED' } }
            }
        }
        $profile = $selected['profiles']
        $clip = $selected['clips']
        $field = New-Object System.Text.Json.JsonElement
        $startFrame = 0
        if (-not $clip.TryGetProperty('startFrame', [ref]$field) -or $field.ValueKind -ne $kind::Number -or -not $field.TryGetInt32([ref]$startFrame) -or $startFrame -lt 0) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_START_FRAME_INVALID' } }
        if (-not $profile.TryGetProperty('playbackProcessing', [ref]$field) -or $field.ValueKind -ne $kind::String) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_PROCESSING_INVALID' } }
        $processingValue = ConvertFrom-ReferenceFrameJsonStringToken $field.GetRawText()
        if (-not (Test-ReferenceFrameOrdinalMember $processingValue @('', 'auto', 'subset'))) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_PROCESSING_INVALID' } }
        if (-not $profile.TryGetProperty('qualityMode', [ref]$field) -or $field.ValueKind -ne $kind::String) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_QUALITY_MODE_INVALID' } }
        $qualityValue = ConvertFrom-ReferenceFrameJsonStringToken $field.GetRawText()
        if ($qualityValue -cnotmatch '^[0-9]{0,2}\z') { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_QUALITY_MODE_INVALID' } }
        if (-not $profile.TryGetProperty('disableLookAssist', [ref]$field) -or ($field.ValueKind -ne $kind::True -and $field.ValueKind -ne $kind::False)) { return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_LOOK_ASSIST_INVALID' } }
        return [pscustomobject]@{ ok = $true; code = ''; startFrame = [int]$startFrame; processing = [string]$processingValue; qualityMode = [string]$qualityValue; disableLookAssist = ($field.ValueKind -eq $kind::True) }
    } catch {
        return [pscustomobject]@{ ok = $false; code = 'REFERENCE_FRAME_GATE_SPEC_INVALID' }
    } finally {
        if ($null -ne $document) { $document.Dispose() }
    }
}
# A Python 3 interpreter: python.exe when it is Python 3, else the py launcher with -3. Returns @(exe, args...).
function Resolve-ReferenceFramePython {
    # applications only (header: GIT IS AN APPLICATION): a caller's function or alias named python.exe is never run
    $python = Get-Command python.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -ne $python) {
        # a python.exe that cannot start is not Python 3 (header: EVERY PROCESS THIS GENERATOR STARTS FAILS TYPED)
        # EVERY PYTHON THIS GENERATOR STARTS RUNS ISOLATED (adversary pass-13 A2 on c13b81b9): -I ignores every PYTHON* variable and the user site, so a
        # sitecustomize.py on the caller's PYTHONPATH (which set GIT_TRACE for the resolver's git) never runs; -B writes no bytecode. The version check, the git
        # probe, the validator and the resolver all start this way.
        # -S too (adversary pass-14 A2 on 9a632fbb): -I leaves site initialisation on, so a sitecustomize.py in the interpreter's OWN site-packages (a virtual
        # environment first on PATH) aborted the validator and a valid spec was refused. -S imports no site module: no sitecustomize, no site-packages. The
        # validator and the resolver use the standard library only, and the resolver puts its own directory on sys.path itself.
        $majorExit = -1
        try { $major = @(& $python.Source -I -B -S -c 'import sys; print(sys.version_info[0])' 2>$null); $majorExit = $LASTEXITCODE } catch { $major = @() }
        if ($majorExit -eq 0 -and $major.Count -eq 1 -and $major[0] -eq '3') { return @($python.Source) }
    }
    $launcher = Get-Command py.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -eq $launcher) { Stop-Refused 'REFERENCE_FRAME_NO_PYTHON' }
    # THE LAUNCHER IS ASKED ONCE (adversary pass-16 A5 on e538cbe1): `py -3` re-reads its selection (PY_PYTHON3, PY_PYTHON, py.ini, the registered installs)
    # every time it starts, so a probe, a validator and a resolver each started through it could run three interpreters. It is started ONCE, isolated like
    # every other Python here, to print the interpreter it selects (sys.executable); every Python step then runs that file. An answer that is not exactly one
    # absolute path of an existing file is no Python (fail closed).
    # The path is printed as the HEX of its UTF-8 bytes (adversary pass-17 A4 on 5cdbc92f): native output is decoded with the console's code page, so a path
    # under C:\Users\José\ came back as another path and a working Python was refused. Hex is ASCII in every code page; a path that is not valid UTF-8 (a lone
    # surrogate) makes the interpreter fail, which is the refusal.
    $selected = @()
    $selectedExit = -1
    try { $selected = @(& $launcher.Source -3 -I -B -S -c "import sys; print(sys.executable.encode('utf-8').hex())" 2>$null); $selectedExit = $LASTEXITCODE } catch { $selected = @() }
    $selectedPath = ''
    if ($selectedExit -eq 0 -and $selected.Count -eq 1 -and ([string]$selected[0]) -cmatch '^(?:[0-9a-f]{2})+\z') {
        try { $selectedPath = [Text.UTF8Encoding]::new($false, $true).GetString([Convert]::FromHexString([string]$selected[0])) } catch { $selectedPath = '' }
    }
    if ([string]::IsNullOrEmpty($selectedPath) -or -not [IO.Path]::IsPathFullyQualified($selectedPath) -or -not [IO.File]::Exists($selectedPath)) { Stop-Refused 'REFERENCE_FRAME_NO_PYTHON' }
    return @($selectedPath)
}

# git's own object id of a blob holding exactly these bytes: sha1 over the header 'blob <decimal length>' NUL, then the bytes. Equal to the id the commit's tree
# names = these bytes ARE the committed blob (the repository's object format is SHA-1: Resolve-AttrCudaCommittedBlobId accepts only a 40-hex id).
function Get-ReferenceFrameGitBlobId([byte[]]$Bytes) {
    if ($null -eq $Bytes) { $Bytes = [byte[]]::new(0) }
    $header = [Text.Encoding]::ASCII.GetBytes("blob $($Bytes.Length)`0")
    $object = [byte[]]::new($header.Length + $Bytes.Length)
    [Array]::Copy($header, 0, $object, 0, $header.Length)
    [Array]::Copy($Bytes, 0, $object, $header.Length, $Bytes.Length)
    return [Convert]::ToHexString([Security.Cryptography.SHA1]::HashData($object)).ToLowerInvariant()
}

# ONE READ, PROVEN, THEN MEMORY ONLY (adversary A3 on cc0944cb). A committed blob reaches this generator through a temp file (Save-AttrCudaCommittedBlobBytes
# streams git's raw stdout into it), and a pathname can be rewritten between any two reads of it: the spec used to be hashed there, re-read by PowerShell, and
# reopened by Python, so three reads could see three contents. Each blob is now read ONCE into memory, those bytes are proven to BE the committed blob (their git
# object id equals the id the commit's tree names), and everything after -- the sha256 the job records, the reader, the canonical validator, the bundle's text
# check and its base64 -- uses only those bytes. A file the proof fails on (rewritten, or not the blob at all) is refused, typed.
# The WHOLE spec must then pass the canonical validator itself (adversary A2 on 11337b8f): the reader above reads only the fields this job uses, so a spec
# validate_spec refuses for a field the job does not read (wb_locked.expectedQualityMode 2 beside qualityMode '1') was emitted under that spec's hash. The
# validator is this checkout's tools/gates/output_budget.py (load_json + validate_spec), handed the proven bytes on STDIN (base64; load_json reads its
# argument's read_bytes(), so it is given an object whose read_bytes() returns them) and run with -B, so the import writes no bytecode into this checkout
# (adversary A6 on cc0944cb); any refusal is REFERENCE_FRAME_GATE_SPEC_INVALID. The reader runs first, so each field keeps its own typed code.
# The validator is the CURRENT SOURCE of that exact file (adversary pass-10 A3 on 24c6bc6d): `import output_budget` after putting the gates directory on sys.path
# took a sibling tools/gates/output_budget/ package over the file (a package wins the search), and refused the valid spec. With no directory on sys.path (-I adds
# none), a sibling file can no longer shadow a module the validator imports either (a tools/gates/json.py, say). The source bytes are read and compiled in the
# child, never loaded through an import loader (adversary pass-11 A1 on 34c6ac66: a loader runs a __pycache__ .pyc whose recorded source size and mtime match,
# so a stale .pyc of other code judged the spec; -B only stops writing one).
$canonicalValidator = Join-Path $PSScriptRoot '..\..\gates\output_budget.py'
if (-not (Test-Path -LiteralPath $canonicalValidator -PathType Leaf)) { Stop-Refused 'REFERENCE_FRAME_GATE_VALIDATOR_MISSING' }
try { $canonicalValidator = (Resolve-Path -LiteralPath $canonicalValidator).Path } catch { Stop-Refused 'REFERENCE_FRAME_GATE_VALIDATOR_MISSING' }
$specRelativePath = 'tools/gates/output-budget.json'
$specBytes = $null
$specBlob = $null
$specTemp = Join-Path ([IO.Path]::GetTempPath()) "refframe-spec-$([Guid]::NewGuid().ToString('N')).tmp"
try {
    try {
        $specBlob = Resolve-AttrCudaCommittedBlobId -RepoRoot $RepoRoot -Commit $ToolsCommit -RepoRelativePath $specRelativePath
        [void](Save-AttrCudaCommittedBlobBytes -RepoRoot $RepoRoot -BlobId $specBlob -Destination $specTemp)
        $specBytes = [IO.File]::ReadAllBytes($specTemp)
    } catch {
        Stop-Refused 'REFERENCE_FRAME_GATE_SPEC_UNRESOLVED'
    }
} finally {
    if (Test-Path -LiteralPath $specTemp) { Remove-Item -LiteralPath $specTemp -Force -ErrorAction SilentlyContinue }
}
if (-not [string]::Equals((Get-ReferenceFrameGitBlobId -Bytes $specBytes), [string]$specBlob, [StringComparison]::Ordinal)) { Stop-Refused 'REFERENCE_FRAME_GATE_SPEC_UNRESOLVED' }
$specSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($specBytes)).ToLowerInvariant()
$gateSpec = Read-ReferenceFrameGateSpec -Bytes $specBytes -ProfileId $GateProfile -ClipId $ClipId
if (-not $gateSpec.ok) { Stop-Refused ([string]$gateSpec.code) }
$pythonCommand = @(Resolve-ReferenceFramePython)
$pythonArgs = @($pythonCommand | Select-Object -Skip 1)
# The git the Python resolver starts (subprocess.Popen(['git', ...]): CreateProcess from python.exe, whose own directory is searched first) must know
# --no-lazy-fetch too (header of Assert-ReferenceFrameGitNoLazyFetch). Run through the interpreter the resolver uses, before any Python step.
function Assert-ReferenceFramePythonGitNoLazyFetch([string[]]$Command) {
    $exit = -1
    $probeArgs = @($Command | Select-Object -Skip 1)
    try {
        $null = & $Command[0] @probeArgs '-I' '-B' '-S' '-c' "import subprocess, sys; sys.exit(subprocess.run(['git', '--no-lazy-fetch', 'version'], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode)" 2>&1
        $exit = $LASTEXITCODE
    } catch { $exit = -1 }
    if ($exit -ne 0) { Stop-Refused 'REFERENCE_FRAME_GIT_NO_LAZY_FETCH_UNSUPPORTED' }
}
Assert-ReferenceFramePythonGitNoLazyFetch -Command $pythonCommand
# PowerShell encodes text piped to a native command with $OutputEncoding, which the calling session can set to anything (adversary A3 on dfa94523: UTF-16 made the
# valid spec unreadable). Base64 is ASCII, so the pipe is pinned to ASCII here, in this script's scope, and Python reads the raw stdin bytes.
$OutputEncoding = [Text.ASCIIEncoding]::new()
$validatorExit = -1
try {
    [void]([Convert]::ToBase64String($specBytes) | & $pythonCommand[0] @pythonArgs '-I' '-B' '-S' '-c' "import sys, base64, types; p = sys.argv[1]; o = types.ModuleType('output_budget'); o.__file__ = p; sys.modules['output_budget'] = o; f = open(p, 'rb'); c = f.read(); f.close(); exec(compile(c, p, 'exec', dont_inherit=True), o.__dict__); d = base64.b64decode(sys.stdin.buffer.read().strip(), validate=True); B = type('B', (), {'read_bytes': lambda s: d, '__str__': lambda s: 'committed spec'}); o.validate_spec(o.load_json(B()))" $canonicalValidator 2>&1)
    $validatorExit = $LASTEXITCODE
} catch { $validatorExit = -1 }   # the validator could not start (header: EVERY PROCESS THIS GENERATOR STARTS FAILS TYPED)
if ($validatorExit -ne 0) { Stop-Refused 'REFERENCE_FRAME_GATE_SPEC_INVALID' }

$gateStartFrame = [int]$gateSpec.startFrame
$gateProcessing = [string]$gateSpec.processing
$gateQualityMode = [string]$gateSpec.qualityMode
$disableLookAssistLiteral = if ($gateSpec.disableLookAssist) { '$true' } else { '$false' }

# --- 3. the clip's parts, by id (generator-side only; no path is printed) -----------------------------------------------------------
# Mirrors playback-attr-3-cuda-job.ps1 Resolve-AttrCudaOwnerClipParts: the resolver is a CHILD PROCESS that writes paths only into a
# private --emit-json temp file; this generator reads it in-process and deletes it. Each part's path travels as base64 from here on.
# PYTHON IS RESOLVED ONCE (adversary pass-14 A3 on 9a632fbb): a second lookup here let a PATH changed after the git probe (from another runspace of the process)
# launch another interpreter beside an unprobed git. The resolver runs the interpreter the probe and the validator ran ($pythonCommand, resolved above to an
# absolute path). A fetch stays impossible for any git all the same (GIT_ALLOW_PROTOCOL in the git environment, adversary pass-13 A3).
function Resolve-ReferenceFrameClipParts([string]$Id, [string[]]$Python) {
    $resolverPath = Join-Path $PSScriptRoot '..\..\gates\resolve_consented_clip.py'
    if (-not (Test-Path -LiteralPath $resolverPath -PathType Leaf)) { Stop-Refused 'REFERENCE_FRAME_CLIP_RESOLVER_MISSING' }
    try { $resolverPath = (Resolve-Path -LiteralPath $resolverPath).Path } catch { Stop-Refused 'REFERENCE_FRAME_CLIP_RESOLVER_MISSING' }
    if (@($Python).Count -eq 0 -or [string]::IsNullOrWhiteSpace([string]$Python[0])) { Stop-Refused 'REFERENCE_FRAME_NO_PYTHON' }
    $pyExe = $Python[0]
    $pyArgs = @($Python | Select-Object -Skip 1)
    $emitPath = Join-Path ([IO.Path]::GetTempPath()) "refframe-clip-$([Guid]::NewGuid().ToString('N')).json"
    $resolved = $null
    try {
        # a resolver that cannot start, or an emit file that cannot be read or parsed, is the same typed refusal as a non-zero exit (header: EVERY PROCESS
        # THIS GENERATOR STARTS FAILS TYPED); exit (Stop-Refused) is never caught by a catch, so the typed refusals inside keep their code
        $resolverExit = -1
        # isolated like the probe that proved its git (Resolve-ReferenceFramePython: EVERY PYTHON THIS GENERATOR STARTS RUNS ISOLATED); the resolver puts its own
        # directory on sys.path itself, so -I and -S change nothing it imports
        try { [void](& $pyExe @pyArgs '-I' '-B' '-S' $resolverPath '--clip-id' $Id '--repo-root' $RepoRoot '--emit-json' $emitPath 2>&1); $resolverExit = $LASTEXITCODE } catch { $resolverExit = -1 }
        if ($resolverExit -ne 0 -or -not (Test-Path -LiteralPath $emitPath -PathType Leaf)) { Stop-Refused 'REFERENCE_FRAME_CLIP_RESOLVE_REFUSED' }
        try { $resolved = [Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($emitPath)) | ConvertFrom-Json } catch { $resolved = $null }
        if ($null -eq $resolved) { Stop-Refused 'REFERENCE_FRAME_CLIP_RESOLVE_REFUSED' }
    } finally {
        if (Test-Path -LiteralPath $emitPath) { Remove-Item -LiteralPath $emitPath -Force -ErrorAction SilentlyContinue }
    }
    if ([string]$resolved.clipId -cne $Id -or @($resolved.parts).Count -eq 0) { Stop-Refused 'REFERENCE_FRAME_CLIP_RESOLVE_REFUSED' }
    $pathPattern = '^[A-Za-z]:(?:/[A-Za-z0-9_.-]+)+$'
    @(@($resolved.parts) | Sort-Object { [int]$_.index } | ForEach-Object {
        $sha = ([string]$_.sha256).ToLowerInvariant()
        if (([string]$_.path) -notmatch $pathPattern -or $sha -notmatch '^[0-9a-f]{64}$') { Stop-Refused 'REFERENCE_FRAME_CLIP_PART_INVALID' }
        [ordered]@{ index = [int]$_.index; pathBase64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes([string]$_.path)); length = [int64]$_.length; sha256 = $sha }
    })
}
$ownerParts = @(Resolve-ReferenceFrameClipParts -Id $ClipId -Python $pythonCommand)
$ownerPartsJson = ConvertTo-Json -InputObject @($ownerParts) -Compress -Depth 5

# --- 4. the hash-pinned bundle: the capture script's pinned closure, as COMMITTED at -ToolsCommit --------------------------------------
$CaptureClosure = @(
    'tools/profiling/capture-reference-frame.ps1',
    'tools/profiling/gui-smoke-length-gate.ps1'
)
# A closure file the tooling commit names but this repository cannot read (adversary pass-12 A1 on 5f2bb0c2: a partial clone missing the blob, which git no longer
# fetches) is a typed refusal, never an untyped error out of the module.
$closure = $null
try { $closure = @(Resolve-AttrCudaSmokeRunnerClosure -RepoRoot $RepoRoot -Commit $ToolsCommit -RepoRelativePaths $CaptureClosure) } catch { $closure = $null }
if ($null -eq $closure -or $closure.Count -ne $CaptureClosure.Count) { Stop-Refused 'REFERENCE_FRAME_TOOLING_BUNDLE_UNRESOLVED' }

function ConvertTo-ReferenceFramePsLiteral([string]$Value) { "'" + $Value.Replace("'", "''") + "'" }

# The capture script must DECLARE, and BIND, EVERY argument the job passes. The job passes the same eleven every time (header: 'off' SETS THE RECON OFF; and
# adversary A2 on cc0944cb: a value the job records is never left to the capture's default): -Exe, -Clip, -OutDir (venue paths), -Commit, -ProfileId, -Seconds,
# -StartFrame, -PresentedFrames, -DisableLookAssist:$true|$false, -PlaybackProcessing (even ''), and -ExtraEnv.
# The script is read by the PowerShell parser, never by a text match (adversary A1 on 70af5ced: a regex over the raw text matched a comment
# '# Former parameter: [hashtable]$ExtraEnv', so a job was emitted whose -ExtraEnv would not bind). A script that does not parse is refused too.
# Names compare case-insensitively, as parameter binding does. The check runs no tooling code, so it admits only what it can decide from the parsed text
# (adversary A3 on 11337b8f, a ValidateScript; adversary A1 on cc0944cb, a ValidateRange on -Seconds and an alias colliding with -ExtraEnv):
#  - the param block: no dynamicparam block, and no attribute but a bare [CmdletBinding()];
#  - every declared parameter: no [Alias] (an alias can collide with any name the job passes), and no name of a common parameter or its alias;
#  - each of the eleven: declared exactly once, with exactly one type constraint, of the type the job hands it; besides it only [Parameter()] whose one
#    named argument may be Mandatory (not when the job's value is ''), [ValidateRange(<int>, <int>)] holding the job's value (the int arguments), and
#    [ValidateSet('<string>', ...)] holding the job's value exactly (-Commit, -ProfileId, -PlaybackProcessing); the three venue paths admit no validation;
#  - every other parameter (adversary A1 on dfa94523: binding builds its metadata and converts its default too): at most one type constraint, resolving to a
#    plain value type; a default that is a constant (a number, a string with no expansion, $true / $false / $null, @{}) converting to that type; and no
#    attribute but a well-formed ValidateSet / ValidateRange (no [Parameter]: a mandatory one the job never passes stops binding). Its value otherwise is
#    the capture script's own, which the bundle digest in the job's identity pins;
#  - on every parameter: at most one attribute of each kind (two [Parameter] attributes stop the binding), and a ValidateRange whose bounds are in order.
# The value of a constant default expression, or ok = $false for anything PowerShell would have to RUN: a number (signed), a string with no expansion,
# $true / $false / $null, or an empty hashtable.
function Get-ReferenceFrameConstantValue($Expression) {
    if ($Expression -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $Expression -is [System.Management.Automation.Language.ConstantExpressionAst]) {
        return [pscustomobject]@{ ok = $true; value = $Expression.Value }
    }
    if ($Expression -is [System.Management.Automation.Language.UnaryExpressionAst] -and $Expression.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Minus -and
        $Expression.Child -is [System.Management.Automation.Language.ConstantExpressionAst] -and $Expression.Child -isnot [System.Management.Automation.Language.StringConstantExpressionAst] -and
        ($Expression.Child.Value -is [int] -or $Expression.Child.Value -is [long] -or $Expression.Child.Value -is [double])) {
        return [pscustomobject]@{ ok = $true; value = (-$Expression.Child.Value) }
    }
    if ($Expression -is [System.Management.Automation.Language.VariableExpressionAst]) {
        foreach ($constant in @(@('true', $true), @('false', $false), @('null', $null))) {
            if ([string]::Equals($Expression.VariablePath.UserPath, [string]$constant[0], [StringComparison]::OrdinalIgnoreCase)) { return [pscustomobject]@{ ok = $true; value = $constant[1] } }
        }
    }
    if ($Expression -is [System.Management.Automation.Language.HashtableAst] -and @($Expression.KeyValuePairs).Count -eq 0) { return [pscustomobject]@{ ok = $true; value = @{} } }
    return [pscustomobject]@{ ok = $false; value = $null }
}
# A type or attribute NAME AS WRITTEN, mapped by an exact table to the type a FRESH pwsh resolves it to, or $null (adversary pass-12 A3 on 5f2bb0c2). The name is never
# resolved here: resolution consults this process's type accelerators, which a caller that runs the generator with & can extend (TypeAccelerators.Add), so
# [ReferenceFrameInt] resolved to Int32 here and to nothing in the venue's fresh pwsh, where the capture then failed before its body. Every spelling below
# resolves alike in any pwsh (a built-in accelerator, a System. or full name); the comparison ignores case, as PowerShell's does. -Attribute selects the
# attribute table (CmdletBinding, Parameter, ValidateSet, ValidateRange; with or without the Attribute suffix and the namespace).
function Get-ReferenceFrameNamedType($TypeName, [switch]$Attribute) {
    if ($null -eq $TypeName) { return $null }
    if ($Attribute) {
        $table = @(foreach ($kind in @(@([System.Management.Automation.CmdletBindingAttribute], 'CmdletBinding'), @([System.Management.Automation.ParameterAttribute], 'Parameter'),
                                        @([System.Management.Automation.ValidateSetAttribute], 'ValidateSet'), @([System.Management.Automation.ValidateRangeAttribute], 'ValidateRange'))) {
            , @($kind[0], $kind[1], "$($kind[1])Attribute", "System.Management.Automation.$($kind[1])", "System.Management.Automation.$($kind[1])Attribute")
        })
    } else {
        $table = @(@([string], 'string', 'System.String'), @([int], 'int', 'int32', 'System.Int32'), @([long], 'long', 'int64', 'System.Int64'), @([double], 'double', 'System.Double'),
                   @([bool], 'bool', 'System.Boolean'), @([switch], 'switch', 'System.Management.Automation.SwitchParameter'), @([hashtable], 'hashtable', 'System.Collections.Hashtable'),
                   @([string[]], 'string[]', 'System.String[]'), @([int[]], 'int[]', 'int32[]', 'System.Int32[]'))
    }
    $written = [string]$TypeName.FullName
    foreach ($row in $table) {
        foreach ($spelling in @($row | Select-Object -Skip 1)) { if ([string]::Equals($written, [string]$spelling, [StringComparison]::OrdinalIgnoreCase)) { return $row[0] } }
    }
    return $null
}
# -OtherCallArguments (r15, adversary r15 pass A1 on eabe7234) replaces the eleven with another call's arguments, in the same (name, type, value) rows: the guard
# the off job calls (Test-ReferenceFrameParentEnvironmentGuard) is judged by these same rules, not by a weaker copy of them.
function Test-ReferenceFrameCaptureParameters([string]$Text, [int]$StartFrame, [string]$PlaybackProcessing, [int]$Seconds, [int]$PresentedFrames, [string]$Commit, [string]$ProfileId, [object[]]$OtherCallArguments = $null) {
    $parseTokens = $null
    $parseErrors = $null
    $scriptAst = [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$parseTokens, [ref]$parseErrors)
    if (@($parseErrors).Count -ne 0 -or $null -eq $scriptAst.ParamBlock -or $null -ne $scriptAst.DynamicParamBlock) { return $false }
    # a class or enum the script defines can take a name in the table above (class Hashtable { }), so a script that defines one is not admitted
    if (@($scriptAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.TypeDefinitionAst] }, $true)).Count -ne 0) { return $false }
    # adversary A2 on 43b899b6: a #Requires line (a version, edition, module, assembly, administrator) or a using statement is checked by PowerShell BEFORE the
    # parameters bind, against the venue's host, which this check cannot see: the script would refuse to start. Neither is admitted.
    if ($null -ne $scriptAst.ScriptRequirements -or @($scriptAst.UsingStatements).Count -ne 0) { return $false }
    # an attribute is judged by the type PowerShell resolves it to (so [Alias()], [AliasAttribute()] and [System.Management.Automation.Alias()] are one), and
    # one that resolves to no type is refused: the script would not even start
    foreach ($attribute in @($scriptAst.ParamBlock.Attributes)) {
        if ($attribute -isnot [System.Management.Automation.Language.AttributeAst] -or (Get-ReferenceFrameNamedType $attribute.TypeName -Attribute) -ne [System.Management.Automation.CmdletBindingAttribute] -or
            @($attribute.PositionalArguments).Count -ne 0 -or @($attribute.NamedArguments).Count -ne 0) { return $false }
    }
    # name, the type the job hands it, the value it hands it ($null = known only on the venue, or a switch / hashtable with no validation to judge)
    $passed = @(@('Exe', [string], $null), @('Clip', [string], $null), @('OutDir', [string], $null), @('Commit', [string], $Commit), @('ProfileId', [string], $ProfileId),
                @('Seconds', [int], $Seconds), @('StartFrame', [int], $StartFrame), @('PresentedFrames', [int], $PresentedFrames), @('DisableLookAssist', [switch], $null),
                @('PlaybackProcessing', [string], $PlaybackProcessing), @('ExtraEnv', [hashtable], $null))
    if ($null -ne $OtherCallArguments) { $passed = $OtherCallArguments }
    $common = @('Verbose', 'Debug', 'ErrorAction', 'WarningAction', 'InformationAction', 'ProgressAction', 'ErrorVariable', 'WarningVariable', 'InformationVariable',
                'OutVariable', 'OutBuffer', 'PipelineVariable', 'WhatIf', 'Confirm', 'vb', 'db', 'ea', 'wa', 'infa', 'proga', 'ev', 'wv', 'iv', 'ov', 'ob', 'pv', 'wi', 'cf')
    $declared = @($scriptAst.ParamBlock.Parameters)
    # adversary A4 on ecf8ffd5: a parameter named like a read-only, constant or automatic variable ($PID, $Host, $PSVersionTable, $args, $MyInvocation, ...)
    # stops binding (VariableNotWritable). Refused: every read-only or constant variable of a FRESH runspace (read here, not from this session, whose own
    # variables may differ), the automatic variables PowerShell sets per scope, and any name that is not a plain identifier. A runspace that lists no $PID
    # could not be read, and refuses everything.
    $fresh = [powershell]::Create()
    try {
        $reservedNames = @($fresh.AddCommand('Get-Variable').Invoke() | Where-Object {
            ($_.Options -band ([System.Management.Automation.ScopedItemOptions]::ReadOnly -bor [System.Management.Automation.ScopedItemOptions]::Constant)) -ne 0 } | ForEach-Object { [string]$_.Name })
    } catch { $reservedNames = @() } finally { $fresh.Dispose() }
    if (@($reservedNames | Where-Object { [string]::Equals($_, 'PID', [StringComparison]::OrdinalIgnoreCase) }).Count -ne 1) { return $false }
    $reservedNames += @('args', 'input', 'this', '_', 'PSItem', 'MyInvocation', 'PSBoundParameters', 'PSScriptRoot', 'PSCommandPath', 'ExecutionContext', 'Error',
                        'Matches', 'LASTEXITCODE', 'PSCmdlet', 'foreach', 'switch', 'StackTrace', 'Event', 'EventArgs', 'EventSubscriber', 'Sender', 'PSDebugContext',
                        'PSSenderInfo', 'Host', 'PID', 'PSVersionTable', 'PSHOME', 'HOME', 'ShellId', 'PSEdition', 'IsWindows', 'IsLinux', 'IsMacOS', 'IsCoreCLR',
                        'true', 'false', 'null', 'NestedPromptLevel', 'PWD', 'PROFILE', 'PSCulture', 'PSUICulture', 'ConsoleFileName')
    foreach ($parameter in $declared) {
        $parameterName = [string]$parameter.Name.VariablePath.UserPath
        if ($parameterName -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*\z') { return $false }
        if (@($reservedNames | Where-Object { [string]::Equals($_, $parameterName, [StringComparison]::OrdinalIgnoreCase) }).Count -ne 0) { return $false }
    }
    foreach ($needed in $passed) {
        if (@($declared | Where-Object { [string]::Equals($_.Name.VariablePath.UserPath, [string]$needed[0], [StringComparison]::OrdinalIgnoreCase) }).Count -ne 1) { return $false }
    }
    foreach ($parameter in $declared) {
        $name = [string]$parameter.Name.VariablePath.UserPath
        if (@($common | Where-Object { [string]::Equals($_, $name, [StringComparison]::OrdinalIgnoreCase) }).Count -ne 0) { return $false }
        $needed = $null
        foreach ($candidate in $passed) { if ([string]::Equals([string]$candidate[0], $name, [StringComparison]::OrdinalIgnoreCase)) { $needed = $candidate } }
        $typeConstraints = @($parameter.Attributes | Where-Object { $_ -is [System.Management.Automation.Language.TypeConstraintAst] })
        $attributes = @($parameter.Attributes | Where-Object { $_ -isnot [System.Management.Automation.Language.TypeConstraintAst] })
        if ($null -ne $needed -and ($typeConstraints.Count -ne 1 -or (Get-ReferenceFrameNamedType $typeConstraints[0].TypeName) -ne $needed[1])) { return $false }
        # adversary A1 on dfa94523: binding builds EVERY parameter's metadata and converts every unbound default, so a parameter the job never passes can stop it
        # too. Its type must resolve (to a plain value type), and its default must be a constant that converts to that type (a default is code PowerShell runs).
        if ($null -eq $needed) {
            if ($typeConstraints.Count -gt 1) { return $false }
            $declaredType = $null
            if ($typeConstraints.Count -eq 1) {
                $declaredType = Get-ReferenceFrameNamedType $typeConstraints[0].TypeName
                if ($null -eq $declaredType) { return $false }
            }
            if ($null -ne $parameter.DefaultValue) {
                $default = Get-ReferenceFrameConstantValue $parameter.DefaultValue
                if (-not $default.ok) { return $false }
                if ($null -ne $declaredType) {
                    # adversary A3 on ecf8ffd5: a default is judged by the kind of value BINDING accepts for the type, from an exact table, never by a general
                    # conversion ([bool]'false' converts to $true, while binding raises ParameterArgumentTransformationError): a string only to [string] /
                    # [string[]], $true / $false only to [bool] / [switch], a number (int, long, double) only to [int] / [long] / [double] / [int[]] and only
                    # when it fits, @{} only to [hashtable], and $null to no typed parameter. The differential test against binding itself pins the table.
                    $defaultValue = $default.value
                    if ($null -eq $defaultValue) { return $false }
                    $defaultIsNumber = $defaultValue -is [int] -or $defaultValue -is [long] -or $defaultValue -is [double]
                    $defaultFits = if ($declaredType -eq [string] -or $declaredType -eq [string[]]) { $defaultValue -is [string] }
                                   elseif ($declaredType -eq [bool] -or $declaredType -eq [switch]) { $defaultValue -is [bool] }
                                   elseif ($declaredType -eq [hashtable]) { $defaultValue -is [hashtable] }
                                   else { $defaultIsNumber }
                    if (-not $defaultFits) { return $false }
                    try { [void][System.Management.Automation.LanguagePrimitives]::ConvertTo($defaultValue, $declaredType) } catch { return $false }
                }
            }
        }
        $kinds = [System.Collections.Generic.List[type]]::new()
        foreach ($attribute in $attributes) {
            if ($attribute -isnot [System.Management.Automation.Language.AttributeAst]) { return $false }
            $kind = Get-ReferenceFrameNamedType $attribute.TypeName -Attribute
            if ($null -eq $kind) { return $false }
            # one attribute of each kind (adversary A1 on dfa94523: two [Parameter] attributes in one set stop the binding)
            if ($kinds.Contains($kind)) { return $false }
            $kinds.Add($kind)
            $arguments = @($attribute.PositionalArguments)
            if ($null -eq $needed) {
                # a parameter the job never passes: its validation never runs (PowerShell does not validate a default), but the attribute is still CONSTRUCTED,
                # so only a well-formed ValidateSet / ValidateRange is admitted, and no [Parameter] (a mandatory one the job never passes stops binding)
                if (@($attribute.NamedArguments).Count -ne 0) { return $false }
                if ($kind -eq [System.Management.Automation.ValidateSetAttribute]) {
                    if ($arguments.Count -eq 0) { return $false }
                    foreach ($member in $arguments) { if ($member -isnot [System.Management.Automation.Language.StringConstantExpressionAst]) { return $false } }
                } elseif ($kind -eq [System.Management.Automation.ValidateRangeAttribute]) {
                    if ($arguments.Count -ne 2) { return $false }
                    foreach ($bound in $arguments) { if ($bound -isnot [System.Management.Automation.Language.ConstantExpressionAst] -or $bound.Value -isnot [int]) { return $false } }
                    if ($arguments[0].Value -gt $arguments[1].Value) { return $false }
                } else {
                    return $false
                }
                continue
            }
            $value = $needed[2]
            if ($kind -eq [System.Management.Automation.ParameterAttribute]) {
                if ($arguments.Count -ne 0) { return $false }
                foreach ($named in @($attribute.NamedArguments)) {
                    if (-not [string]::Equals($named.ArgumentName, 'Mandatory', [StringComparison]::OrdinalIgnoreCase)) { return $false }
                    $isTrue = $named.ExpressionOmitted -or ($named.Argument -is [System.Management.Automation.Language.VariableExpressionAst] -and [string]::Equals($named.Argument.VariablePath.UserPath, 'true', [StringComparison]::OrdinalIgnoreCase))
                    $isFalse = $named.Argument -is [System.Management.Automation.Language.VariableExpressionAst] -and [string]::Equals($named.Argument.VariablePath.UserPath, 'false', [StringComparison]::OrdinalIgnoreCase)
                    if (-not ($isTrue -or $isFalse)) { return $false }
                    if ($isTrue -and $value -is [string] -and $value -eq '') { return $false }
                }
                continue
            }
            if (@($attribute.NamedArguments).Count -ne 0) { return $false }
            if ($kind -eq [System.Management.Automation.ValidateRangeAttribute] -and $needed[1] -eq [int]) {
                if ($arguments.Count -ne 2) { return $false }
                foreach ($bound in $arguments) { if ($bound -isnot [System.Management.Automation.Language.ConstantExpressionAst] -or $bound.Value -isnot [int]) { return $false } }
                if ($arguments[0].Value -gt $arguments[1].Value -or [int]$value -lt $arguments[0].Value -or [int]$value -gt $arguments[1].Value) { return $false }
            } elseif ($kind -eq [System.Management.Automation.ValidateSetAttribute] -and $needed[1] -eq [string] -and $null -ne $value) {
                if ($arguments.Count -eq 0) { return $false }
                foreach ($member in $arguments) { if ($member -isnot [System.Management.Automation.Language.StringConstantExpressionAst]) { return $false } }
                if (@($arguments | Where-Object { [string]::Equals($_.Value, [string]$value, [StringComparison]::Ordinal) }).Count -eq 0) { return $false }
            } else {
                return $false
            }
        }
    }
    return $true
}
# r15 (adversary r14 pass A3 on ec0bd66e): the job dot-sources the bundle's gui-smoke-length-gate.ps1 and calls Test-GuiSmokeParentEnvironment -Environment <the
# scrubbed names and values> in its own process, so the tooling commit must declare that guard in a form that call binds to; one that renamed it (or its
# parameter) made the job fail at captureSetup (227) on a venue. Read by the parser, like the capture's parameters, never run: the script parses with no
# error; exactly one function of that name (compared ignoring case, as command lookup does), at the script's top level; no dynamicparam block; and its
# parameters pass EVERY rule the capture's parameters pass (Test-ReferenceFrameCaptureParameters, with the one argument the job hands it, -Environment, a
# [hashtable] whose value is known only on the venue): r15, adversary r15 pass A1 on eabe7234, a [ValidateScript()] on -Environment was admitted and refused
# the job's one-entry table at binding (227). So -Environment has exactly one type constraint, [hashtable], and besides it only [Parameter()] (Mandatory or
# not); every other parameter is optional with a constant default and no attribute but a well-formed ValidateSet / ValidateRange.
# A VALUE A TOP-LEVEL ASSIGNMENT OF THE GATE SCRIPT MAY HOLD (Test-ReferenceFrameParentEnvironmentGuard, below): built only from constants (a string, an int,
# a long or a double), $true / $false / $null, variables an earlier such statement assigned ($AssignedNames), arrays and hashtables of these (constant keys),
# a minus on a number, + - * / of two constants of one kind (two strings: + only; two numbers: / only by a nonzero constant), and a regex built from a
# constant pattern (r20, below). Read by the parser, never run. A named function, so its recursion is an ordinary command call: r17, adversary r16 pass A1 on cf62b0fa, the r16 form was an in-memory script block
# called with `&`, which the generator's process census (every `&` is a native launch and sits inside a try with a catch) counted as ten unguarded launches.
function Test-ReferenceFrameGateLoadValue($Node, [System.Collections.Generic.HashSet[string]]$AssignedNames) {
    $language = 'System.Management.Automation.Language.'
    if ($Node -is [type]"${language}PipelineAst") { return (@($Node.PipelineElements).Count -eq 1 -and (Test-ReferenceFrameGateLoadValue -Node $Node.PipelineElements[0] -AssignedNames $AssignedNames)) }
    if ($Node -is [type]"${language}CommandExpressionAst") { return (@($Node.Redirections).Count -eq 0 -and (Test-ReferenceFrameGateLoadValue -Node $Node.Expression -AssignedNames $AssignedNames)) }
    # no [decimal] (r16, adversary r16 pass A1 on 6d097faf: 79228162514264337593543950335d + 1d threw OverflowException at load); int and long
    # arithmetic widens to double and double arithmetic never throws, so only those number kinds are admitted
    if ($Node -is [type]"${language}ConstantExpressionAst") { return ($Node.Value -is [string] -or $Node.Value -is [int] -or $Node.Value -is [long] -or $Node.Value -is [double]) }
    if ($Node -is [type]"${language}VariableExpressionAst") {
        if ($Node.VariablePath.IsDriveQualified -or -not ($Node.VariablePath.IsUnqualified -or $Node.VariablePath.IsScript)) { return $false }
        $readName = [regex]::Replace([string]$Node.VariablePath.UserPath, '^(?i:script):', '')
        return (@('true', 'false', 'null') -contains $readName.ToLowerInvariant()) -or $AssignedNames.Contains($readName)
    }
    if ($Node -is [type]"${language}UnaryExpressionAst") {
        return ($Node.TokenKind -eq [System.Management.Automation.Language.TokenKind]::Minus -and $Node.Child -is [type]"${language}ConstantExpressionAst" -and
                ($Node.Child.Value -is [int] -or $Node.Child.Value -is [long] -or $Node.Child.Value -is [double]))
    }
    # r20 (hosted CI on the merge of e3d55d8b with master): master's gate script (ATTR-CUDA-SELFHEAL-RAW-LINE-PARSER-1) builds three constants at load as
    # [regex]::new('<pattern>', [System.Text.RegularExpressions.RegexOptions]::CultureInvariant), and was refused although it loads. Exactly that form is
    # admitted: the Regex type by a spelling every pwsh resolves alike, `new`, a constant string pattern, and no option or one option read by name from the
    # enum (names every .NET pwsh 7 runs on has). The pattern is a constant, so it is CONSTRUCTED here: one .NET refuses would throw at load, and is refused.
    # Any other static or instance call, a computed pattern, a number or a -bor for the options stays refused.
    if ($Node -is [type]"${language}InvokeMemberExpressionAst") {
        $bareWord = [System.Management.Automation.Language.StringConstantType]::BareWord
        $callArguments = @($Node.Arguments)
        if (-not $Node.Static -or $Node.Expression -isnot [type]"${language}TypeExpressionAst" -or
            @('regex', 'System.Text.RegularExpressions.Regex') -notcontains [string]$Node.Expression.TypeName.FullName -or
            $Node.Member -isnot [type]"${language}StringConstantExpressionAst" -or $Node.Member.StringConstantType -ne $bareWord -or
            -not [string]::Equals([string]$Node.Member.Value, 'new', [StringComparison]::OrdinalIgnoreCase) -or
            ($null -ne $Node.PSObject.Properties['GenericTypeArguments'] -and $null -ne $Node.GenericTypeArguments) -or
            $callArguments.Count -gt 2 -or $callArguments[0] -isnot [type]"${language}StringConstantExpressionAst") { return $false }
        $regexOption = 'None'
        if ($callArguments.Count -eq 2) {
            $option = $callArguments[1]
            if ($option -isnot [type]"${language}MemberExpressionAst" -or $option -is [type]"${language}InvokeMemberExpressionAst" -or -not $option.Static -or
                $option.Expression -isnot [type]"${language}TypeExpressionAst" -or
                -not [string]::Equals([string]$option.Expression.TypeName.FullName, 'System.Text.RegularExpressions.RegexOptions', [StringComparison]::OrdinalIgnoreCase) -or
                $option.Member -isnot [type]"${language}StringConstantExpressionAst" -or $option.Member.StringConstantType -ne $bareWord -or
                @('None', 'IgnoreCase', 'Multiline', 'ExplicitCapture', 'Compiled', 'Singleline', 'IgnorePatternWhitespace', 'RightToLeft', 'ECMAScript', 'CultureInvariant') -notcontains [string]$option.Member.Value) { return $false }
            $regexOption = [string]$option.Member.Value
        }
        try { [void][System.Text.RegularExpressions.Regex]::new([string]$callArguments[0].Value, [System.Text.RegularExpressions.RegexOptions]$regexOption) } catch { return $false }
        return $true
    }
    if ($Node -is [type]"${language}ParenExpressionAst") { return (Test-ReferenceFrameGateLoadValue -Node $Node.Pipeline -AssignedNames $AssignedNames) }
    if ($Node -is [type]"${language}ArrayLiteralAst") {
        foreach ($element in @($Node.Elements)) { if (-not (Test-ReferenceFrameGateLoadValue -Node $element -AssignedNames $AssignedNames)) { return $false } }
        return $true
    }
    if ($Node -is [type]"${language}ArrayExpressionAst") {
        if (@(foreach ($trap in @($Node.SubExpression.Traps)) { if ($null -ne $trap) { $trap } }).Count -ne 0) { return $false }
        foreach ($element in @($Node.SubExpression.Statements)) { if (-not (Test-ReferenceFrameGateLoadValue -Node $element -AssignedNames $AssignedNames)) { return $false } }
        return $true
    }
    if ($Node -is [type]"${language}HashtableAst") {
        foreach ($pair in @($Node.KeyValuePairs)) {
            if ($pair.Item1 -isnot [type]"${language}ConstantExpressionAst" -or -not (Test-ReferenceFrameGateLoadValue -Node $pair.Item1 -AssignedNames $AssignedNames) -or
                -not (Test-ReferenceFrameGateLoadValue -Node $pair.Item2 -AssignedNames $AssignedNames)) { return $false }
        }
        return $true
    }
    if ($Node -is [type]"${language}BinaryExpressionAst") {
        if ($Node.Left -isnot [type]"${language}ConstantExpressionAst" -or $Node.Right -isnot [type]"${language}ConstantExpressionAst" -or
            -not (Test-ReferenceFrameGateLoadValue -Node $Node.Left -AssignedNames $AssignedNames) -or -not (Test-ReferenceFrameGateLoadValue -Node $Node.Right -AssignedNames $AssignedNames)) { return $false }
        $leftIsString = $Node.Left.Value -is [string]
        if ($leftIsString -ne ($Node.Right.Value -is [string])) { return $false }
        $operator = [System.Management.Automation.Language.TokenKind]
        if ($leftIsString) { return $Node.Operator -eq $operator::Plus }
        if ($Node.Operator -eq $operator::Divide) { return $Node.Right.Value -ne 0 }
        return @($operator::Plus, $operator::Minus, $operator::Multiply) -contains $Node.Operator
    }
    return $false
}
function Test-ReferenceFrameParentEnvironmentGuard([string]$Text, [string[]]$CaptureNames = @()) {
    $parseTokens = $null
    $parseErrors = $null
    $scriptAst = [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$parseTokens, [ref]$parseErrors)
    if (@($parseErrors).Count -ne 0) { return $false }
    # THE WHOLE SCRIPT LOADS (r16, adversary r15 pass A2 on 0387711e): the job DOT-SOURCES the script, which binds a script-level param block with no
    # argument (a bad default threw before the guard was defined) and checks every #Requires line against the venue's host; neither was judged, since only
    # the guard's own parameters were. As for the capture script (Test-ReferenceFrameCaptureParameters), a #Requires line, a using statement and a class
    # or enum are refused, and so is any script-level param or dynamicparam block (the job passes the script nothing, so it has no use for one).
    if ($null -ne $scriptAst.ParamBlock -or $null -ne $scriptAst.DynamicParamBlock -or $null -ne $scriptAst.ScriptRequirements -or @($scriptAst.UsingStatements).Count -ne 0 -or
        @($scriptAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.TypeDefinitionAst] }, $true)).Count -ne 0) { return $false }
    # NO TOP-LEVEL STATEMENT CAN STOP THE LOAD (r16, adversary r16 pass A1 on 49b39df0, and r15 pass A3 on 600d8ea2, then a DISTINGUISH: a top-level
    # `return` ended the dot-source before the guard was defined, and the job's call failed, 227). The job runs the script's top level, so each statement
    # is read here, never run: a function definition (defining one runs no code), or `$X = <value>` / `$script:X = <value>` where X is a plain name a fresh
    # runspace does not know and <value> is built only from constants (a number, an unexpanded string, $true / $false / $null), variables an earlier such
    # statement assigned, arrays and hashtables of these (constant keys), a minus on a number, + - * / of two constants of one kind (two strings: +
    # only; two numbers: / only by a nonzero constant), and [regex]::new of a constant pattern that constructs (r20). No trap and no begin / process block. Boundary: what the guard's body does once called is the
    # tooling's own code, which the capture runs from the same bytes.
    # (r17, adversary r17 pass A2 on d03cff86, and r16 advisory A5 on cf62b0fa: a clean block runs after the end block, so it removed the guard the end block
    # defined, or recorded an error, after this check had read only the end block; a runtime whose parser has no clean block has none to read)
    $cleanBlock = if ($null -ne $scriptAst.PSObject.Properties['CleanBlock']) { $scriptAst.CleanBlock } else { $null }
    if ($null -ne $cleanBlock) { return $false }
    if ($null -ne $scriptAst.BeginBlock -or $null -ne $scriptAst.ProcessBlock -or $null -eq $scriptAst.EndBlock -or @(foreach ($trap in @($scriptAst.EndBlock.Traps)) { if ($null -ne $trap) { $trap } }).Count -ne 0) { return $false }
    $fresh = [powershell]::Create()
    try { $knownNames = @($fresh.AddCommand('Get-Variable').Invoke() | ForEach-Object { [string]$_.Name }) } catch { $knownNames = @() } finally { $fresh.Dispose() }
    if (@($knownNames | Where-Object { [string]::Equals($_, 'PID', [StringComparison]::OrdinalIgnoreCase) }).Count -ne 1) { return $false }
    $knownNames += @('args', 'input', 'this', '_', 'PSItem', 'MyInvocation', 'PSBoundParameters', 'PSScriptRoot', 'PSCommandPath', 'ExecutionContext', 'Error', 'Matches',
                     'LASTEXITCODE', 'PSCmdlet', 'foreach', 'switch', 'StackTrace', 'Event', 'EventArgs', 'EventSubscriber', 'Sender', 'PSDebugContext', 'PSSenderInfo')
    # the capture dot-sources the gate into ITS scope, where its parameters ([int]$Seconds, a [ValidateRange()] $StartFrame) and the variables it set before
    # the dot-source are bound, so a write a fresh runspace takes threw there (r18, adversary r17 pass A2 on 204ef128); each such name is known too
    # (Get-ReferenceFrameCaptureBoundNames)
    $knownNames += @($CaptureNames)
    $assignedNames = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($statement in @($scriptAst.EndBlock.Statements)) {
        if ($statement -is [System.Management.Automation.Language.FunctionDefinitionAst]) { continue }
        if ($statement -isnot [System.Management.Automation.Language.AssignmentStatementAst] -or $statement.Operator -ne [System.Management.Automation.Language.TokenKind]::Equals -or
            $statement.Left -isnot [System.Management.Automation.Language.VariableExpressionAst]) { return $false }
        $target = $statement.Left.VariablePath
        if ($target.IsDriveQualified -or -not ($target.IsUnqualified -or $target.IsScript)) { return $false }
        $targetName = [regex]::Replace([string]$target.UserPath, '^(?i:script):', '')
        if ($targetName -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*\z' -or @($knownNames | Where-Object { [string]::Equals($_, $targetName, [StringComparison]::OrdinalIgnoreCase) }).Count -ne 0) { return $false }
        if (-not (Test-ReferenceFrameGateLoadValue -Node $statement.Right -AssignedNames $assignedNames)) { return $false }
        [void]$assignedNames.Add($targetName)
    }
    # a declaration names the command with or without a scope prefix (function script:X, local:, global:, private:), and each defines the X the job calls
    # (r15, adversary r15 pass A4 on 600d8ea2: a second, prefixed declaration replaced the checked one, and a prefixed lone one was refused)
    $guards = @($scriptAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
        [string]::Equals([regex]::Replace([string]$node.Name, '^(?i:global|local|script|private):', ''), 'Test-GuiSmokeParentEnvironment', [StringComparison]::OrdinalIgnoreCase) }, $true))
    if ($guards.Count -ne 1 -or $guards[0].Parent -ne $scriptAst.EndBlock -or $null -ne $guards[0].Body.DynamicParamBlock) { return $false }
    # the function's parameters as the param block of a script of their own (a param() block keeps its own attributes; function F($a) {} has none)
    $paramText = if ($null -ne $guards[0].Body.ParamBlock) { $guards[0].Body.ParamBlock.Extent.Text } else { 'param(' + (@($guards[0].Parameters | ForEach-Object { $_.Extent.Text }) -join ', ') + ')' }
    if (-not (Test-ReferenceFrameCaptureParameters -Text $paramText -OtherCallArguments @(, @('Environment', [hashtable], $null)))) { return $false }
    # the job also makes the capture's NO-argument call (r15, adversary r15 pass A2 on 600d8ea2), so -Environment may not be mandatory: only an explicit
    # Mandatory = $false is admitted on it. That call binds -Environment's DEFAULT (r16, adversary r15 pass A1 on 0387711e: 'not-a-table' passed, since a
    # passed parameter's default is never judged by the capture's rules, and the no-argument call failed binding, 227), so it is none, or a constant that
    # [hashtable] binding takes: $null or @{} (Get-ReferenceFrameConstantValue; anything PowerShell would have to run is refused).
    $parameters = if ($null -ne $guards[0].Body.ParamBlock) { @($guards[0].Body.ParamBlock.Parameters) } else { @($guards[0].Parameters) }
    foreach ($parameter in $parameters) {
        if (-not [string]::Equals([string]$parameter.Name.VariablePath.UserPath, 'Environment', [StringComparison]::OrdinalIgnoreCase)) { continue }
        if ($null -ne $parameter.DefaultValue) {
            $environmentDefault = Get-ReferenceFrameConstantValue $parameter.DefaultValue
            if (-not $environmentDefault.ok -or ($null -ne $environmentDefault.value -and $environmentDefault.value -isnot [hashtable])) { return $false }
        }
        foreach ($attribute in @($parameter.Attributes | Where-Object { $_ -is [System.Management.Automation.Language.AttributeAst] })) {
            foreach ($named in @($attribute.NamedArguments | Where-Object { [string]::Equals($_.ArgumentName, 'Mandatory', [StringComparison]::OrdinalIgnoreCase) })) {
                $isFalse = -not $named.ExpressionOmitted -and $named.Argument -is [System.Management.Automation.Language.VariableExpressionAst] -and
                           [string]::Equals($named.Argument.VariablePath.UserPath, 'false', [StringComparison]::OrdinalIgnoreCase)
                if (-not $isFalse) { return $false }
            }
        }
    }
    return $true
}
# r18 (adversary r17 pass A2 on 204ef128; r18 pass A3 on 9bf0733a): every name the capture script may have bound when it dot-sources the gate, over-
# approximated: every variable it names ANYWHERE (its parameters, a typed assignment nested in a block around the dot-source) and every identifier it
# spells as a string or a bareword (New-Variable -Name X -Option ReadOnly, Set-Variable X -Option Constant). Read by the parser, never run; a scope prefix
# is dropped and a drive-qualified name ($env:X) is no variable of the scope. Boundary: a name the capture only builds at run time ('Capture' + 'Seq').
# $null when the script does not parse.
function Get-ReferenceFrameCaptureBoundNames([string]$Text) {
    $parseTokens = $null
    $parseErrors = $null
    $captureAst = [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$parseTokens, [ref]$parseErrors)
    if (@($parseErrors).Count -ne 0) { return $null }
    $boundNames = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($variable in @($captureAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.VariableExpressionAst] }, $true))) {
        if ($variable.VariablePath.IsDriveQualified) { continue }
        [void]$boundNames.Add([regex]::Replace([string]$variable.VariablePath.UserPath, '^(?i:global|local|script|private|using):', ''))
    }
    foreach ($spelled in @($captureAst.FindAll({ param($node) $node -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true))) {
        $spelledName = [regex]::Replace([string]$spelled.Value, '^(?i:global|local|script|private|variable):', '')
        if ($spelledName -cmatch '^[A-Za-z_][A-Za-z0-9_]*\z') { [void]$boundNames.Add($spelledName) }
    }
    # (the unary comma keeps an empty list a list: returned bare, it would reach the caller as $null, the unparsable case)
    return , @($boundNames)
}
# r18 (adversary r17 pass A1 on 204ef128, and the d03cff86-A1 residual): an 'off' job judges the names it scrubs by running the bundled capture script
# ITSELF, with the job's own capture command, stopped before the first top-level statement after the one that calls its guard (line breakpoints from that
# statement's first line to the script's last line), so the guard runs in the capture's own scope, after the capture's own preamble, whatever that
# preamble is. The lines are found here by the parser, never by running anything: every call of Test-GuiSmokeParentEnvironment in the script is in ONE
# top-level statement of its end block (no begin / process / clean block, no function, so nothing calls the guard from elsewhere); the statement after
# it exists, is no function definition, and starts on a line after the guard statement's last line (so no breakpoint line holds guard code).
# r19 (adversary r19 pass A1, A2, A3 on d83e92e5): the guard statement's own lines carry a breakpoint too (it hands the guard the inherited values), so
# the statement before it, if any, ends on a line before the guard statement's first line. Returns @(guard first, guard last, after-guard first, last),
# or $null when the capture's guard cannot be judged in place.
function Get-ReferenceFrameCaptureJudgeLines([string]$Text) {
    $parseTokens = $null
    $parseErrors = $null
    $captureAst = [System.Management.Automation.Language.Parser]::ParseInput($Text, [ref]$parseTokens, [ref]$parseErrors)
    if (@($parseErrors).Count -ne 0 -or $null -eq $captureAst.EndBlock -or $null -ne $captureAst.BeginBlock -or $null -ne $captureAst.ProcessBlock) { return $null }
    if ($null -ne $captureAst.PSObject.Properties['CleanBlock'] -and $null -ne $captureAst.CleanBlock) { return $null }
    $isGuardCall = { param($node) $node -is [System.Management.Automation.Language.CommandAst] -and
        [string]::Equals([regex]::Replace([string]$node.GetCommandName(), '^(?i:global|local|script|private):', ''), 'Test-GuiSmokeParentEnvironment', [StringComparison]::OrdinalIgnoreCase) }
    $allCalls = @($captureAst.FindAll($isGuardCall, $true))
    if ($allCalls.Count -eq 0) { return $null }
    $statements = @($captureAst.EndBlock.Statements)
    $holders = @(for ($index = 0; $index -lt $statements.Count; $index++) { if (@($statements[$index].FindAll($isGuardCall, $true)).Count -ne 0) { $index } })
    if ($holders.Count -ne 1) { return $null }
    $guardStatement = $statements[$holders[0]]
    if ($guardStatement -is [System.Management.Automation.Language.FunctionDefinitionAst] -or @($guardStatement.FindAll($isGuardCall, $true)).Count -ne $allCalls.Count -or
        @($guardStatement.FindAll({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true)).Count -ne 0 -or
        $holders[0] + 1 -ge $statements.Count) { return $null }
    $nextStatement = $statements[$holders[0] + 1]
    if ($nextStatement -is [System.Management.Automation.Language.FunctionDefinitionAst] -or $nextStatement.Extent.StartLineNumber -le $guardStatement.Extent.EndLineNumber) { return $null }
    if ($holders[0] -gt 0 -and $statements[$holders[0] - 1].Extent.EndLineNumber -ge $guardStatement.Extent.StartLineNumber) { return $null }
    return @($guardStatement.Extent.StartLineNumber, $guardStatement.Extent.EndLineNumber, $nextStatement.Extent.StartLineNumber, $captureAst.Extent.EndLineNumber)
}

$bundleTemp = Join-Path ([IO.Path]::GetTempPath()) "refframe-bundle-$([Guid]::NewGuid().ToString('N'))"
$bundleLines = @()
$entryText = $null
$guardText = $null
$captureJudgeLines = $null
try {
    [void](New-Item -ItemType Directory -Path $bundleTemp -Force)
    foreach ($entry in $closure) {
        [void](Assert-AttrCudaSafeArtifactName -Name $entry.name)
        # a malformed hash, a blob git cannot read a second time or bytes that hash otherwise are typed refusals (adversary pass-12 A1 on 5f2bb0c2, sibling)
        if ($entry.sha256 -cnotmatch '^[0-9a-f]{64}\z') { Stop-Refused 'REFERENCE_FRAME_BUNDLE_BLOB_MISMATCH' }
        $local = Join-Path $bundleTemp $entry.name
        $saved = $null
        try { $saved = Save-AttrCudaCommittedBlobBytes -RepoRoot $RepoRoot -BlobId $entry.blobId -Destination $local } catch { $saved = $null }
        if (-not [string]::Equals([string]$saved, [string]$entry.sha256, [StringComparison]::Ordinal)) { Stop-Refused 'REFERENCE_FRAME_BUNDLE_BLOB_MISMATCH' }
        # ONE READ, PROVEN, THEN MEMORY ONLY (above; adversary A3 on cc0944cb, sibling): the text check and the base64 the job carries are the same in-memory
        # bytes, proven to be the committed blob and to hash to the sha256 the job bakes beside them.
        # a temp file another process holds, or that is gone, is the same typed refusal (header: EVERY FILE THE GENERATOR READS FAILS TYPED)
        $entryBytes = $null
        try { $entryBytes = [IO.File]::ReadAllBytes($local) } catch { $entryBytes = $null }
        if ($null -eq $entryBytes -or -not [string]::Equals((Get-ReferenceFrameGitBlobId -Bytes $entryBytes), [string]$entry.blobId, [StringComparison]::Ordinal) -or
            -not [string]::Equals([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($entryBytes)).ToLowerInvariant(), [string]$entry.sha256, [StringComparison]::Ordinal)) {
            Stop-Refused 'REFERENCE_FRAME_BUNDLE_BLOB_MISMATCH'
        }
        # Completeness tripwire (the AST census Assert-AttrCudaClosureComplete cannot be used here: it does not classify the capture
        # script's own app launch, and its pinned exclusions live in a module this card does not touch). Every sibling the capture
        # script loads through $PSScriptRoot must be a bundle member, or the job would die at its own first load line on the venue.
        if ($entry.name -ceq 'capture-reference-frame.ps1') {
            # decoded the way [IO.File]::ReadAllText decodes (UTF-8 unless a byte-order mark says otherwise, the mark itself dropped)
            $entryText = [IO.StreamReader]::new([IO.MemoryStream]::new($entryBytes), [Text.UTF8Encoding]::new($false), $true).ReadToEnd()
            # The tooling commit must carry, and bind, every argument the job passes; one that does not would die at parameter binding on the venue.
            if (-not (Test-ReferenceFrameCaptureParameters -Text $entryText -StartFrame $gateStartFrame -PlaybackProcessing $gateProcessing -Seconds $Seconds -PresentedFrames $PresentedFrames -Commit $SourceCommit -ProfileId $GateProfile)) { Stop-Refused 'REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE' }
            foreach ($loaded in [regex]::Matches($entryText, "Join-Path \`$PSScriptRoot '([^']+)'")) {
                if (@($closure | Where-Object { $_.name -ceq $loaded.Groups[1].Value }).Count -eq 0) { Stop-Refused 'REFERENCE_FRAME_BUNDLE_INCOMPLETE' }
            }
        }
        # the guard the job itself calls must be there, in a form its call binds to (r15, adversary r14 pass A3 on ec0bd66e; Test-ReferenceFrameParentEnvironmentGuard).
        # Only an 'off' job calls it (its scrub); an 'on' job's -ExtraEnv fragment never does, so its tooling is not held to it (r15, adversary r15 pass A4 on eabe7234).
        # (judged after the loop, beside the capture script's text: r18, adversary r17 pass A2 on 204ef128)
        if ($entry.name -ceq 'gui-smoke-length-gate.ps1' -and $GpuPlaybackRecon -ceq 'off') {
            $guardText = [IO.StreamReader]::new([IO.MemoryStream]::new($entryBytes), [Text.UTF8Encoding]::new($false), $true).ReadToEnd()
        }
        $bundleLines += "    [pscustomobject]@{ name = $(ConvertTo-ReferenceFramePsLiteral $entry.name); sha256 = '$($entry.sha256)'; base64 = '$([Convert]::ToBase64String($entryBytes))' }"
    }
    # The gate is judged with the names the capture has bound when it dot-sources it (r18, adversary r17 pass A2 on 204ef128), and an 'off' job's capture
    # must be one whose guard the job can judge in place, by running it up to the statement after its guard (r18, adversary r17 pass A1 on 204ef128).
    if ($GpuPlaybackRecon -ceq 'off') {
        $captureBoundNames = if ($null -ne $entryText) { Get-ReferenceFrameCaptureBoundNames -Text $entryText } else { $null }
        if ($null -ne $guardText -and ($null -eq $captureBoundNames -or -not (Test-ReferenceFrameParentEnvironmentGuard -Text $guardText -CaptureNames $captureBoundNames))) {
            Stop-Refused 'REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD'
        }
        $captureJudgeLines = if ($null -ne $entryText) { Get-ReferenceFrameCaptureJudgeLines -Text $entryText } else { $null }
        if ($null -eq $captureJudgeLines) { Stop-Refused 'REFERENCE_FRAME_CAPTURE_SCRIPT_GUARD_NOT_JUDGEABLE' }
    }
} finally {
    if (Test-Path -LiteralPath $bundleTemp) { Remove-Item -LiteralPath $bundleTemp -Recurse -Force -ErrorAction SilentlyContinue }
}
$bundleEntriesLiteral = "@(`r`n" + ($bundleLines -join ",`r`n") + "`r`n)"
$bundleDigest = Get-AttrCudaClosureDigestHex -Closure $closure

# --- 5. the staged build's cache names and the venue's agent root -------------------------------------------------------------------
$names = Get-AttrCudaArtifactNames -SourceCommit $SourceCommit
foreach ($n in @($names.exeName, $names.reconName, $names.packageZipName, $names.buildManifestName, $names.packageExeName)) { [void](Assert-AttrCudaSafeArtifactName -Name $n) }
$venueEntry = $table.venues.PSObject.Properties[$Venue].Value
if ([string]::IsNullOrWhiteSpace($AgentRoot)) { $AgentRoot = [string]$venueEntry.agentRoot }
if ($AgentRoot -notmatch '^[A-Za-z]:\\[A-Za-z0-9 _.~\\-]+$') { throw 'REFERENCE_FRAME_AGENTROOT_INVALID -AgentRoot contains characters outside the allowlist' }
# r6 (hub ruling, option a; adversary passes 6-8 each found another spelling of "the agent root is inside an outbox"): an 'on' job's agent root must EQUAL the committed
# venue table's agentRoot for the venue it is for. The comparison is exact and ordinal ('-cne', so a case-only difference is refused) after trimming only trailing '\' from both
# sides: no GetFullPath, because normalisation is what makes two spellings of one directory compare equal, and the table is the one root that is KNOWN not to be an outbox.
# The only way to name another root is -OfflineTestMode (the existing seam; a job generated under it refuses to run on any host, so it is never evidence).
# An 'off' job is not affected: it keeps the base's behaviour for any allowlisted root.
if ($GpuPlaybackRecon -ceq 'on' -and -not $OfflineTestMode -and $AgentRoot.TrimEnd('\') -cne ([string]$venueEntry.agentRoot).TrimEnd('\')) { Stop-Refused 'REFERENCE_FRAME_GPU_RECON_AGENTROOT_NOT_VENUE_ROOT' }
# r5 (adversary A1 on 01ba7f33): an 'on' job stages its capture under <AgentRoot>\work, "outside every outbox" only if the agent root is not itself inside one. A reader
# that walks an outbox recursively would index a staging directory nested in it before the job has proven the recon, so that root is refused for an 'on' job.
if ($GpuPlaybackRecon -ceq 'on' -and $AgentRoot -match '(?i)(^|\\)outbox(\\|$)') { Stop-Refused 'REFERENCE_FRAME_GPU_RECON_AGENTROOT_IN_OUTBOX' }

# The job's identity is its effective configuration (header: THE JOB'S IDENTITY IS ITS EFFECTIVE CONFIGURATION).
$identityLines = @(
    'mlvapp.reference-frame-job-identity.v1', "source=$SourceCommit", "buildManifestSha256=$BuildManifestSha256", "venue=$Venue", "clip=$ClipId",
    "parts=$(@($ownerParts | ForEach-Object { $_.sha256 }) -join ',')", "bundle=$bundleDigest", "gateProfile=$GateProfile", "gateSpecSha256=$specSha256",
    "startFrame=$gateStartFrame", "disableLookAssist=$disableLookAssistLiteral", "playbackProcessing=$gateProcessing", "qualityMode=$gateQualityMode",
    "seconds=$Seconds", "presentedFrames=$PresentedFrames"
)
# GPU playback recon is in the identity for both values, so an 'on' job can never share a work tree or an outbox with an 'off' one, and an 'off' job that sets the recon
# off for its app (REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1) never shares one with an 'off' job emitted before it, which let an ambient value through.
$identityLines += "gpuPlaybackRecon=$GpuPlaybackRecon"
# The job's OWN CODE is part of its identity too (adversary A2 on dfa94523): the configuration alone does not say what the job does with it (r3 began passing
# -PresentedFrames -1 and -DisableLookAssist:$false where an earlier job left them to the capture script's default, so two jobs with the same configuration
# captured differently). The digest (jobCode=, added below, once the template and every fragment are built) covers the template, every token fragment and the
# embedded functions, so a change to what the job does is a new identity, work tree and outbox.

# the module sources read here fail typed too (header: EVERY FILE THE GENERATOR READS FAILS TYPED)
$embeddedFunctions = $null
try {
$embeddedFunctions = Get-AttrCudaEmbeddedFunctionSource -Name @(
    'Assert-AttrCudaSafeArtifactName',
    'Assert-AttrCudaDirectChild',
    'Assert-AttrCudaNoLinkBelowRoot',
    'Assert-AttrCudaWritableFileSlot',
    'Test-AttrCudaPathIsReparsePoint',
    'Read-AttrCudaBase64Payload',
    'Publish-AttrCudaBytes',
    'Publish-AttrCudaText',
    'Publish-AttrCudaFileCopy',
    'New-AttrCudaDirectory',
    'Remove-AttrCudaTree',
    'Remove-AttrCudaPartialFile',
    'Initialize-AttrCudaFileIdNative',
    'ConvertTo-AttrCudaFileIdObject',
    'Get-AttrCudaFileId',
    'Remove-AttrCudaFileByProof',
    'Remove-AttrCudaFileById',
    'Add-AttrCudaOwnedRecord',
    'Read-AttrCudaOwnedJournal',
    'Get-AttrCudaOwnershipProof',
    'New-AttrCudaOwnedRoot',
    'New-AttrCudaOwnedFileStream',
    'Add-AttrCudaTraceLine',
    'Get-AttrCudaFileSha256Blocks',
    'Test-AttrCudaFootagePart',
    'Assert-AttrCudaBuildManifest',
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3: the ONE claim-shape predicate every reader of a cached build's artifact claim calls.
    'Get-AttrCudaBuildManifestClaimSha256'
)
# F-01: the neutral owner-clip view, the read-only pin and the identity-checked cleanup, embedded VERBATIM from
# AttrCudaOwnerFootage.psm1 -- the same functions, extracted the same way, as playback-attr-3-cuda-job.ps1 embeds them.
$embeddedFunctions = $embeddedFunctions + "`r`n`r`n" + (Get-AttrCudaEmbeddedFunctionSource -ModulePath (Join-Path $PSScriptRoot 'AttrCudaOwnerFootage.psm1') -Name @(
    'Get-AttrCudaOwnerFootageNeutralName',
    'Assert-AttrCudaOwnerPartsNaming',
    'New-AttrCudaFileSymlink',
    'Test-AttrCudaSymlinkCapability',
    'Open-AttrCudaReadOnlyHandle',
    'Assert-AttrCudaOwnerFootageCopySpace',
    'New-AttrCudaOwnerFootageView',
    'Assert-AttrCudaOwnerFootageViewsIntact',
    'Close-AttrCudaOwnerFootageWorkspace'
))
} catch { Stop-Refused 'REFERENCE_FRAME_TOOLING_MODULE_UNREADABLE' }

# --- GPU playback recon fragments (header: GPU PLAYBACK RECON IS A GENERATOR PARAMETER) ---------------------------------------------------
# Template tokens (GPU_RECON_*, and the ExtraEnv block). The declaration, the result.json parameter and the ExtraEnv block are emitted for both values (an
# 'off' job sets the recon off for its app child, REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1); every other token is EMPTY when off.
$reconDeclaration = "`$GpuPlaybackRecon = '$GpuPlaybackRecon'`r`n"
$reconResultParameter = '; gpuPlaybackRecon = $GpuPlaybackRecon'
$reconEvidenceCheck = ''
$reconResultEvidence = ''
$reconPublish = ''
$reconStage = ''
$reconRelease = ''
$reconObjectRoot = ''
# 'off': the recon switch at the app's explicit off value, in the ONE -ExtraEnv beside the profile's quality mode, so an ambient MLVAPP_GPU_PLAYBACK_RECON in the
# venue's environment can never reach the app (header: 'off' SETS THE RECON OFF FOR THE APP CHILD)
# Adversary A1 on fb67a3b2: the raw worker has a GPU reconstruction switch of its own, MLVAPP_GPU_EXPORT (llrawproc.c llrawproc_gpu_export_enabled; with it on, the HQ
# Dual ISO frame path runs the CUDA recon and shows its result whatever the playback switch says, PlaybackBackendPolicy.h kRawWorkerGpuSwitchEnvName), so it is set
# off too ('0' is off there, llrawproc_env_truthy_value); with it off, MLVAPP_GPU_EXPORT_TRUSTED / _BACKEND / _DLL request nothing.
# Adversary A5 on cc0944cb: -ExtraEnv only REQUESTS the values of the capture script, which a tooling commit can declare and still not apply (it can set only some
# keys, say), and the static check cannot see that. So the job also sets both switches to '0' in its OWN process before it launches the capture: the capture's
# process and the app it starts inherit this environment, so the venue's ambient value is gone whatever the capture does with -ExtraEnv.
$captureExtraEnv = @'
$extraEnvPairs = @("MLVAPP_GPU_PLAYBACK_RECON = '0'", "MLVAPP_GPU_EXPORT = '0'")
        if ($QualityMode -ne '') { $extraEnvPairs = @("MLVAPP_PLAYBACK_QUALITY_MODE = '$QualityMode'") + $extraEnvPairs }
        $captureCommand += " -ExtraEnv @{ $($extraEnvPairs -join '; ') }"
        # 'off' is set in this process too, so the capture and the app inherit it whatever the capture does with the hashtable (adversary A5 on cc0944cb)
        $env:MLVAPP_GPU_PLAYBACK_RECON = '0'
        $env:MLVAPP_GPU_EXPORT = '0'
        # Every OTHER inherited MLVAPP_* variable is removed before the app starts (adversary A1 on ecf8ffd5): the app reads more of its environment than the
        # two switches (MLVAPP_AUTOMATION_SETTINGS_DIR points it at a settings store whose CUDA preset it applies after launch, over the '0'; a quality mode or
        # scale factor changes the frame; a knob added tomorrow is ambient too). Only the hub's CI-fixture guard (the capture's and the app's hub-host guards) is kept.
        # THE SCRUB RUNS INSIDE THE CAPTURE, RIGHT AFTER ITS GUARD (r18). The capture REFUSES some inherited names (exit 44, its parent-environment guard; r14,
        # adversary r13 pass-2 A1 on b3b1a1c5), so a scrub before the capture lost those refusals; every way this job then judged them apart from the capture
        # decided otherwise somewhere (r14-r17: in this job's process and scopes, then in a child mirroring the capture's preamble, which lacked its script scope,
        # r17 pass A1 on 204ef128; r18 pass A1, A2 on 9bf0733a: a child running the capture's prefix ran its side effects twice and turned its own pre-guard
        # exits into 227). So the capture runs ONCE: its guard judges the inherited names in its own process, scope and preamble, and every exit it takes is
        # its own. WHAT THE CAPTURE WROTE IS SEEN, NEVER GUESSED (r19, adversary r19 pass A1, A2, A3 on d83e92e5: r18 kept the names the generator read the
        # capture as writing by name, so a mere read of 'env:MLVAPP_X' kept the inherited X, a literal setter the scan missed was removed when it wrote the
        # inherited value, and a Start-Process breakpoint refused a version probe before the guard, 231). Before the capture runs, its command gives every
        # inherited MLVAPP_* name but the CI-fixture guard and the two switches this job set above a per-run random placeholder in place of its value, so
        # nothing the capture runs or starts before its guard holds an inherited value. Line breakpoints on the guard statement's own lines (found in the
        # verified bundle's capture by the generator, Get-ReferenceFrameCaptureJudgeLines) put the inherited value back, once, for every name still holding
        # its placeholder: one the capture wrote (whatever the API or the value) or removed is left as the capture left it, so the guard judges what it
        # would have judged on the inherited environment. Line breakpoints on every line from the first top-level statement after the guard statement to
        # the last line then remove, once, each name put back whose value the guard statement left unchanged. A Start-Process command breakpoint exits 231
        # only between the two, while inherited values are in the capture's environment. No inherited name or value is written into any command line (r14
        # pass on da9ee82f: A2, A3).
        $scrubKeep = @('MLVAPP_HUB_PLAYBACK_CI_FIXTURE', 'MLVAPP_GPU_PLAYBACK_RECON', 'MLVAPP_GPU_EXPORT')
        $captureCommand = ('$global:ReferenceFrameScrubKeep = @(' + (@($scrubKeep | ForEach-Object { "'$_'" }) -join ', ') + '); ' +
            '$global:ReferenceFrameScrubInherited = @{}; $global:ReferenceFrameScrubPlaceholder = @{}; $global:ReferenceFrameScrubRestored = @(); ' +
            'foreach ($n in @([Environment]::GetEnvironmentVariables().Keys)) { if (([string]$n).StartsWith(''MLVAPP_'', [StringComparison]::OrdinalIgnoreCase) -and ' +
            '-not ($global:ReferenceFrameScrubKeep -contains [string]$n)) { $global:ReferenceFrameScrubInherited[[string]$n] = [string][Environment]::GetEnvironmentVariable([string]$n); ' +
            '$global:ReferenceFrameScrubPlaceholder[[string]$n] = ''REFERENCE_FRAME_INHERITED_'' + [Guid]::NewGuid().ToString(''N''); ' +
            '[Environment]::SetEnvironmentVariable([string]$n, $global:ReferenceFrameScrubPlaceholder[[string]$n]) } }; ' +
            '$null = Set-PSBreakpoint -Script ''' + $bundleCapture.Replace("'", "''") + ''' -Line (__CAPTURE_GUARD_LINES__) -Action { if ($null -eq $global:ReferenceFrameScrubGuardStarted) { ' +
            '$global:ReferenceFrameScrubGuardStarted = $true; foreach ($n in @($global:ReferenceFrameScrubInherited.Keys)) { ' +
            'if ([string]::Equals([string][Environment]::GetEnvironmentVariable($n), $global:ReferenceFrameScrubPlaceholder[$n], [StringComparison]::Ordinal)) { ' +
            '[Environment]::SetEnvironmentVariable($n, $global:ReferenceFrameScrubInherited[$n]); $global:ReferenceFrameScrubRestored += $n } } } }; ' +
            '$null = Set-PSBreakpoint -Script ''' + $bundleCapture.Replace("'", "''") + ''' -Line (__CAPTURE_JUDGE_LINES__) -Action { if ($null -eq $global:ReferenceFrameScrubDone) { ' +
            '$global:ReferenceFrameScrubDone = $true; foreach ($n in @($global:ReferenceFrameScrubRestored)) { ' +
            'if ([string]::Equals([string][Environment]::GetEnvironmentVariable($n), $global:ReferenceFrameScrubInherited[$n], [StringComparison]::Ordinal)) { ' +
            '[Environment]::SetEnvironmentVariable($n, [NullString]::Value) } } } }; ' +
            '$null = Set-PSBreakpoint -Command Start-Process -Action { if ($null -ne $global:ReferenceFrameScrubGuardStarted -and $null -eq $global:ReferenceFrameScrubDone) { ' +
            '[Console]::Out.WriteLine(''CAPTURE: REFUSED - REFERENCE_FRAME_SCRUB_NOT_DONE_BEFORE_LAUNCH''); [Console]::Out.Flush(); [Environment]::Exit(231) } }; ' + $captureCommand)
'@.TrimEnd()
# the capture's guard-statement lines and its after-guard lines, baked from the verified bundle's capture (an 'off' job only: the 'on' fragment below replaces this one)
if ($null -ne $captureJudgeLines) {
    $captureExtraEnv = $captureExtraEnv.Replace('__CAPTURE_GUARD_LINES__', "$($captureJudgeLines[0])..$($captureJudgeLines[1])")
    $captureExtraEnv = $captureExtraEnv.Replace('__CAPTURE_JUDGE_LINES__', "$($captureJudgeLines[2])..$($captureJudgeLines[3])")
}
if ($GpuPlaybackRecon -ceq 'on') {
    $reconResultEvidence = "`r`n    gpuReconEvidence = `$reconEvidence`r`n    captureStaging = `$captureStaging"
    # r4 (key blocker B1): the capture runs in a staging directory under the job's own work tree, never under the outbox, so a capture whose GPU recon was
    # not proven cannot be indexed by a reader whatever later step fails (the voiding layers and result.json are all best effort).
    $reconStage = "`r`n        `$captureOut = Join-Path `$Work 'capture-staging'"
    # r5 (adversary A1 on ac80ede1): the 225 path's stamp needs an object-root manifest too (the recon block's own stamp carries the same guard inline). Only
    # an 'on' job emits it, so an 'off' job's 225 seam is the base's text and is not changed by this card (the rest of an 'off' job changed with
    # REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1: the declaration, the recon-off -ExtraEnv, the result.json parameter and the identity line).
    $reconObjectRoot = "`r`n        if (`$candidateDoc -isnot [System.Management.Automation.PSCustomObject]) { throw 'MANIFEST_ROOT_NOT_AN_OBJECT' }"
    $reconRelease = @'
# GPU PLAYBACK RECON (r4, key blocker B1; r7, key blockers B1 and B2): the capture ran in $Work\capture-staging, outside every outbox, so it is not indexable by
# construction. It is released into $Pub\capture ONLY when it is a PROVEN candidate ($candidateOk: the capture exited 0, the recon is proven, the views are
# intact). Every other capture is HELD in staging, whatever mix of marker, stamp and quarantine landed: those layers are best effort, and frame_provenance
# reads a manifest it cannot open as "not stamped" and an absent, torn or status-less result.json as "not failed", so no voiding layer is a release ticket
# (the r4 rule released on any one of them, and a transient first manifest read then indexed a voided capture). result.json says so (captureStaging.held),
# and the exit code is unchanged.
# The manifest the capture wrote names the STAGING image (artifact.path). A proven capture's manifest is therefore rewritten to name the image where it will be
# published, WHILE the capture is still held (no reader can see staging), and the capture directory is then published by ONE rename: the manifest and the image
# reach the outbox together, so a reader never meets a manifest naming an image the outbox does not hold. Any failure holds the capture and puts the manifest back.
$captureMayPublish = $candidateOk
$captureStaging = [ordered]@{ published = $false; held = (-not $captureMayPublish); where = "work\$JobId\capture-staging" }
if ($captureMayPublish) {
    $stagedManifestText = $null
    try {
        $stagedManifestText = [IO.File]::ReadAllText($candidatePath)
        $publishedDoc = $stagedManifestText | ConvertFrom-Json
        if ($publishedDoc -isnot [System.Management.Automation.PSCustomObject]) { throw 'PUBLISHED_MANIFEST_NOT_AN_OBJECT' }
        $publishedCaptureDir = Join-Path $Pub 'capture'
        $artifactLeaf = [IO.Path]::GetFileName([string]$publishedDoc.artifact.path)
        if ([string]::IsNullOrEmpty($artifactLeaf) -or -not (Test-Path -LiteralPath (Join-Path $captureOut $artifactLeaf) -PathType Leaf)) { throw 'MANIFEST_ARTIFACT_NOT_IN_CAPTURE' }
        $publishedDoc.artifact.path = Join-Path $publishedCaptureDir $artifactLeaf
        # settings.appLog is the capture script's leaf name (still true beside the published image); a PATH-valued one gets the same treatment as artifact.path
        if ($publishedDoc.settings.appLog -is [string] -and $publishedDoc.settings.appLog -match '[\\/]') {
            $publishedDoc.settings.appLog = Join-Path $publishedCaptureDir ([IO.Path]::GetFileName($publishedDoc.settings.appLog))
        }
        [void](Publish-AttrCudaText -Path $candidatePath -Value ($publishedDoc | ConvertTo-Json -Depth 64))
        # result.json names the manifest as it is published
        $candidateSha256 = Get-ShaLower $candidatePath
        Move-Item -LiteralPath $captureOut -Destination $publishedCaptureDir -ErrorAction Stop
        $captureStaging.published = $true
    } catch {
        $captureStaging.held = $true
        Say "CAPTURE_NOT_PUBLISHED $($_.Exception.Message)"
        # the held manifest must not name an image that was never published: put back the text the capture wrote
        if ($null -ne $stagedManifestText -and (Test-Path -LiteralPath $candidatePath -PathType Leaf)) {
            try { [IO.File]::WriteAllText($candidatePath, $stagedManifestText) } catch { Say "HELD_MANIFEST_NOT_RESTORED $($_.Exception.Message)" }
        }
        # a proven candidate that cannot be released is a typed failure (223), never a published candidate and never a silent success
        Complete-Failed 223 'publishResult' "GPU_RECON_CAPTURE_NOT_PUBLISHED $($_.Exception.Message)"
    }
}
if ($captureStaging.held) { Say "CAPTURE_HELD_IN_STAGING the capture is not a proven candidate (or could not be released) and stays under work\$JobId\capture-staging" }
'@ + "`r`n"
    # appended to the line that initialises the three published invalidation fields to null, so the 228 path's outcomes (not null) reach result.json
    $reconPublish = "`r`n`$candidateInvalidated = `$reconInvalidated; `$candidateInvalidMarker = `$reconInvalidMarker; `$candidateQuarantined = `$reconQuarantined"
    # Placed after the capture's exit code is final and before the view check: a capture that exited 0 is a candidate only if the app's counters
    # show the GPU recon ran. The proof binds the gpu_summary to the SAME session as the last playback_smoke.summary (the one the capture's own receipt
    # oracle reads) and reads every counter as a plain decimal, so an absent, empty, hex or null counter is unproven, never zero.
    $reconEvidenceCheck = @'
$reconEvidence = [ordered]@{ checked = $false; ok = $false; reason = ''; session = $null; cpuFrames = $null; reconFrames = $null }
if ($captureRc -eq 0) {
    $reconEvidence.checked = $true
    try {
        $reconAppLog = @(Get-ChildItem -LiteralPath $captureOut -Filter 'mlvapp-*.log' -File -ErrorAction Stop | Sort-Object LastWriteTimeUtc -Descending) | Select-Object -First 1
        if ($null -eq $reconAppLog) { throw 'APP_LOG_ABSENT' }
        $reconLogLines = @([IO.File]::ReadAllLines($reconAppLog.FullName))
        $reconSession = $null
        # A record is read only where it STARTS the line, after the app's own prefix ([utc] [LEVEL] [0x<thread>] ), never as text inside another record
        # (a build path or a source location in a later record's tail can spell a whole summary line).
        $reconRecordStart = '^(?:\[[^\]]*\] ){0,3}'
        foreach ($reconLine in $reconLogLines) {
            $reconMatch = [regex]::Match($reconLine, $reconRecordStart + 'playback_smoke\.summary session=([0-9]+) ')
            if ($reconMatch.Success) { $reconSession = $reconMatch.Groups[1].Value }
        }
        if ($null -eq $reconSession) { throw 'SUMMARY_LINE_ABSENT' }
        $reconEvidence.session = $reconSession
        $reconFields = $null
        $reconDuplicate = ''
        foreach ($reconLine in $reconLogLines) {
            $reconMatch = [regex]::Match($reconLine, $reconRecordStart + 'playback_smoke\.gpu_summary session=' + $reconSession + ' (?<rest>.*)$')
            if ($reconMatch.Success) {
                # Only the contiguous run of key=value tokens right after the session is the app's record. Whatever the log's message pattern appends after it
                # (a source location, which can itself spell counter-shaped text) is never read, and a key repeated inside the run is ambiguous: unproven, never last-wins.
                $reconFields = @{}
                $reconDuplicate = ''
                foreach ($reconToken in ($reconMatch.Groups['rest'].Value -split '\s+')) {
                    $reconPair = [regex]::Match($reconToken, '^([A-Za-z0-9_]+)=(\S*)$')
                    if (-not $reconPair.Success) { break }
                    if ($reconFields.ContainsKey($reconPair.Groups[1].Value)) { $reconDuplicate = $reconPair.Groups[1].Value; break }
                    $reconFields[$reconPair.Groups[1].Value] = $reconPair.Groups[2].Value
                }
            }
        }
        if ($null -eq $reconFields) { throw 'GPU_SUMMARY_ABSENT' }
        if ($reconDuplicate -ne '') { throw "COUNTER_DUPLICATE $reconDuplicate" }
        $reconCounts = @{}
        foreach ($reconKey in 'cpu_frames', 'gpu_recon_readback_frames', 'gpu_texture_readback_frames', 'gpu_texture_no_readback_frames') {
            if (-not $reconFields.ContainsKey($reconKey)) { throw "COUNTER_ABSENT $reconKey" }
            if ([string]$reconFields[$reconKey] -cnotmatch '^[0-9]{1,9}$') { throw "COUNTER_NOT_NUMERIC $reconKey" }
            $reconCounts[$reconKey] = [long]$reconFields[$reconKey]
        }
        $reconEvidence.cpuFrames = $reconCounts['cpu_frames']
        $reconEvidence.reconFrames = $reconCounts['gpu_recon_readback_frames'] + $reconCounts['gpu_texture_readback_frames'] + $reconCounts['gpu_texture_no_readback_frames']
        if ($reconCounts['cpu_frames'] -ne 0) { throw "CPU_FRAMES_NONZERO cpu_frames=$($reconCounts['cpu_frames'])" }
        if ($reconEvidence.reconFrames -le 0) { throw 'NO_GPU_RECON_FRAMES' }
        $reconEvidence.ok = $true
    } catch {
        $reconThrown = [string]$_.Exception.Message
        $reconEvidence.reason = $(if ($reconThrown -cmatch '^[A-Z_]+(?: [a-z_]+(?:=[0-9]+)?)?$') { $reconThrown } else { 'APP_LOG_UNREADABLE' })
    }
}
if ($reconEvidence.ok) { $StepLog['reconEvidence'] = 0 }
# What the voiding did, in the 225 path's own shape (null = there was nothing to do, false = that layer failed, true = it landed). These cannot be the
# published candidateInvalidated / candidateInvalidMarker / candidateQuarantined themselves: the template initialises those after this block, so the
# values are carried across and copied in at that initialisation (GPU_RECON_PUBLISH).
$reconInvalidated = $null
$reconInvalidMarker = $null
$reconQuarantined = $null
if ($reconEvidence.checked -and -not $reconEvidence.ok) {
    # not proven: step reconEvidence, exit 228. The manifest the capture wrote still calls itself a candidate, so it is voided the way the 225 path voids one:
    # a sibling marker first (a reader honours it whatever the manifest says), then the stamp in place, and only if neither lands the manifest is moved.
    $StepLog['reconEvidence'] = 228
    $reconInvalidReasons = @("GPU_RECON_NOT_PROVEN $($reconEvidence.reason)", 'reference-frame-runner step reconEvidence exit 228')
    if (-not $viewsIntactAfterCapture) {
        # the footage view changed during the same capture: 228 keeps the exit code (the first failing step), but the cause is not lost, it is recorded as the 225 path records it
        $StepLog['footageViewIntact'] = 225
        $reconInvalidReasons = @('OWNER_FOOTAGE_VIEW_CHANGED_DURING_CAPTURE') + $reconInvalidReasons
    }
    $reconManifestPath = Join-Path $captureOut 'reference-frame-candidate.json'
    $reconInvalidMarker = $false
    try {
        [void](Publish-AttrCudaText -Path (Join-Path $captureOut 'reference-frame-candidate.invalid') -Value ([ordered]@{ schema = 'mlvapp.reference-frame-candidate-invalid.v1'; invalid = $true; invalid_reasons = $reconInvalidReasons } | ConvertTo-Json -Depth 4))
        $reconInvalidMarker = $true
    } catch {
        Say "CANDIDATE_MARKER_NOT_WRITTEN $($_.Exception.Message)"
    }
    if (Test-Path -LiteralPath $reconManifestPath -PathType Leaf) {
        $reconInvalidated = $false
        try {
            $reconDoc = [IO.File]::ReadAllText($reconManifestPath) | ConvertFrom-Json
            # the stamp is only a stamp on an object root: an array root takes it on every element and serializes back as an array no reader reads as stamped
            if ($reconDoc -isnot [System.Management.Automation.PSCustomObject]) { throw 'MANIFEST_ROOT_NOT_AN_OBJECT' }
            $reconDoc | Add-Member -NotePropertyName status -NotePropertyValue 'invalid' -Force
            $reconDoc | Add-Member -NotePropertyName invalid -NotePropertyValue $true -Force
            $reconDoc | Add-Member -NotePropertyName invalid_reasons -NotePropertyValue $reconInvalidReasons -Force
            [void](Publish-AttrCudaText -Path $reconManifestPath -Value ($reconDoc | ConvertTo-Json -Depth 64))
            $reconInvalidated = $true
        } catch {
            Say "CANDIDATE_NOT_INVALIDATED $($_.Exception.Message)"
        }
        if (-not $reconInvalidated -and -not $reconInvalidMarker) {
            $reconQuarantined = $false
            try {
                # numbered the way the 225 path numbers its target (.INVALID.json, then .INVALID.1.json ...): an occupied target is never overwritten and never makes the move throw
                $reconQuarantineTarget = Join-Path $captureOut 'reference-frame-candidate.INVALID.json'
                $reconQuarantineCounter = 1
                while (Test-Path -LiteralPath $reconQuarantineTarget) { $reconQuarantineTarget = Join-Path $captureOut "reference-frame-candidate.INVALID.$reconQuarantineCounter.json"; $reconQuarantineCounter++ }
                Move-Item -LiteralPath $reconManifestPath -Destination $reconQuarantineTarget -ErrorAction Stop
                $reconQuarantined = $true
            } catch {
                Say "CANDIDATE_NOT_QUARANTINED $($_.Exception.Message)"
            }
        }
    }
    $captureRc = 228
    Say "FAIL step=reconEvidence exit=228 GPU_RECON_NOT_PROVEN $($reconEvidence.reason)"
}

'@
    # The capture script takes ONE -ExtraEnv hashtable, so the recon variables and the profile's quality mode are built into it together. The names
    # and values are the speed legs' (playback-attr-3-cuda-job.ps1); the DLL is the one this job deployed beside the staged exe ($reconDll).
    $captureExtraEnv = @'
$reconDllLiteral = $reconDll.Replace("'", "''")
        $extraEnvPairs = @("MLVAPP_GPU_PLAYBACK_RECON = '1'", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'cuda'", "MLVAPP_GPU_PLAYBACK_RECON_DLL = '$reconDllLiteral'")
        if ($QualityMode -ne '') { $extraEnvPairs = @("MLVAPP_PLAYBACK_QUALITY_MODE = '$QualityMode'") + $extraEnvPairs }
        $captureCommand += " -ExtraEnv @{ $($extraEnvPairs -join '; ') }"
'@.TrimEnd()
}

# --- job body template (placeholders are substituted below, in one pass) -----------------------------------------------------------
$template = @'
# -VerifyOnly runs the read-only prefix (name safety, base64 decode, hash for every bundle file) and exits WITHOUT creating
# anything. The agent never passes it; the behavioural tests do.
param([switch]$VerifyOnly)

$ErrorActionPreference = 'Stop'
# the capture's exit code is read from $LASTEXITCODE; a caller's $PSNativeCommandUseErrorActionPreference = $true must not turn it into a throw (adversary A4 on cc0944cb)
$PSNativeCommandUseErrorActionPreference = $false
$JobId = '__JOB_ID__'
$JobIdentitySha256 = '__JOB_IDENTITY_SHA256__'
$AgentRoot = '__AGENT_ROOT__'
$SourceCommit = '__SOURCE_COMMIT__'
$ToolsCommit = '__TOOLS_COMMIT__'
$BuildManifestSha256 = '__BUILD_MANIFEST_SHA256__'
$ClipId = '__CLIP_ID__'
$Venue = '__VENUE__'
$AdmissionMode = '__ADMISSION_MODE__'
$ConsentKind = '__CONSENT_KIND__'
$GateProfileId = '__GATE_PROFILE_ID__'
$GateSpecSha256 = '__GATE_SPEC_SHA256__'
$StartFrame = __START_FRAME__
$PlaybackProcessing = '__PLAYBACK_PROCESSING__'
$QualityMode = '__QUALITY_MODE__'
$DisableLookAssist = __DISABLE_LOOK_ASSIST__
__GPU_RECON_DECLARATION__$Seconds = __SECONDS__
$PresentedFrames = __PRESENTED_FRAMES__
$ExeName = '__EXE_NAME__'
$ReconName = '__RECON_NAME__'
$PackageZipName = '__PACKAGE_ZIP_NAME__'
$PackageExeName = '__PACKAGE_EXE_NAME__'
$BuildManifestName = '__BUILD_MANIFEST_NAME__'
$OwnerPartsJson = '__OWNER_PARTS_JSON__'
$BundleEntries = __BUNDLE_ENTRIES__
$Cache = Join-Path $AgentRoot 'cache'
$Work = Join-Path $AgentRoot "work\$JobId"
$Pub = Join-Path $AgentRoot "outbox\$JobId.artifacts"
$OwnedJournal = Join-Path $AgentRoot '.attrcuda-owned.jsonl'

function Say([string]$Message) { Write-Output "[$JobId] $Message" }
function Get-ShaLower([string]$Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant() }

# --- verifiers, embedded VERBATIM from tools/profiling/bachelor/AttrCudaArtifacts.psm1 --------
__EMBEDDED_FUNCTIONS__
# --- end embedded verifiers -------------------------------------------------------------------

$StepLog = [System.Collections.Specialized.OrderedDictionary]::new()
$PubReady = $false
# The owner-clip workspace (F-01): the pins on the originals, the view entries and their held handles. Every failure exit closes it.
$ownerViews = [System.Collections.Generic.List[object]]::new()
$ownerViewHandles = [System.Collections.Generic.List[object]]::new()
function Close-OwnerClipWorkspace {
    if ($ownerViewHandles.Count -gt 0 -or $ownerViews.Count -gt 0) {
        Close-AttrCudaOwnerFootageWorkspace -Handles @($ownerViewHandles) -Views @($ownerViews)
        $ownerViewHandles.Clear()
        $ownerViews.Clear()
    }
}

function Complete-Failed([int]$Code, [string]$Step, [string]$Message) {
    Close-OwnerClipWorkspace
    $StepLog[$Step] = $Code
    Say "FAIL step=$Step exit=$Code $Message"
    if ($PubReady -and (Test-Path -LiteralPath $Pub)) {
        try {
            [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json') -Value (([ordered]@{
                schema = 'mlvapp.reference-frame-runner.v1'; jobId = $JobId; exitCode = $Code; failedStep = $Step; message = $Message
                # the recon mode the job was configured with, as the final result.json records it (adversary A2 on d9f7baaa)
                captureParameters = [ordered]@{ seconds = $Seconds; presentedFrames = $PresentedFrames; gpuPlaybackRecon = $GpuPlaybackRecon }
                stagedOnHost = $env:COMPUTERNAME; steps = $StepLog
            }) | ConvertTo-Json -Depth 10))
        } catch {
            Say "RESULT_JSON_NOT_WRITTEN $($_.Exception.Message)"
        }
    }
    Write-Output "RESULT=REFERENCE_FRAME_FAILED STEP=$Step EXIT=$Code"
    exit $Code
}

function Assert-UnderAgentRoot([string]$Path, [string]$Label) {
    $full = [IO.Path]::GetFullPath($Path)
    $root = [IO.Path]::GetFullPath($AgentRoot)
    if ($full -ne $root -and -not $full.StartsWith($(if ($root.Substring($root.Length - 1) -eq '\') { $root } else { $root + '\' }), [StringComparison]::OrdinalIgnoreCase)) {
        throw "job-owned path '$Label' resolves outside the agent root: $full"
    }
}
foreach ($check in @(@{ path = $Cache; label = 'Cache' }, @{ path = $Work; label = 'Work' }, @{ path = $Pub; label = 'Pub' })) { Assert-UnderAgentRoot $check.path $check.label }

Say "START clip=$ClipId profile=$GateProfileId startFrame=$StartFrame bundleFiles=$($BundleEntries.Count) admission=$AdmissionMode"

# --- name safety, before anything is decoded, written or run -----------------------------------------------------------------------
try {
    foreach ($entry in $BundleEntries) { [void](Assert-AttrCudaSafeArtifactName -Name $entry.name) }
    foreach ($n in @($ExeName, $ReconName, $PackageZipName, $PackageExeName, $BuildManifestName)) { [void](Assert-AttrCudaSafeArtifactName -Name $n) }
} catch {
    Complete-Failed 206 'artifactNameSafety' $_.Exception.Message
}
$StepLog['artifactNameSafety'] = 0

# A receipt profile needs the committed receipt the canonical gate passes as --receipt; this job carries none, so it could only record the
# profile, never apply it. Refused before anything is decoded, written or launched (the generator refuses it too).
if ($PlaybackProcessing -ceq 'receipt') {
    Complete-Failed 226 'receiptProfile' 'RECEIPT_PROFILE_UNSUPPORTED this job carries no committed receipt, so it cannot run a receipt profile'
}

# A job generated in offline-test mode is not evidence and never runs (VerifyOnly writes nothing, so it is allowed).
if ($AdmissionMode -ne 'production' -and -not $VerifyOnly) {
    Complete-Failed 222 'admissionMode' 'OFFLINE_TEST_JOB_REFUSED this job was generated with test seams and can never run'
}

# --- decode and verify EVERY bundle file BEFORE a single byte reaches disk --------------------------------------------------------
$decoded = @{}
try {
    foreach ($entry in $BundleEntries) {
        $payload = Read-AttrCudaBase64Payload -Base64 $entry.base64
        if ($payload.sha256 -ne $entry.sha256) {
            throw "sha256 mismatch for $($entry.name): baked $($entry.sha256), decoded $($payload.sha256)"
        }
        $decoded[$entry.name] = $payload.bytes
    }
} catch {
    Complete-Failed 204 'bundleDecode' $_.Exception.Message
}
$StepLog['bundleDecode'] = 0

if ($VerifyOnly) {
    Write-Output "RESULT=VERIFY_ONLY_OK FILES=$($BundleEntries.Count) CLIP=$ClipId PROFILE=$GateProfileId"
    exit 0
}

# --- job-owned directories, created fresh and recorded ------------------------------------------------------------------------------
[void](New-AttrCudaDirectory -Path (Join-Path $AgentRoot 'work'))
[void](New-AttrCudaDirectory -Path (Join-Path $AgentRoot 'outbox'))
$workRoot = New-AttrCudaOwnedRoot -TrustedRoot $AgentRoot -Path $Work -OwnedJournal $OwnedJournal
$pubRoot = New-AttrCudaOwnedRoot -TrustedRoot $AgentRoot -Path $Pub -OwnedJournal $OwnedJournal
if ($workRoot.Quarantined -ne '') { Say "SCRATCH an unproven tree stood at the work path; left untouched at $($workRoot.Quarantined)" }
if ($pubRoot.Quarantined -ne '') { Say "SCRATCH an unproven tree stood at the outbox path; left untouched at $($pubRoot.Quarantined)" }
$PubReady = $true
$Scratch = Join-Path $Work '.job-tmp'
[void](New-AttrCudaDirectory -Path $Scratch)
$env:TEMP = $Scratch
$env:TMP = $Scratch

# --- write the bundle into its own directory and re-verify every file on disk ---------------------------------------------------------
$BundleDir = Join-Path $Work 'bundle'
try {
    [void](New-AttrCudaDirectory -Path $BundleDir)
    foreach ($entry in $BundleEntries) {
        $entryPath = Join-Path $BundleDir $entry.name
        [void](Publish-AttrCudaBytes -Path $entryPath -Bytes $decoded[$entry.name] -OwnedJournal $OwnedJournal)
        if ((Get-ShaLower $entryPath) -ne $entry.sha256) { throw "sha256 did not round-trip onto disk for $($entry.name)" }
    }
} catch {
    Complete-Failed 220 'bundleWrite' $_.Exception.Message
}
$StepLog['bundleWrite'] = 0

# --- the staged build: authenticate the manifest BEFORE reading a field of it, then every cached artifact against it ------------------
try {
    $buildManifest = Assert-AttrCudaBuildManifest -Path (Join-Path $Cache $BuildManifestName) -ExpectedSha256 $BuildManifestSha256 -ExpectedSourceCommit $SourceCommit
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r3: each digest through the ONE claim-shape predicate the leg job and the stage job use ('' = refused below)
    $artifactChecks = @(
        @{ label = 'packageZip'; path = (Join-Path $Cache $PackageZipName); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'packageZip') },
        @{ label = 'exe'; path = (Join-Path $Cache $ExeName); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'exe') },
        @{ label = 'dll'; path = (Join-Path $Cache $ReconName); expectedSha = (Get-AttrCudaBuildManifestClaimSha256 $buildManifest 'dll') }
    )
    $artifactHashes = @{}
    foreach ($check in $artifactChecks) {
        if (-not (Test-Path -LiteralPath $check.path)) { throw "cache missing $($check.path)" }
        if ([string]::IsNullOrWhiteSpace($check.expectedSha)) { throw "build manifest $BuildManifestName is missing a sha256 for $($check.label)" }
        $artifactHashes[$check.label] = Get-ShaLower $check.path
        if ($artifactHashes[$check.label] -ne $check.expectedSha.ToLowerInvariant()) { throw "hash mismatch (vs build manifest $BuildManifestName) for $($check.path)" }
    }
    # r27 (adversary pass-29 A1 on 7f1886f1): the manifest is re-authenticated LAST, after every artifact hash; a stager's repair retires build.json before it
    # renames artifacts, so a read that overlapped it finds no manifest (or other bytes) here and buildVerify fails, never 0
    [void](Assert-AttrCudaBuildManifest -Path (Join-Path $Cache $BuildManifestName) -ExpectedSha256 $BuildManifestSha256 -ExpectedSourceCommit $SourceCommit)
} catch {
    Complete-Failed 208 'buildVerify' $_.Exception.Message
}
$StepLog['buildVerify'] = 0

# --- the clip: every part's existence and length, on THIS host, before anything runs (the content is hashed once, below, through its pinned
# view). A failure names the part index and a token, never a path. ---
$verifiedParts = @()
try {
    foreach ($p in @($OwnerPartsJson | ConvertFrom-Json)) {
        $partPath = ([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String([string]$p.pathBase64))).Replace('/', '\')
        if ($partPath -notmatch '^[A-Za-z]:\\[A-Za-z0-9_.\\-]+$') { throw "part $($p.index) path is outside the allowlist" }
        $status = Test-AttrCudaFootagePart -Path $partPath -ExpectedLength ([int64]$p.length) -ExpectedSha256 ([string]$p.sha256) -LengthOnly
        if ($status -ne 'PASS') { throw "FOOTAGE_PART_$status part=$($p.index)" }
        $verifiedParts += [pscustomobject]@{ index = [int]$p.index; path = $partPath; length = [int64]$p.length; sha256 = [string]$p.sha256 }
    }
    if ($verifiedParts.Count -eq 0) { throw 'no clip parts' }
} catch {
    Complete-Failed 218 'footageVerify' $_.Exception.Message
}

# --- deploy: the package, then the staged exe and the DLL pair over it, each verified after the copy ------------------------------------------
try {
    $PkgRoot = Join-Path $Work 'pkg'
    Expand-Archive -LiteralPath (Join-Path $Cache $PackageZipName) -DestinationPath $PkgRoot -Force
    $baseExe = Get-ChildItem -LiteralPath $PkgRoot -Recurse -Filter $PackageExeName | Select-Object -First 1
    if (-not $baseExe) { throw "base package executable not found: $PackageExeName" }
    $pkgDir = $baseExe.Directory.FullName
    $exePath = Join-Path $pkgDir $ExeName
    $reconDll = Join-Path $pkgDir 'igpu_recon_cuda.dll'
    [void](Publish-AttrCudaFileCopy -Source (Join-Path $Cache $ExeName) -Destination $exePath)
    [void](Publish-AttrCudaFileCopy -Source (Join-Path $Cache $ReconName) -Destination $reconDll)
    if ((Get-ShaLower $exePath) -ne $artifactHashes['exe'] -or (Get-ShaLower $reconDll) -ne $artifactHashes['dll']) {
        throw 'deployed artifact hash verification failed (copy from cache did not round-trip)'
    }
} catch {
    Complete-Failed 209 'deploy' $_.Exception.Message
}
$StepLog['deploy'] = 0

# --- the neutral owner-clip view (F-01), the pattern of playback-attr-3-cuda-job.ps1 ------------------------------------------------------------
# Each ORIGINAL part is pinned read-only (FileShare.Read: no other process can write, truncate, rename or delete it) until the capture has
# exited, a neutrally-named view of it is built under $Work\owner-clip (never under $Pub), and the part's one full content read -- the
# sha256 against the consent record -- goes THROUGH that view while the pin is held, so the bytes the app reads are the bytes that were
# hashed. The capture is handed only the view of part 0; the app finds the continuation parts beside it under their neutral names.
# A failure carries only a token and the part index: an exception from opening an original can carry its path, so its text is never used.
$clipPath = $null
$ownerViewMode = ''
$part = $null
try {
    $ownerAssertedParts = Assert-AttrCudaOwnerPartsNaming -Parts @($verifiedParts)
    $OwnerClipDir = New-AttrCudaDirectory -Path (Join-Path $Work 'owner-clip')
    $ownerViewCapability = Test-AttrCudaSymlinkCapability -Directory $OwnerClipDir -Journal $OwnedJournal
    $ownerViewMode = if ($ownerViewCapability.Capable) { 'symlink' } else { 'copy' }
    if ($ownerViewMode -eq 'copy') { Assert-AttrCudaOwnerFootageCopySpace -Directory $OwnerClipDir -Parts @($ownerAssertedParts) }
    foreach ($part in $ownerAssertedParts) {
        $pin = Open-AttrCudaReadOnlyHandle -Path $part.path
        [void]$ownerViewHandles.Add($pin)
        $view = New-AttrCudaOwnerFootageView -Directory $OwnerClipDir -Index $part.index -SourcePath $part.path -PinStream $pin -Mode $ownerViewMode -Journal $OwnedJournal
        [void]$ownerViews.Add($view)
        [void]$ownerViewHandles.Add($view.ViewStream)
        $status = Test-AttrCudaFootagePart -Path $view.Path -ExpectedLength $part.length -ExpectedSha256 $part.sha256
        if ($status -ne 'PASS') { throw "FOOTAGE_PART_$status part=$($part.index)" }
        if ($part.index -eq 0) { $clipPath = $view.Path }
    }
    Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews)
    if ([string]::IsNullOrEmpty($clipPath)) { throw 'OWNER_FOOTAGE_VIEW_FAILED part 0' }
} catch {
    $message = [string]$_.Exception.Message
    if ($message -cmatch '^FOOTAGE_PART_[A-Z0-9_]+ part=\d+$') { Complete-Failed 218 'footageVerify' $message }
    $token = if ($message -cmatch '^OWNER_[A-Z_]+(?: part \d+)?') { $Matches[0] } else { "OWNER_FOOTAGE_VIEW_FAILED part $(if ($null -ne $part) { $part.index } else { -1 })" }
    Complete-Failed 224 'footageView' $token
}
$viewsIntactAfterCapture = $false
# THE CLEANUP WINDOW (r4): from the moment the views exist until the capture has returned, every exit closes the owner-clip workspace -- the
# finally below spans the bundle re-hash, the capture directory and the command build as well as the capture, and a throw in that window is
# a typed step failure (219 bundleReverify, 227 captureSetup), never an untyped exit that leaves a view behind.
try {
    $StepLog['footageVerify'] = 0
    $StepLog['footageView'] = 0
    Say "footage view mode=$ownerViewMode parts=$($ownerViews.Count) pinned"

    # --- run the capture script FROM THE VERIFIED BUNDLE, under the gate profile --------------------------------------------------------------
    $bundleCapture = Join-Path $BundleDir 'capture-reference-frame.ps1'
    foreach ($entry in $BundleEntries) {
        $onDisk = 'unreadable'
        try { $onDisk = Get-ShaLower (Join-Path $BundleDir $entry.name) } catch { $onDisk = 'unreadable' }
        if ($onDisk -ne $entry.sha256) { Complete-Failed 219 'bundleReverify' "bundle file $($entry.name) changed on disk after it was verified ($onDisk)" }
    }
    try {
        $captureOut = Join-Path $Pub 'capture'__GPU_RECON_STAGE__
        [void](New-AttrCudaDirectory -Path $captureOut)
        $captureCommand = "& '$bundleCapture' -Exe '$exePath' -Clip '$clipPath' -OutDir '$captureOut' -Commit '$SourceCommit' -ProfileId $GateProfileId -Seconds $Seconds -StartFrame $StartFrame"
        # every value this job records is PASSED, never left to the capture script's default (adversary A2 on cc0944cb): a default of the tooling commit's
        # capture (-DisableLookAssist = $true, -PresentedFrames = 0) used to decide what the app ran while result.json recorded the job's value
        $captureCommand += $(if ($DisableLookAssist) { ' -DisableLookAssist:$true' } else { ' -DisableLookAssist:$false' })
        $captureCommand += " -PlaybackProcessing '$PlaybackProcessing' -PresentedFrames $PresentedFrames"
        __CAPTURE_EXTRA_ENV__
        # FAIL CLOSED: a statement-terminating error inside the capture command (a parameter that does not bind, say) leaves $LASTEXITCODE null,
        # and `exit $null` is exit 0 -- a capture that never ran must never read as one that passed. 70 = the capture command produced no exit code.
        $captureCommand += '; if ($null -eq $LASTEXITCODE) { exit 70 }; exit $LASTEXITCODE'
        Say "step capture start profile=$GateProfileId startFrame=$StartFrame lookAssistDisabled=$DisableLookAssist processing=$PlaybackProcessing quality=$QualityMode"
    } catch {
        Complete-Failed 227 'captureSetup' $_.Exception.Message
    }
    $captureOutput = @(& pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $captureCommand 2>&1 | ForEach-Object { "$_" })
    $captureRc = $LASTEXITCODE
    # The views must still be the ones built and hashed above: a view that changed while the app read it voids the capture.
    try { Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews); $viewsIntactAfterCapture = $true } catch { $viewsIntactAfterCapture = $false }
} finally {
    Close-OwnerClipWorkspace
}
try { [void](Publish-AttrCudaText -Path (Join-Path $Pub 'capture-stdout.txt') -Value ($captureOutput -join "`n")) } catch { Say "CAPTURE_STDOUT_NOT_WRITTEN $($_.Exception.Message)" }
# The capture script's own exit code is the verdict (0 = a valid candidate; 43 = its receipt check refused). It is never reinterpreted:
# a failed capture's code is the job's exit code, and no step code above shares it (REFERENCE-FRAME-JOB-EXIT-CODE-SPACE-1, below).
$StepLog['capture'] = $captureRc
# REFERENCE-FRAME-JOB-EXIT-CODE-SPACE-1: the capture's own code stays the job's exit code; the job's OWN step codes are 2xx, which no
# capture code reaches (the capture script's codes are all below 100). A code outside 1-199 (a crashed host, say) is folded to 199 so it
# cannot land in the step space either; the raw code is result.json captureExitCode and the RESULT line's CAPTURE_EXIT in every case.
$captureExitCode = $captureRc
if ($captureRc -ne 0 -and ($captureRc -lt 1 -or $captureRc -gt 199)) { $captureRc = 199 }
__GPU_RECON_EVIDENCE_CHECK__$viewsChanged = ($captureRc -eq 0 -and -not $viewsIntactAfterCapture)
if ($viewsChanged) { $StepLog['footageViewIntact'] = 225 }
$candidateOk = ($captureRc -eq 0 -and -not $viewsChanged)

$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'
$candidateSha256 = if ($candidateOk -and (Test-Path -LiteralPath $candidatePath)) { Get-ShaLower $candidatePath } else { $null }
# A capture voided by a changed view (225) leaves a manifest that still calls itself a candidate. Two layers say otherwise, and the in-place
# stamp is only the second: the manifest is rewritten invalid IN PLACE (the stamps of gui-smoke-length-gate.ps1 Set-GuiSmokeReceiptInvalid --
# invalid, invalid_reasons -- plus status 'invalid'), which is best effort, because it needs the manifest to parse and the rewrite to publish.
# So a sibling marker, reference-frame-candidate.invalid, is written FIRST and depends on neither: marker present = not a candidate, whatever
# the manifest says (tools/profiling/frame_provenance.py honours it). If neither layer can be written the manifest is moved out of the
# candidate name. $null = there was nothing to invalidate (or, for the quarantine, it was not needed); $false = that layer failed
# (result.json says capture-failed and the job exits 225 in every case).
$candidateMarkerPath = Join-Path $captureOut 'reference-frame-candidate.invalid'
$candidateInvalidated = $null
$candidateInvalidMarker = $null
$candidateQuarantined = $null__GPU_RECON_PUBLISH__
if ($viewsChanged -and (Test-Path -LiteralPath $candidatePath -PathType Leaf)) {
    $candidateInvalidated = $false
    $candidateInvalidMarker = $false
    $candidateInvalidReasons = @('OWNER_FOOTAGE_VIEW_CHANGED_DURING_CAPTURE', 'reference-frame-runner step footageViewIntact exit 225')
    try {
        [void](Publish-AttrCudaText -Path $candidateMarkerPath -Value ([ordered]@{ schema = 'mlvapp.reference-frame-candidate-invalid.v1'; invalid = $true; invalid_reasons = $candidateInvalidReasons } | ConvertTo-Json -Depth 4))
        $candidateInvalidMarker = $true
    } catch {
        Say "CANDIDATE_MARKER_NOT_WRITTEN $($_.Exception.Message)"
    }
    try {
        $candidateDoc = [IO.File]::ReadAllText($candidatePath) | ConvertFrom-Json__GPU_RECON_OBJECT_ROOT__
        $candidateDoc | Add-Member -NotePropertyName status -NotePropertyValue 'invalid' -Force
        $candidateDoc | Add-Member -NotePropertyName invalid -NotePropertyValue $true -Force
        $candidateDoc | Add-Member -NotePropertyName invalid_reasons -NotePropertyValue $candidateInvalidReasons -Force
        [void](Publish-AttrCudaText -Path $candidatePath -Value ($candidateDoc | ConvertTo-Json -Depth 64))
        $candidateInvalidated = $true
    } catch {
        Say "CANDIDATE_NOT_INVALIDATED $($_.Exception.Message)"
    }
    if (-not $candidateInvalidated -and -not $candidateInvalidMarker) {
        $candidateQuarantined = $false
        try {
            # numbered the way Set-GuiSmokeReceiptInvalid numbers its target (.INVALID.json, then .INVALID.1.json ...). Defense-in-depth, not the
            # ordinary same-jobId rerun (that recreates the outbox fresh: New-AttrCudaOwnedRoot above): if the target is occupied anyway, nothing
            # is overwritten.
            $quarantineTarget = Join-Path $captureOut 'reference-frame-candidate.INVALID.json'
            $quarantineCounter = 1
            while (Test-Path -LiteralPath $quarantineTarget) { $quarantineTarget = Join-Path $captureOut "reference-frame-candidate.INVALID.$quarantineCounter.json"; $quarantineCounter++ }
            Move-Item -LiteralPath $candidatePath -Destination $quarantineTarget -ErrorAction Stop
            $candidateQuarantined = $true
        } catch {
            Say "CANDIDATE_NOT_QUARANTINED $($_.Exception.Message)"
        }
    }
}
__GPU_RECON_RELEASE__try { [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json') -Value (([ordered]@{
    schema = 'mlvapp.reference-frame-runner.v1'; jobId = $JobId; jobIdentitySha256 = $JobIdentitySha256
    exitCode = $(if ($viewsChanged) { 225 } else { $captureRc }); captureExitCode = $captureExitCode
    status = $(if ($candidateOk) { 'candidate-unreviewed' } else { 'capture-failed' })
    sourceCommit = $SourceCommit; toolsCommit = $ToolsCommit; buildManifestSha256 = $BuildManifestSha256; clipId = $ClipId; venue = $Venue
    admission = [ordered]@{ mode = $AdmissionMode; consentKind = $ConsentKind }
    gateProfile = [ordered]@{ id = $GateProfileId; specSha256 = $GateSpecSha256; startFrame = $StartFrame; disableLookAssist = $DisableLookAssist; playbackProcessing = $PlaybackProcessing; qualityMode = $QualityMode }
    bundle = @($BundleEntries | ForEach-Object { [ordered]@{ name = $_.name; sha256 = $_.sha256 } })
    captureParameters = [ordered]@{ seconds = $Seconds; presentedFrames = $PresentedFrames__GPU_RECON_RESULT_PARAMETER__ }
    exeSha256 = $artifactHashes['exe']; candidateSha256 = $candidateSha256; candidateInvalidated = $candidateInvalidated
    candidateInvalidMarker = $candidateInvalidMarker; candidateQuarantined = $candidateQuarantined
    clipParts = @($verifiedParts | ForEach-Object { [ordered]@{ index = $_.index; length = $_.length; sha256 = $_.sha256 } })
    footageView = [ordered]@{ mode = $ownerViewMode; intactAfterCapture = $viewsIntactAfterCapture }__GPU_RECON_RESULT_EVIDENCE__
    stagedOnHost = $env:COMPUTERNAME; steps = $StepLog
}) | ConvertTo-Json -Depth 10)) } catch { Complete-Failed 223 'publishResult' $_.Exception.Message }
if ($viewsChanged) {
    Write-Output "RESULT=REFERENCE_FRAME_FAILED STEP=footageViewIntact EXIT=225 ARTIFACTS=$Pub"
    exit 225
}
if ($captureRc -ne 0) {
    Write-Output "RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=$captureRc CAPTURE_EXIT=$captureExitCode ARTIFACTS=$Pub"
    exit $captureRc
}
Write-Output "RESULT=REFERENCE_FRAME_CAPTURE_OK CLIP=$ClipId PROFILE=$GateProfileId CANDIDATE_SHA256=$candidateSha256 ARTIFACTS=$Pub"
exit 0
'@

# The job's own code (above, where the identity lines are built) is the WHOLE emitted job but its own identity (adversary A3 on 43b899b6): the template is
# expanded with every token's final value, the two identity tokens left as their own placeholders, and that text is hashed. A digest of the template and
# its fragments alone left out the token map below, so a change to a value the map computes (START_FRAME = <the profile's start frame + 1>, say) ran
# different code under one identity, work tree and outbox. The single-pass expansion never rescans a value, so the placeholders left in are exactly the
# template's own.
$jobTokens = [ordered]@{
    JOB_ID = '__JOB_ID__'
    JOB_IDENTITY_SHA256 = '__JOB_IDENTITY_SHA256__'
    AGENT_ROOT = $AgentRoot
    SOURCE_COMMIT = $SourceCommit
    TOOLS_COMMIT = $ToolsCommit
    BUILD_MANIFEST_SHA256 = $BuildManifestSha256
    CLIP_ID = $ClipId
    VENUE = $Venue
    ADMISSION_MODE = $admissionMode
    CONSENT_KIND = ([string]$admission.consentKind)
    GATE_PROFILE_ID = $GateProfile
    GATE_SPEC_SHA256 = $specSha256
    START_FRAME = [string]$gateStartFrame
    PLAYBACK_PROCESSING = $gateProcessing
    QUALITY_MODE = $gateQualityMode
    DISABLE_LOOK_ASSIST = $disableLookAssistLiteral
    GPU_RECON_DECLARATION = $reconDeclaration
    CAPTURE_EXTRA_ENV = $captureExtraEnv
    GPU_RECON_RESULT_PARAMETER = $reconResultParameter
    GPU_RECON_EVIDENCE_CHECK = $reconEvidenceCheck
    GPU_RECON_RESULT_EVIDENCE = $reconResultEvidence
    GPU_RECON_PUBLISH = $reconPublish
    GPU_RECON_STAGE = $reconStage
    GPU_RECON_RELEASE = $reconRelease
    GPU_RECON_OBJECT_ROOT = $reconObjectRoot
    SECONDS = [string]$Seconds
    PRESENTED_FRAMES = [string]$PresentedFrames
    EXE_NAME = $names.exeName
    RECON_NAME = $names.reconName
    PACKAGE_ZIP_NAME = $names.packageZipName
    PACKAGE_EXE_NAME = $names.packageExeName
    BUILD_MANIFEST_NAME = $names.buildManifestName
    OWNER_PARTS_JSON = $ownerPartsJson
    BUNDLE_ENTRIES = $bundleEntriesLiteral
    EMBEDDED_FUNCTIONS = $embeddedFunctions
}
$jobCodeText = Expand-AttrCudaTemplate -Template $template -Tokens $jobTokens
$identityLines += "jobCode=$([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($jobCodeText))).ToLowerInvariant())"
$identityText = $identityLines -join "`n"
$jobIdentitySha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($identityText))).ToLowerInvariant()
$jobId = "reference-frame-$($SourceCommit.Substring(0,12))-$ClipId-$($jobIdentitySha256.Substring(0,12))"
[void](Assert-AttrCudaSafeArtifactName -Name $jobId)

# the job's directory is created when missing; the null device the session hands the child (ISOLATION) has none, so nothing is created for it
$jobDir = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($OutFile))
if (-not [string]::IsNullOrEmpty($jobDir) -and -not (Test-Path -LiteralPath $jobDir)) { [void](New-Item -ItemType Directory -Path $jobDir -Force) }
# the same tokens, now with the job's identity: the emitted job is the hashed text with exactly its two identity placeholders filled
$jobTokens['JOB_ID'] = $jobId
$jobTokens['JOB_IDENTITY_SHA256'] = $jobIdentitySha256
$text = Expand-AttrCudaTemplate -Template $template -Tokens $jobTokens
# the exact bytes written (UTF-8, no BOM, as WriteAllText wrote them), and in the record those bytes and their sha256: the session writes exactly them to the
# caller's -OutFile (ISOLATION; adversary pass-19 A2 on 5c25bcdb, pass-20 A2/A3/A6 on cd967270)
$jobBytes = [Text.UTF8Encoding]::new($false).GetBytes($text)
[IO.File]::WriteAllBytes($OutFile, $jobBytes)
$jobBytesSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($jobBytes)).ToLowerInvariant()

$reconEmitNote = if ($GpuPlaybackRecon -ceq 'on') { ' GPU_PLAYBACK_RECON=on' } else { '' }
# the child's one emitted record (ISOLATION): its RESULT line and its result object, as base64 of UTF-8 JSON on ONE line, so the console encoding of the child's
# redirected stdout cannot change a character of either (the job path is in both); the caller's session emits the line and the object rebuilt from it
$emittedRecord = [ordered]@{
    generator = $referenceFrameSelfSha256
    nonce = $referenceFrameChildNonce
    jobSha256 = $jobBytesSha256
    jobBytes = [Convert]::ToBase64String($jobBytes)
    line = "RESULT=REFERENCE_FRAME_JOB_EMITTED SOURCE=$SourceCommit TOOLS=$ToolsCommit CLIP=$ClipId VENUE=$Venue GATE_PROFILE=$GateProfile START_FRAME=$gateStartFrame ADMISSION=$admissionMode BUNDLE_DIGEST=$bundleDigest$reconEmitNote JOB=$OutFile"
    object = $null
}
$emittedRecord.object = [ordered]@{
    jobFile = $OutFile
    jobId = $jobId
    jobIdentitySha256 = $jobIdentitySha256
    sourceCommit = $SourceCommit
    toolsCommit = $ToolsCommit
    clipId = $ClipId
    venue = $Venue
    gateProfile = $GateProfile
    startFrame = $gateStartFrame
    gpuPlaybackRecon = $GpuPlaybackRecon
    bundleDigest = $bundleDigest
    files = @($closure | ForEach-Object { [ordered]@{ name = [string]$_.name; sha256 = [string]$_.sha256 } })
    agentRoot = $AgentRoot
}
# the public RESULT line first (adversary pass-17 A1: a direct CLI run recognised as the child keeps the public contract; the caller's session ignores it)
Write-Output $emittedRecord.line
# the internal record only to the session that started this child (ISOLATION end; adversary pass-21 A5 on 004bde6a)
if ($referenceFrameSessionChild) { Write-Output ('REFERENCE_FRAME_CHILD_EMITTED=' +[Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes((ConvertTo-Json -InputObject $emittedRecord -Compress -Depth 5)))) }
exit 0
