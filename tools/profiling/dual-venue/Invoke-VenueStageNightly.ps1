# Invoke-VenueStageNightly.ps1 -- the TRACKED nightly venue stage driver (UM-REGULAR-BASELINE-STAGE-1). RUN THIS ON THE HUB VM (VIRTUAL-TEN), once per night.
#
# Owner directive 2026-10-18 (Layi, hub chat): "I'm curious how playback performs on ultramagnus so id like regular benchmarking there as well when possible".
# Invoke-VenueBaseline.ps1 only FINDS a staged build (exit 22 BUILD_NOT_STAGED when it is not there). This driver puts one commit (default: the local fork/master
# ref; no fetch here, the scheduler fetches) into a venue cache, at most once per night, by the four tracked staging steps every venue lane already used. It adds
# no staging logic of its own:
#   1. DLL pair on Ultra-Magnus: tools\profiling\ultramagnus\playback-attr-3-cuda-dll-job.ps1, submitted with tools\profiling\um-run.ps1 (the DLL pair is always
#      built on Ultra-Magnus). A pair the single-use JobId already built for this sha is harvested from <UM share>\outbox\<jobId>.artifacts, never re-submitted.
#   2. assemble on this host: tools\profiling\bachelor\playback-attr-3-cuda-assemble.ps1 (a `git archive` of the sha, make under Invoke-BuildGuard) into
#      <BuildRoot>\build-<sha12> (short: MAX_PATH; parent leaf lane-* so the assembler's own .work retention prunes superseded trees).
#   3. stage: tools\profiling\bachelor\playback-attr-3-cuda-stage-job.ps1 -AgentRoot <venues.json agentRoot>, submitted with um-run.ps1 -AgentShare <agentShare>.
#   4. smoke runner: tools\profiling\bachelor\attr3-stage-smoke-runner-job.ps1, submitted the same way (Invoke-VenueLeg refuses SMOKE_RUNNER_NOT_STAGED without it,
#      and the baseline preflight checks only build.json).
#
# THE CACHE IS THE TRUTH, READ BY NAME (#508, VENUE-STAGED-BUILD-VANISHED-AFTER-ADMISSION-WAIT-1). A re-assemble of one sha makes a NEW manifest (build.json
# carries assembledAtUtc) and the stage JobId is single-use, so an earlier STAGE_OK result for the default JobId says nothing about what the cache holds. So:
#   - a sha whose <agentShare>\cache\playback-attr-3-cuda-<sha12>-build.json is a SOUND staged build (Get-VenueStagedBuildManifest -VerifyArtifacts: the leg's
#     manifest fields and claim shapes, and the three cached artifacts hash to its digests; r4), with the smoke-runner dir, is STAGE_SKIP_ALREADY: nothing is
#     re-assembled or submitted (the local smoke-runner generator only names the runner dir);
#   - when the default stage JobId is spent and the cache does not hold the assembled manifest, the build is re-staged under -JobIdSuffix n<yyyyMMddHHmm>;
#   - after every STAGE_OK the cache build.json is re-hashed BY NAME; a hash that is not the assembled MANIFEST_SHA256 is STAGE_VERIFY_MISMATCH, never success;
#   - the recorded buildManifestSha256 is ALWAYS that by-name hash of the cache file (the exact path Invoke-VenueBaseline and Invoke-VenueLeg hash), never a local one.
# The share is probed by name only (never enumerated: CLAUDE.md rule 14), each probe bounded by -ProbeTimeoutSec.
#
# ORDER. resolve sha -> night key (the date of the next 08:00Z) -> the venue lock and the once-per-night check against -ReceiptFile -> venue claim / ticket check ->
# share probe -> idempotency -> disk floor + commit ceiling -> the RESERVATION row -> DLL pair -> (floors again when the DLL-pair wait was long) -> assemble ->
# stage -> smoke-runner stage -> by-name verify -> ONE closing receipt line. The claim is re-checked before every submission: this driver never submits over
# another lane's chain.
#
# THE NIGHT IS RESERVED BEFORE IT IS SPENT (CoS Dot b21fb3be, PR #526). Before the first staging step the driver appends a STAGE_RESERVED row (venue, nightKey,
# sourceCommit, a new reservationId), flushes it and reads it back; every later row of the call carries that reservationId. The once-per-night check counts
# STAGE_OK rows AND reservations: a reservation holds its night for its sha whether its call ended STAGE_OK, failed, or never wrote its closing row (killed, or
# its row was lost). Another sha that night is NIGHT_RESERVED (or NIGHT_ALREADY_BUILT when the holder ended STAGE_OK); the same sha resumes, and the row lists
# every incomplete reservation it reconciled. A receipt that cannot be read, a reservation that cannot be persisted, and a closing row that cannot be appended
# are all RECEIPT_IO_FAILED: an outcome the receipt does not hold is never reported as success, and staging never starts without a persisted reservation.
# ONE DRIVER PER VENUE: the lock is the named mutex Global\MLV-VenueStageNightly-<venue>; no caller-selected path is in its name. With the real venue share
# (no -AgentShare) the only receipt taken is the canonical <main checkout>\.claude-state\dual-venue\stage-nightly.jsonl, so the night cap has one ledger.
#
# FLOORS. The disk floor and the host commit ceiling are the ONE shared board scripts <main checkout>\.claude-state\hub-autopilot\disk-floor.ps1 (Test-DiskFloor) and
# host-commit-gate.ps1 (Test-HostCommitGate), dot-sourced, never copied. A missing or unloadable gate script is GATE_UNAVAILABLE (fail closed, never an admit). A refusal
# prints the gate's own text VERBATIM and exits 3: the hub autopilot re-arms a capacity refusal on exactly that text. A build-guard refusal of the assembler
# (BUILD_MEM_REFUSED / BUILD_SLOT_BUSY / BUILD_HEAVY_SLOT_REQUEUE) is printed verbatim and exits 3 too.
#
# BOUNDED. Every child (generators, um-run, the assembler) runs as a process bounded by what is left of -MaxTotalSec and is killed, with its tree, past it. um-run gets
# the same remaining budget as its queue / admission / claimed waits, so it normally ends itself first; an um-run killed at the cap is STAGE_UNRESOLVED (the agent may
# still own the job), never retried in the same call.
# NOT-AFTER (LEASE-NOT-AFTER-SINGLE-LEG-SUBMITTERS-1). The stage job is submitted with -NotAfterUtc at this call's deadline, so a job still queued or gated when
# um-run is killed never takes a Bachelor lease later (a later call re-stages it under a suffix). The DLL pair and the smoke runner get none: a later call
# harvests them by name and cannot re-submit their single-use JobId (the DLL pair runs on Ultra-Magnus, whose agent ignores the field anyway). The bound is
# the ORIGINAL deadline passed as an instant (LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1), so a delay before the bound is computed never moves it later; since
# r2 it is passed drop-relative (-NotAfterBudgetSec, capped by -NotAfterCapUtc = that deadline), so the drop writes min(its own now + the waits, the deadline).
#
#   pwsh -NoProfile -File "<repo>\tools\profiling\dual-venue\Invoke-VenueStageNightly.ps1" [-Venue ultra-magnus] [-SourceCommit <40-hex>] [-WhatIf]
#
# Exit codes (typed; the STAGE_NIGHTLY_EXIT line and the STAGE_NIGHTLY_RESULT json carry the token):
#   0  STAGE_OK (staged and verified by name) | STAGE_SKIP_ALREADY (already in the cache) | NIGHT_ALREADY_BUILT (another sha was staged this night) | PLAN_ONLY (-WhatIf)
#   2  USAGE (bad venue table, a receipt file outside .claude-state, a non-canonical receipt for the real venue share, a build root inside the checkout)
#   3  capacity: DISK_FLOOR_REFUSED | HOST_COMMIT_REFUSED | BUILD_GUARD_REFUSED (the refusal text is printed verbatim)
#   40 AGENT_BUSY (a live claim or queued ticket, another driver holds the venue lock, or um-run RETRACTED a job the agent never claimed)
#   41 SHARE_UNREACHABLE (the share did not answer by name inside -ProbeTimeoutSec, the agent has no heartbeat, or the share stalled through placement:
#      UMRUN_NOT_AFTER_PLACEMENT_STALL, UMRUN_MOVE_ACCESS_DENIED or UMRUN_JOB_METADATA_VERIFY_FAILED, the job never visible). A share ROOT this host cannot read (System error 5, no SMB credential) prints the typed
#      line `SHARE_ACCESS_DENIED <unc root>` first, then exits 41 too; 'No agent heartbeat' is kept for a readable share whose heartbeat is missing.
#   42 SOURCE_COMMIT_UNRESOLVED   43 GATE_UNAVAILABLE   44 DLLPAIR_FAILED   45 ASSEMBLE_FAILED   46 STAGE_FAILED   47 STAGE_VERIFY_MISMATCH
#   48 SMOKE_RUNNER_STAGE_FAILED  49 STAGE_UNRESOLVED (um-run stopped while the agent may still own the job; not retried)  50 STAGE_CAP_EXCEEDED (-MaxTotalSec ran out)
#   51 RECEIPT_IO_FAILED (the receipt could not be read for the night check, the reservation could not be persisted -- staging did not start -- or the closing
#      row could not be appended; the result json names the unpersistedOutcome)
#   52 NIGHT_RESERVED (another sha's reservation holds this night and did not end STAGE_OK: it failed, or it never completed; the hub inspects the venue cache)
# The last two stdout lines are `STAGE_NIGHTLY_EXIT code=<n> reason=<TOKEN> sha=<40|none> manifest=<64|none>` and `STAGE_NIGHTLY_RESULT=<compact json>`.
# Every exit after the plan (except -WhatIf and USAGE) appends ONE closing line (schema mlv-app/venue-stage-nightly/v1) to -ReceiptFile, after the STAGE_RESERVED
# line when the call reached a staging step; only STAGE_OK and STAGE_SKIP_ALREADY lines carry a buildManifestSha256.
#
# NEVER: builds in or writes to the canonical checkout (the assembler builds from a git archive under -BuildRoot); deletes anything (retention is the assembler's own
# journal-proven pass); enumerates the share; registers a task or a pending action; launches MLVApp playback (the assembler's launch probe is `--batch --help`).
# Roles come from venues.json and are never set here. Scheduling is NOT here: UM-REGULAR-BASELINE-SCHEDULE-1 makes one call per night (fetch fork, this driver, then
# Invoke-VenueBaseline.ps1 on exit 0).
# -UmRunScript / -DllJobScript / -AssembleScript / -StageJobScript / -SmokeRunnerJobScript / -GitExe / -AgentShare (replaces every share this driver touches) / -ClaimDir /
# -VenueTablePath / -RepoRoot / -GateDir / -NowUtc / -TestNotAfterSampleDelayMs / -TestClockStepBackSec are seams for the offline tests
# (tools/repo_hygiene/test_venue_stage_nightly.py); production passes none.
# CLOCKS (VENUE-NIGHTLY-MONOTONIC-DEADLINE-1): -MaxTotalSec is a budget of ELAPSED time, kept on a Stopwatch (Get-NightlyLeftSec), so a backward wall-clock step (NTP
# correction, VM resume, manual set) never re-grants it. The absolute UTC deadline is only what is handed to other processes, re-derived from that budget at each
# hand-off (Sync-NightlyDeadline); timestamps that only label things keep the wall clock (Get-WallUtc). The timings.*Sec and totalSec durations are elapsed time too.
[CmdletBinding()]
param(
    [ValidateSet('bachelor', 'ultra-magnus')][string]$Venue = 'ultra-magnus',
    [ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit = '',
    [string]$BuildRoot = 'C:\mlvtmp\lane-um-nightly-stage',
    [string]$ReceiptFile = '',
    # Total wall-clock cap for everything after the plan. The default fits a cold night: a DLL-pair compile on Ultra-Magnus, a build-guarded assemble and two stages.
    [ValidateRange(10, 28800)][int]$MaxTotalSec = 7200,
    # r4 fix iteration (adversary pass 7 A2 on 24f85549): at least 5 s. The soundness read (Read-StagedSoundness) needs the manifest read PLUS -ArtifactMinSec (1 s)
    # left to start hashing the artifacts inside one probe; at 1 s a healthy staged build was SHARE_UNREACHABLE on every run. (r6, Grok G6/G7: the hash now has its
    # own budget, 300 s inside the cap, and this bounds the manifest read; the floor stays.)
    [ValidateRange(5, 300)][int]$ProbeTimeoutSec = 30,
    [switch]$WhatIf,
    [string]$UmRunScript = '',
    [string]$DllJobScript = '',
    [string]$AssembleScript = '',
    [string]$StageJobScript = '',
    [string]$SmokeRunnerJobScript = '',
    [string]$GitExe = 'git',
    [string]$AgentShare = '',
    [string]$ClaimDir = '',
    [string]$VenueTablePath = '',
    [string]$RepoRoot = '',
    [string]$GateDir = '',
    [string]$NowUtc = '',
    # Test-only (LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1): sleeps this long between each submission's remaining-budget sample and its not-after bound,
    # a scheduling delay test_venue_stage_nightly.py injects to prove the bound never passes the deadline. Production passes none.
    [ValidateRange(0, 60000)][int]$TestNotAfterSampleDelayMs = 0,
    # Test-only (VENUE-NIGHTLY-MONOTONIC-DEADLINE-1): from the moment the call's deadline is armed, every WALL-clock read this script makes (Get-WallUtc, the one
    # place that reads [DateTime]::UtcNow) is this many seconds EARLIER, as after a backward NTP correction, a VM resume or a manual clock set. The budget
    # arithmetic reads the monotonic Stopwatch, so it must not notice; a wall-clock budget is re-granted by exactly this much. Production passes none.
    [ValidateRange(0.0, 86400.0)][double]$TestClockStepBackSec = 0,
    # Test-only (VENUE-NIGHTLY-MONOTONIC-DEADLINE-1 r1, adversary A1 on c253316d): the wall clock the soundness read's -CallDeadlineUtc is read against inside VenueChain.psm1
    # is stepped this many seconds (negative = backward) BETWEEN the hand-off projection (Sync-NightlyDeadline) and the module's own sample, as a correction landing in that
    # gap does. It moves no clock of this script's. Production passes none.
    [ValidateRange(-86400.0, 86400.0)][double]$TestWallStepAfterSyncSec = 0,
    # Test-only (MINI3-CUTOVER-STATE-GAPS-1): replaces the share-root read probe Stop-ShareUnreachable uses (ShareRootAccess.psm1); throwing means the
    # root cannot be read. Production passes none.
    # (r16 merge of #826: this seam and -DllJobIdSuffix below are independent parameters; both are kept, neither side's behaviour is dropped.)
    # (r18 merge of #814: the -TestSoundness* seams below are #814's, independent of this one; all are kept.)
    [scriptblock]$TestShareRootProbe = $null,
    # Test-only (VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r2): the call's first soundness read (r4: step 4's when a build.json is there, else step 8's) blocks its
    # worker this long first, as a read stuck on a dead SMB host does (Get-VenueStagedBuildManifest -TestReadDelayMs). Production passes none.
    [ValidateRange(0, 600000)][int]$TestSoundnessReadDelayMs = 0,
    # Test-only (r6, Grok G6/G7 on #814): the ARTIFACT HASH (not the manifest read) of one soundness read blocks this long first, as a slow SMB hash of a large
    # cached package does (Get-VenueStagedBuildManifest -TestArtifactDelayMs): -TestSoundnessArtifactDelayAt first = the call's first soundness read, final = the
    # final verify's. Production passes none.
    [ValidateRange(0, 600000)][int]$TestSoundnessArtifactDelayMs = 0,
    [ValidateSet('first', 'final')][string]$TestSoundnessArtifactDelayAt = 'first',
    # Test-only (r9, Grok G14 + adversary A1 on be203fe6): at one soundness read (-TestSoundnessCapAt first = the call's first, final = the final verify's),
    # -TestSoundnessCapLeftSec moves the call's deadline to that many seconds after the read's probe bound was taken (a cap spent down to it; -1 = off), and
    # -TestSoundnessPostCapDelayMs sleeps between the read's cap sample and the read itself (a scheduling delay). Production passes none.
    [ValidateRange(-1.0, 86400.0)][double]$TestSoundnessCapLeftSec = -1,
    [ValidateRange(0, 60000)][int]$TestSoundnessPostCapDelayMs = 0,
    [ValidateSet('first', 'final')][string]$TestSoundnessCapAt = 'first',
    # UM-DLLPAIR-VCVARS-PATH-OVERFLOW-1: an explicit, opt-in retry suffix for the single-use DLL-pair JobId. A FAILED result under the default id
    # (playback-attr-3-cuda-dllpair-<sha12>) refuses that sha's DLL pair for good; -DllJobIdSuffix r2 harvests or builds <that>-r2 instead, through the
    # generator's -JobIdSuffix and Get-DllPairReuse -JobIdSuffix. Absent: the default id, exactly as before.
    [ValidatePattern('^(?:(?=.{1,32}\z)[A-Za-z0-9]+(?:-[A-Za-z0-9]+)*)?\z')][string]$DllJobIdSuffix = ''
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'VenueStageReuse.psm1') -Force -DisableNameChecking
$shareRootModule = Join-Path $here '..\ShareRootAccess.psm1'
Import-Module $shareRootModule -Force -DisableNameChecking
Import-Module (Join-Path $here '..\bachelor\AttrCudaArtifacts.psm1') -Force -DisableNameChecking

$ExitCodes = [ordered]@{
    STAGE_OK = 0; STAGE_SKIP_ALREADY = 0; NIGHT_ALREADY_BUILT = 0; PLAN_ONLY = 0; USAGE = 2
    DISK_FLOOR_REFUSED = 3; HOST_COMMIT_REFUSED = 3; BUILD_GUARD_REFUSED = 3
    AGENT_BUSY = 40; SHARE_UNREACHABLE = 41; SOURCE_COMMIT_UNRESOLVED = 42; GATE_UNAVAILABLE = 43; DLLPAIR_FAILED = 44; ASSEMBLE_FAILED = 45
    STAGE_FAILED = 46; STAGE_VERIFY_MISMATCH = 47; SMOKE_RUNNER_STAGE_FAILED = 48; STAGE_UNRESOLVED = 49; STAGE_CAP_EXCEEDED = 50
    RECEIPT_IO_FAILED = 51; NIGHT_RESERVED = 52
}
$Caller = 'Invoke-VenueStageNightly'
$GateCard = 'venue-stage-nightly'
$FloorRecheckAfterSec = 300       # a DLL-pair wait at least this long re-asks both floors right before the assemble
$script:ClockStepOn = $false
function Get-WallUtc {
    # The ONE wall-clock read of this driver. Labels only (utc= fields, log stamps, build-dir and JobId suffixes) and the absolute instants handed to other
    # processes read it; no budget decision does (VENUE-NIGHTLY-MONOTONIC-DEADLINE-1). -TestClockStepBackSec shifts it once the deadline is armed.
    $t = [DateTime]::UtcNow
    if ($script:ClockStepOn) { $t.AddSeconds(-$TestClockStepBackSec) } else { $t }
}
$startedUtc = (Get-WallUtc)
# VENUE-NIGHTLY-MONOTONIC-DEADLINE-1: -MaxTotalSec is a budget of ELAPSED time, so every in-process "time left", "past the deadline" and "elapsed" decision reads this
# Stopwatch (started with $startedUtc), never a wall-clock subtraction: a backward step (NTP correction, VM resume, manual set) makes UtcNow smaller and a wall-clock
# budget re-grants what was spent. The absolute UTC $script:Deadline stays as the CROSS-PROCESS contract (-CallDeadlineUtc, -CallerDeadlineUtc, the assembler's
# MLV_HEAVY_SLOT_DEADLINE_UTC, the deadline= log line); Sync-NightlyDeadline re-derives it from the monotonic budget right before each hand-off.
$script:Sw = [Diagnostics.Stopwatch]::StartNew()
$script:BudgetSec = $null            # armed with the deadline (section 2): -MaxTotalSec, or less when the -TestSoundnessCapLeftSec seam brought it nearer
$pwshExe = [Environment]::ProcessPath
$reuseModule = Join-Path $here 'VenueStageReuse.psm1'

function Out-Line([string]$Text) { [Console]::Out.WriteLine($Text) }
function Say([string]$Text) { Out-Line ('STAGE_NIGHTLY_LOG {0} {1}' -f (Get-WallUtc).ToString('HH:mm:ssZ'), $Text) }
function Get-NightlyElapsedSec { $script:Sw.Elapsed.TotalSeconds }
# What is left of -MaxTotalSec on the monotonic clock (negative once it ran out). The ONE source of "time left" / "past the deadline" for every in-process decision.
function Get-NightlyLeftSec { $script:BudgetSec - $script:Sw.Elapsed.TotalSeconds }
function Sync-NightlyDeadline {
    # Called right before every hand-off of the absolute deadline to another process. $script:Deadline becomes now + what is LEFT of the monotonic budget, so a
    # backward wall-clock step before the hand-off can never give the child a bound later than the budget really leaves; it never moves later than it was (the
    # original start + -MaxTotalSec instant, or an earlier hand-off), so a forward step only makes the child's bound nearer, never wider.
    $d = (Get-WallUtc).AddSeconds((Get-NightlyLeftSec))
    if ($d -lt $script:Deadline) { $script:Deadline = $d }
}

# ------------------------------------------------------------------ the row every exit after the plan appends ----------------------------------------------------------
$script:Row = [ordered]@{
    schema = 'mlv-app/venue-stage-nightly/v1'; utc = $null; nightKey = $null; venue = $Venue; sourceCommit = $null; outcome = $null; exitCode = $null
    buildManifestSha256 = $null; smokeRunnerCacheDir = $null; jobIds = [ordered]@{ dllPair = $null; stage = $null; smokeRunner = $null }
    steps = [ordered]@{ dllPair = 'not-run'; assemble = 'not-run'; stage = 'not-run'; smokeRunner = 'not-run' }
    timings = [ordered]@{ dllPairSec = $null; assembleSec = $null; stageSec = $null; runnerSec = $null; totalSec = $null }
    cFreeGiB = [ordered]@{ start = $null; end = $null }; commitGiB = $null; buildDir = $null; detail = $null; reservationId = $null; reconciled = @()
}
$script:WriteRow = $false
$script:SoundnessReads = 0
$script:Mutex = $null
$script:ReservationId = $null

function Open-ReceiptStream([IO.FileMode]$Mode, [IO.FileAccess]$Access, [IO.FileShare]$Share) {
    # A few short retries ride out another opener's moment (sharing violation); anything else, or a violation that outlasts them, THROWS.
    for ($try = 1; ; $try++) {
        try { return [IO.File]::Open($ReceiptFile, $Mode, $Access, $Share) }
        catch [IO.IOException] { if ($try -ge 5) { throw }; Start-Sleep -Milliseconds 200 }
    }
}

function Add-ReceiptLine([string]$Line) {
    # The ONE receipt write. It throws when the line was not appended; every caller fails closed on that.
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $ReceiptFile) | Out-Null
    $bytes = [Text.UTF8Encoding]::new($false).GetBytes($Line + "`n")
    $fs = Open-ReceiptStream ([IO.FileMode]::Append) ([IO.FileAccess]::Write) ([IO.FileShare]::Read)
    try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }
}

function Read-ReceiptLines {
    # The receipt's non-blank lines (none when it does not exist yet). An unreadable receipt THROWS: an unknown night never admits.
    if (-not (Test-Path -LiteralPath $ReceiptFile -PathType Leaf)) { return }
    $fs = Open-ReceiptStream ([IO.FileMode]::Open) ([IO.FileAccess]::Read) ([IO.FileShare]::ReadWrite)
    try { $text = [IO.StreamReader]::new($fs, [Text.UTF8Encoding]::new($false)).ReadToEnd() } finally { $fs.Dispose() }
    $text -split "`r?`n" | Where-Object { $_.Trim() }
}

function Format-RowUtc($Value) {
    # ConvertFrom-Json turns the row's ISO utc into a DateTime on PowerShell 7; print it back as the row wrote it.
    if ($Value -isnot [DateTime]) { return [string]$Value }
    $u = $(if ($Value.Kind -eq [DateTimeKind]::Unspecified) { [DateTime]::SpecifyKind($Value, [DateTimeKind]::Utc) } else { $Value.ToUniversalTime() })
    $u.ToString('yyyy-MM-ddTHH:mm:ssZ')
}

function Get-CFree { try { [math]::Round((Get-PSDrive C).Free / 1GB, 1) } catch { $null } }
function Get-CommitGiB {
    try { $os = Get-CimInstance -ClassName Win32_OperatingSystem -OperationTimeoutSec 10 -ErrorAction Stop; [math]::Round(($os.TotalVirtualMemorySize - $os.FreeVirtualMemory) / 1MB, 1) } catch { $null }
}

function Stop-Nightly([string]$Reason, [string]$Detail = '', [string[]]$Verbatim = @(), [string]$Manifest = '') {
    # The ONE exit: the verbatim refusal text (when a gate refused), one detail line, the receipt row, then the two typed lines.
    foreach ($v in $Verbatim) { if ($v) { Out-Line $v } }
    $code = [int]$ExitCodes[$Reason]
    if ($Detail) { Out-Line "STAGE_NIGHTLY_DETAIL $Detail" }
    $r = $script:Row
    $r.utc = (Get-WallUtc).ToString('yyyy-MM-ddTHH:mm:ssZ'); $r.outcome = $Reason; $r.exitCode = $code; $r.detail = $(if ($Detail) { $Detail } else { $null })
    $r.buildManifestSha256 = $(if ($Reason -cin @('STAGE_OK', 'STAGE_SKIP_ALREADY') -and $Manifest) { $Manifest } else { $null })
    $r.timings.totalSec = [math]::Round((Get-NightlyElapsedSec), 1)
    if ($script:WriteRow) {
        $r.cFreeGiB.end = Get-CFree
        $r.reservationId = $script:ReservationId
        try { Add-ReceiptLine ($r | ConvertTo-Json -Compress -Depth 6) }
        catch {
            # FAIL CLOSED (CoS Dot b21fb3be): an outcome the receipt does not hold is never reported, least of all as STAGE_OK / 0.
            $lost = $Reason
            $Reason = 'RECEIPT_IO_FAILED'; $code = [int]$ExitCodes[$Reason]
            $held = $(if ($script:ReservationId) { "reservation $($script:ReservationId) for $($r.sourceCommit) is in the receipt and holds night $($r.nightKey)" } else { 'this call persisted no reservation' })
            $msg = "the closing $lost row was not appended to $ReceiptFile ($($_.Exception.Message)); $held"
            Out-Line "STAGE_NIGHTLY_DETAIL $msg"
            $r.outcome = $Reason; $r.exitCode = $code; $r.buildManifestSha256 = $null; $r['unpersistedOutcome'] = $lost
            $r.detail = $(if ($r.detail) { "$msg | $($r.detail)" } else { $msg })
        }
    }
    if ($script:Mutex) { try { $script:Mutex.ReleaseMutex() } catch { }; $script:Mutex.Dispose() }
    $sha = $(if ($r.sourceCommit) { $r.sourceCommit } else { 'none' })
    Out-Line "STAGE_NIGHTLY_EXIT code=$code reason=$Reason sha=$sha manifest=$(if ($r.buildManifestSha256) { $r.buildManifestSha256 } else { 'none' })"
    Out-Line ('STAGE_NIGHTLY_RESULT=' + ($r | ConvertTo-Json -Compress -Depth 6))
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r2 (adversary A2 on 90b1c58e): a share read given up on is a live foreground thread the host would wait for at exit, so a read
    # stuck on a dead SMB host held the process long after the typed exit. Everything is written; when a read was abandoned, the process ends now.
    Complete-VenueProcess -ExitCode $code
    exit $code
}

function Invoke-Bounded([scriptblock]$Script, [object[]]$ArgList, [double]$Sec) {
    # The Invoke-VenueBaseline.ps1 pattern: run a by-name share read on a worker thread and give up after $Sec seconds (a UNC path of a host that is down can block
    # for minutes). A worker still stuck when we give up is abandoned (BeginStop, no wait), never joined -- and counted (r2, A2), so Stop-Nightly ends the process.
    $ps = [powershell]::Create(); $gateRefusal = $null
    if ($null -ne $script:BudgetSec) {
        # r2 fix iteration 2 (adversary A2 on 76c7b057, siblings :330/:350/:595): no clock read in THIS thread can be atomic with BeginInvoke, and BeginStop cannot
        # retract I/O a worker already began, so the worker itself reads the same monotonic clock (the shared Stopwatch, the call's budget) as its FIRST act and
        # runs the read only while the cap has not passed: a worker launched past the deadline by a pause after the check below starts no share I/O at all.
        # r3 fix iteration 2 (adversary A1 on 78f0d7b8): the refusal carries a per-call nonce and is matched by EXACT equality below, so a read error whose text
        # merely contains the token (a path, a share name) is never taken for the gate's refusal.
        # r5 (adversary A2 on 0a9653bf): the gate keeps the parent's own floor (under 1 s of the cap left, no read starts), not only "the cap has passed": a worker
        # the parent's pause delayed to 0.2 s before the deadline started a read the parent itself would never have launched
        $gateRefusal = "VENUE_READ_NOT_STARTED $([guid]::NewGuid().ToString('N')) less than 1 s of the cap was left when the worker started; nothing was read"
        [void]$ps.AddScript('param($gateClock, $gateEndSec, $gateText, $body, [object[]]$bodyArgs) if (($gateEndSec - $gateClock.Elapsed.TotalSeconds) -lt 1.0) { throw $gateText }; & ([scriptblock]::Create($body)) @bodyArgs')
        [void]$ps.AddArgument($script:Sw); [void]$ps.AddArgument([double]$script:BudgetSec); [void]$ps.AddArgument($gateRefusal); [void]$ps.AddArgument($Script.ToString()); [void]$ps.AddArgument([object[]]@($ArgList))
    } else {
        [void]$ps.AddScript($Script.ToString())
        foreach ($a in $ArgList) { [void]$ps.AddArgument($a) }
    }
    # NIGHTLY-UMRUN-MOVE-DENIED-TOKEN-MAP-1 r2 (adversary A1 on 9ea78623, siblings :329/:558 and every Stop-ShareUnreachable caller): $Sec was sampled by the caller
    # and the process can pause between that sample and here, so what is left of the cap is read again right BEFORE the worker starts. Under 1 s (the floor every
    # read here needs) nothing is launched: a cap-cut timeout, and no worker runs, or is abandoned, past the deadline.
    if ($null -ne $script:BudgetSec) {
        $pre = (Get-NightlyLeftSec)
        if ($pre -lt 1.0) { $ps.Dispose(); return [pscustomobject]@{ ok = $false; timedOut = $true; capCut = $true; value = $null; error = "not started: $([Math]::Floor([Math]::Max(0.0, $pre) * 100.0) / 100.0) s of the cap left" } }
    }
    # r2 (adversary A2 on 9ea78623): the read is timed from just before its launch, so an answer SEEN later than the wait it was given (the parent paused after the
    # launch and the handle was already signaled) is a timed-out read, never an answer: the total cap alone let a root answer past -ProbeTimeoutSec type a denial.
    # r7 fix iteration 2 (adversary pass 15 A1 on f93fa074): the launch is also stamped on the budget clock, BEFORE $clock starts, so the wait below can take
    # both remainders from ONE read of that clock (and its launch-relative bound never ends later than $clock's)
    $launchSw = $(if ($null -ne $script:BudgetSec) { $script:Sw.Elapsed.TotalSeconds } else { 0.0 })
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $async = $ps.BeginInvoke()
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r12 (adversary A1 on 7754d16e, siblings :235/:255/:467): $Sec is a remainder the caller sampled before this call, so the wait
    # also ends at the deadline itself, sampled right before it (capCut: the deadline, not $Sec, is what ended it; the caller types that STAGE_CAP_EXCEEDED)
    # r7 (adversary pass 14 A2 on 9f176f84, read variant): the read's own bound runs from the launch, so a pause between the launch and this line is charged to
    # it. It used to be granted whole ($waitSec = $Sec), so a 4.5 s pause after launching a 5 s read waited on to the cap and called it the cap's cut.
    $waitSec = [Math]::Max(0.0, $Sec - $clock.Elapsed.TotalSeconds); $capCut = $false
    # r7 fix iteration 2 (pass 15 A1): the read's own remainder and the cap's used to be two clock reads, so a pause between them left the first one stale (a
    # 5 s read paused 4.5 s there waited on to the cap, 7 s after its launch, and called it the cap's cut). Both now come from the same read of the budget
    # clock. A pause after that read and before WaitOne stays the check-then-act gap no clock read can close.
    if ($null -ne $script:BudgetSec) {
        $nowSw = $script:Sw.Elapsed.TotalSeconds
        $ownLeft = $Sec - ($nowSw - $launchSw); $capLeft = $script:BudgetSec - $nowSw
        $waitSec = [Math]::Max(0.0, [Math]::Min($ownLeft, $capLeft)); $capCut = ($capLeft -lt $ownLeft)
    }
    if (-not $async.AsyncWaitHandle.WaitOne([TimeSpan]::FromSeconds($waitSec))) {
        try { [void]$ps.BeginStop($null, $null) } catch { }
        & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }
        return [pscustomobject]@{ ok = $false; timedOut = $true; capCut = $capCut; value = $null; error = "no answer in $([Math]::Round($waitSec, 2)) s" }
    }
    # r4 (adversary A5 on 21714abc): the answer (a value or a throw) is TAKEN first and the clocks are read AFTER it, so an answer first obtained past its own
    # bound or past the cap (the parent paused between the signal and EndInvoke) is never used: the rule Invoke-Child keeps, a clock read after the observation.
    # r4 fix iteration 1 (adversary A8 on 45bbdb76): both clocks are read in the SAME block that takes the answer, right after it and before the worker's cleanup
    # (Dispose), so the cleanup's own time is never charged to an answer taken in time. A pause between taking it and that read can only make a borderline
    # answer read as late (dropped, the safe side), never make a late one read as in time.
    $v = @(); $thrown = $null; $took = $null; $leftAt = $null
    try { $v = @($ps.EndInvoke($async)); $took = $clock.Elapsed.TotalSeconds; if ($null -ne $script:BudgetSec) { $leftAt = (Get-NightlyLeftSec) } }
    catch { $thrown = $_; $took = $clock.Elapsed.TotalSeconds; if ($null -ne $script:BudgetSec) { $leftAt = (Get-NightlyLeftSec) } }
    finally { $ps.Dispose() }
    # r3 (adversary A4 on 45237673, siblings Read-Share :359/:362 and the cache probe :608/:609): the worker's own clock gate refusing to start is the cap's cut
    # (STAGE_CAP_EXCEEDED, 50), never a share error (SHARE_UNREACHABLE, 41): the share was never asked.
    if ($null -ne $thrown) {
        $m = [string]$thrown.Exception.Message
        # EndInvoke's throw reaches here wrapped (MethodInvocationException, 'Exception calling "EndInvoke"...'), so each exception in the chain is compared
        $isGate = $false; $e = $thrown.Exception
        while ($null -ne $e) { if ($null -ne $gateRefusal -and [string]$e.Message -ceq $gateRefusal) { $isGate = $true }; $e = $e.InnerException }
        if ($isGate) { return [pscustomobject]@{ ok = $false; timedOut = $true; capCut = $true; value = $null; error = "not started: $m" } }
    }
    # r2 fix iteration 1 (adversary A1 on f17d974c): measured against the read's OWN bound ($Sec, from the launch), never the cap-shortened wait: an answer seen
    # inside both $Sec and the cap is usable; the cap-shortened wait sampled after a pause is not the read's bound.
    # r4 (A5, the absolute variant): an answer or a throw first taken past the cap is the cap's cut (the caller types STAGE_CAP_EXCEEDED), never the share's
    # answer (a late false at the cache probe or a late locked-manifest throw was SHARE_UNREACHABLE before the caller's own cap check ran)
    $pastCap = $null -ne $leftAt -and $leftAt -le 0.0
    if ($took -gt $Sec -or $pastCap) {
        # the worker is done (its handle was signaled), so nothing is abandoned; its answer is dropped unused
        # r4 fix iteration 1 (adversary A2 on 45bbdb76): whose cut it is, is decided HERE from the cap at the take: an answer past its own bound with the cap
        # still open is the share's timeout (41), never the cap's, whatever the cap-shortened wait above latched (that wait was signaled in time)
        $capCut = $pastCap
        $why = $(if ($took -gt $Sec) { "past that bound" } else { "past the cap" })
        return [pscustomobject]@{ ok = $false; timedOut = $true; capCut = $capCut; value = $null; error = "no answer in $([Math]::Round($Sec, 2)) s (one was taken $([Math]::Round($took, 2)) s after the launch, $why, and is never acted on)" }
    }
    if ($null -ne $thrown) { return [pscustomobject]@{ ok = $false; timedOut = $false; value = $null; error = $m } }
    [pscustomobject]@{ ok = $true; timedOut = $false; value = $(if ($v.Count -gt 0) { $v[0] } else { $null }); error = $null }
}

function Stop-ShareUnreachable([string]$Detail, [string]$Root = '') {
    # MINI3-CUTOVER-STATE-GAPS-1 (adversary A13): Test-Path answers $false for a share ROOT this host has no SMB credential for (System error 5), exactly as for a
    # missing cache, so every SHARE_UNREACHABLE exit asks the root first (one attribute read, bounded, never a listing) and prints the typed line verbatim when
    # it is denied. The exit stays SHARE_UNREACHABLE (41); a readable or unreachable root keeps its own detail text only.
    # NIGHTLY-UMRUN-MOVE-DENIED-TOKEN-MAP-1 r7 (adversary pass 13 A1 on 83e65d45, siblings :385/:386/:865/:879): -Root is the share the failed operation used.
    # Absent, it is the venue share. The DLL-outbox reads used to fall back to the venue share, so with -Venue bachelor a denied Ultra-Magnus root was probed
    # as Bachelor (READABLE) and never named. Every caller whose share is not the venue's now passes it, and nothing relies on PowerShell's dynamic scoping
    # (Invoke-UmRun's own $Share param shadowed $share, which is why its four exits already probed the submission share).
    $probeRoot = $(if ($Root) { $Root } else { $share })
    $state = ''
    try {
        # Bounded by what is LEFT of the total cap as well as by -ProbeTimeoutSec (adversary pass 2, A16): this probe runs after the cap may have nearly passed.
        # No floor: with under 1 s left (or the cap already passed) the probe is skipped and the plain detail is reported, so the probe can never run past the
        # cap (adversary pass 3, A9: a Max(1, ...) floor re-opened a 1 s probe after the deadline).
        # r12 A6: the -TestShareRootProbe seam takes the SAME bounded path (its text is handed to the worker and rebuilt there, so it must be self-contained); it used
        # to run synchronously outside Invoke-Bounded, past both limits.
        $rbSec = [Math]::Min([int]$ProbeTimeoutSec, [int](Get-RemainingSec))
        if ($rbSec -ge 1) {
            $probeText = $(if ($TestShareRootProbe) { $TestShareRootProbe.ToString() } else { '' })
            $rb = Invoke-Bounded { param($mod, $r, $pt) Import-Module -Name $mod -Force -DisableNameChecking; if ($pt) { (Get-ShareRootAccess -Root $r -Probe ([scriptblock]::Create($pt))).State } else { (Get-ShareRootAccess -Root $r).State } } @($shareRootModule, $probeRoot, $probeText) $rbSec
            # r18 merge of #814: an answer that arrived after the deadline is never acted on (#814's rule for every share read), so it adds no typed line.
            if ($rb.ok -and (Get-NightlyLeftSec) -gt 0.0) { $state = [string]$rb.value }
        }
    } catch { $state = '' }
    if ($state -ceq 'ACCESS_DENIED') { Stop-Nightly 'SHARE_UNREACHABLE' "$Detail (the share root $probeRoot cannot be read: access denied, not a missing share; store the SMB credential for that host with cmdkey, tools\workstation\README.md step 6b)" -Verbatim @("SHARE_ACCESS_DENIED $probeRoot") }
    Stop-Nightly 'SHARE_UNREACHABLE' $Detail
}

function Get-ProbeSec([string]$What) {
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r2 (adversary A3 on 90b1c58e): -MaxTotalSec is the total wall-clock cap, so every share probe gets min(-ProbeTimeoutSec,
    # what is left of it), in seconds with their fraction. Under 1 s left there is no read to make: the cap ran out (STAGE_CAP_EXCEEDED), nothing more is read or written.
    $left = (Get-NightlyLeftSec)
    if ($left -lt 1.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the $MaxTotalSec s cap ran out before $What could be read ($([Math]::Floor([Math]::Max(0.0, $left) * 100.0) / 100.0) s left)" }
    [Math]::Min([double]$ProbeTimeoutSec, $left)
}

function Read-Share([string]$What, [scriptblock]$Script, [object[]]$ArgList, [string]$Root = '') {
    # A bounded by-name read; a share that does not answer ends the call SHARE_UNREACHABLE (STAGE_CAP_EXCEEDED when what it was given was the rest of the cap).
    # r7 (pass 13 A1 siblings): -Root names the share read (absent: the venue share), and the root probe of a failed read asks that share.
    $sec = Get-ProbeSec $What
    $b = Invoke-Bounded $Script $ArgList $sec
    if ($b.timedOut -and ($sec -lt $ProbeTimeoutSec -or $b.capCut)) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "reading $What : $($b.error), the rest of the $MaxTotalSec s cap" }
    # MINI3-CUTOVER-STATE-GAPS-1 (kept through the r18 merge of #814): both SHARE_UNREACHABLE exits go through Stop-ShareUnreachable (root probe, typed line).
    if ($b.timedOut) { Stop-ShareUnreachable "reading $What : $($b.error)" -Root $Root }
    if (-not $b.ok) { Stop-ShareUnreachable "reading $What failed: $($b.error)" -Root $Root }
    # r9 fix iteration (adversary A1 on be203fe6, sibling): an answer that arrived after the deadline is never acted on
    $past = -(Get-NightlyLeftSec)
    if ($past -ge 0.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "reading $What answered $([Math]::Round($past, 2)) s after the $MaxTotalSec s cap ran out; an answer past the cap is never acted on" }
    $b.value
}

$HashByName = {
    param($p)
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r13 (Grok G19 class on #814): the worker runspace does not inherit this script's EAP, so it is set here, as VenueChain.psm1's
    # canonical read sets it: a build.json that exists but cannot be read (a writer holding it open) fails the read with its own error, and Read-Share types it
    # SHARE_UNREACHABLE. Under the default Continue it came back present=$false: step 4 built as if the cache were empty and the verifies said "hashes MISSING".
    $ErrorActionPreference = 'Stop'
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { return [pscustomobject]@{ present = $false; hash = $null; text = $null } }
    $bytes = [IO.File]::ReadAllBytes($p)
    [pscustomobject]@{ present = $true; hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)).ToLowerInvariant(); text = [Text.Encoding]::UTF8.GetString($bytes) }
}
$PathByName = { param($p, $kind) if ($kind -eq 'dir') { Test-Path -LiteralPath $p -PathType Container } else { Test-Path -LiteralPath $p -PathType Leaf } }
$DllReuseByName = { param($mod, $outbox, $id, $sha, $suffix) Import-Module -Name $mod -Force; Get-DllPairReuse -Outbox $outbox -JobId $id -Sha $sha -JobIdSuffix $suffix }
$StageReuseByName = { param($mod, $path, $id, $sha, $kind) Import-Module -Name $mod -Force; Get-StageReuse -ResultPath $path -JobId $id -Sha $sha -Kind $kind }

function Read-StagedSoundness([string]$When, [switch]$FinalVerify) {
    # THE ONE soundness read of this driver (step 4's "already in the cache" and step 8's reuse both take it): Get-VenueStagedBuildManifest -VerifyArtifacts, the
    # read the lease batch guards with and the one that embeds the leg's claim-shape predicate (Get-AttrCudaBuildManifestClaimSha256). Bounded like every share
    # probe here: r2 (A3 on 90b1c58e) by min(-ProbeTimeoutSec, what is left of -MaxTotalSec). r3 (adversary A2 on ce5a0380): STAGE_CAP_EXCEEDED only when the cap
    # really ran out during the read (under the 1 s Get-ProbeSec needs for any read); a read that failed with time left is an UNREACHABLE answer the caller types.
    $soundSec = Get-ProbeSec "the soundness of the staged build of $commit"
    $atSeam = ($TestSoundnessCapAt -ieq 'first' -and $script:SoundnessReads -eq 0) -or ($TestSoundnessCapAt -ieq 'final' -and $FinalVerify)
    # r12 fix iteration 2 (adversary A1 on 95274c68): the test-only seam may only bring the deadline NEARER, never move it later than -MaxTotalSec put it
    # (VENUE-NIGHTLY-MONOTONIC-DEADLINE-1: the budget is the monotonic one; the absolute instant is re-derived from it at the hand-off below.)
    if ($atSeam -and $TestSoundnessCapLeftSec -ge 0) { $seamBudget = (Get-NightlyElapsedSec) + $TestSoundnessCapLeftSec; if ($seamBudget -lt $script:BudgetSec) { $script:BudgetSec = $seamBudget } }
    # r6 (Grok G6/G7 on #814): the manifest read keeps that probe bound, and the artifact hash (the package zip, exe and dll over SMB) gets its OWN budget, the
    # lease batch plan preflight's (-ArtifactTimeoutSec 300, Invoke-VenueLeaseBatch.ps1), never past what is left of -MaxTotalSec (-CallCapSec). r4/r5 hashed all
    # three inside the one 30 s probe, so a sound build whose package hashed slower than that was SHARE_UNREACHABLE at step 4 (G6) and at the final verify (G7).
    $capSec = [Math]::Max(0.0, (Get-NightlyLeftSec))
    # r8 fix iteration 2 (adversary A1 on ad703c59): -CallCapSec 0 means NO cap to Get-VenueStagedBuildManifest, so a cap that ran out after Get-ProbeSec is never handed
    # over as 0 (a 300 s artifact hash then ran unbounded and a STAGED answer past the cap was STAGE_SKIP_ALREADY). Under the 1 s any read needs: no read, the cap ran out.
    # r9 (Grok G13 on #814): the final verify runs after the stage job was submitted, so its refusals say so (the wording of the final verify's cap refusal below it).
    # r9 fix iteration (adversary A2 on be203fe6): only when THIS call submitted one; an in-cache build or a reused one reaches the final verify with no stage job.
    $notDone = $(if (-not $FinalVerify) { 'nothing was submitted' } elseif ($script:Row.steps.stage -cin @('staged', 'staged-suffix')) { 'the stage job was submitted; not recorded as staged' } else { 'this call submitted no stage job; not recorded as staged' })
    if ($capSec -lt 1.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the $MaxTotalSec s cap ran out before the soundness read of the staged build of $commit $When could start ($([Math]::Floor($capSec * 100.0) / 100.0) s left); $notDone" }
    # the test-only -TestSoundnessReadDelayMs stalls the call's FIRST soundness read only (step 4's when a build.json is there, else step 8's), never the final verify's
    if ($atSeam -and $TestSoundnessPostCapDelayMs -gt 0) { Start-Sleep -Milliseconds $TestSoundnessPostCapDelayMs }
    Say "the soundness read of the staged build of $commit $When starts (the manifest read at most $([Math]::Round($soundSec, 2)) s, the whole read at most $([Math]::Round($capSec, 2)) s, what is left of the cap)"
    $script:SoundnessReads++
    $delayMs =$(if ($script:SoundnessReads -eq 1) { $TestSoundnessReadDelayMs } else { 0 })
    $artDelayMs = $(if (($TestSoundnessArtifactDelayAt -ieq 'first' -and $script:SoundnessReads -eq 1) -or ($TestSoundnessArtifactDelayAt -ieq 'final' -and $FinalVerify)) { $TestSoundnessArtifactDelayMs } else { 0 })
    # r1 fix iteration 1 (adversary A1 on c253316d): the UTC instant is read back against the MODULE's own wall clock, so a correction landing between this projection and
    # that read moves what the module sees. The read is therefore ALSO handed the monotonic budget itself (-CallBudgetClock/-CallBudgetEndSec, the form the lease batch
    # uses): the module takes the least of -CallCapSec, that and the instant, and no wall clock can move the second. -CallDeadlineUtc stays as the cross-process contract.
    Sync-NightlyDeadline
    if ($TestWallStepAfterSyncSec -ne 0) { & (Get-Module VenueChain) { param($s) $script:VenueTestUtcStepSec = $s } $TestWallStepAfterSyncSec }
    $r = try { Get-VenueStagedBuildManifest -AgentShare $share -SourceCommit $commit -VerifyArtifacts -TimeoutSec $soundSec -ArtifactTimeoutSec 300 -CallCapSec $capSec -CallDeadlineUtc $script:Deadline -CallBudgetClock $script:Sw -CallBudgetEndSec $script:BudgetSec -TestReadDelayMs $delayMs -TestArtifactDelayMs $artDelayMs } catch { [pscustomobject]@{ state = 'UNREACHABLE'; error = ($_.Exception.Message -replace '\s+', ' ') } }
    $leftAfter = (Get-NightlyLeftSec)
    if ($r.state -ceq 'UNREACHABLE' -and $leftAfter -lt 1.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the soundness read of the staged build of $commit $When ran to the end of the $MaxTotalSec s cap (the manifest read $([Math]::Round($soundSec, 2)) s, the artifact hash at most 300 s, $([Math]::Round($capSec, 2)) s in all) and the cap ran out with no answer ($([Math]::Floor([Math]::Max(0.0, $leftAfter) * 100.0) / 100.0) s left): $($r.error); $notDone" }
    # r9 fix iteration (adversary A1 on be203fe6): the module bounds the read by -CallCapSec on its OWN clock, started when it is called, so a scheduling delay
    # between the cap sample above and the call lets an answer arrive after the deadline. An answer past the cap is never acted on, a STAGED one included (it was
    # STAGE_SKIP_ALREADY at step 4 and a reuse at step 8 past the cap).
    if ($leftAfter -le 0.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the soundness read of the staged build of $commit $When answered $($r.state) $([Math]::Round(-$leftAfter, 2)) s after the $MaxTotalSec s cap ran out; an answer past the cap is never acted on; $notDone" }
    $r
}

function Test-StagedSound($Read, [string]$Hash) {
    # sound = STAGED, no content or artifact problem, and the same manifest bytes the by-name read hashed
    $null -ne $Read -and $Read.state -ceq 'STAGED' -and $Read.contentProblem -ceq '' -and $Read.artifactProblem -ceq '' -and $Read.sha256 -ceq $Hash
}

function Format-StagedSoundness($Read) { "state=$($Read.state) manifest=$($Read.sha256) content=[$($Read.contentProblem)] artifacts=[$($Read.artifactProblem)] error=[$($Read.error)]" }

function Get-RemainingSec { [int][Math]::Floor((Get-NightlyLeftSec)) }

function Stop-ChildNotStarted([string]$Label) {
    $left = [Math]::Floor([Math]::Max(0.0, (Get-NightlyLeftSec)) * 100.0) / 100.0
    Stop-Nightly 'STAGE_CAP_EXCEEDED' "$Label was not started: $left s of the $MaxTotalSec s cap were left (a child needs more than 2 s); no child ran, nothing was submitted by it"
}

function Invoke-Child([string]$Label, [string]$Script, [string[]]$ArgList, [string]$CommandText = '', [hashtable]$ChildEnv = @{}) {
    # One child process, bounded by what is left of -MaxTotalSec, killed with its tree past it. Its output is kept in the call's work dir.
    # -CommandText runs a script text (-EncodedCommand) instead of -File <Script> <ArgList>. -ChildEnv sets variables in THIS child's environment
    # only; this process's own environment is never written (adversary 8eb98036-A3 sibling).
    # r2 fix iteration 1 (adversary A3 on f17d974c, siblings :592/:717/:764/:800/:868): a child the cap leaves no room for is never started, and that is typed HERE
    # (STAGE_CAP_EXCEEDED, nothing started) instead of handed back as timedOut: every caller reads timedOut as "it ran and was killed at the cap", so a refused
    # um-run launch was STAGE_UNRESOLVED ("the agent may still own" a job no child ever submitted) and a refused generator "outlived the cap".
    # r4 fix iteration 1 (adversary A4 on 45bbdb76): compared as the exact seconds left, never their integer floor, so 2.9 s left is "more than 2 s", as typed
    $remainSec = (Get-NightlyLeftSec)
    if ($remainSec -le 2.0) { Stop-ChildNotStarted $Label }
    $psi = [Diagnostics.ProcessStartInfo]::new($pwshExe)
    $argv = $(if ($CommandText) { @('-NoProfile', '-NonInteractive', '-EncodedCommand', [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($CommandText))) } else { @('-NoProfile', '-NonInteractive', '-File', $Script) + $ArgList })
    foreach ($a in $argv) { [void]$psi.ArgumentList.Add([string]$a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
    foreach ($k in $ChildEnv.Keys) { $psi.Environment[[string]$k] = [string]$ChildEnv[$k] }
    # NIGHTLY-UMRUN-MOVE-DENIED-TOKEN-MAP-1 r2 (adversary A1 on 9ea78623, sibling :415): the process can pause between the sample above and the start, so what is
    # left is sampled again right before it; the child is bounded by that, and never started with 2 s or less of the cap left
    $remainSec = (Get-NightlyLeftSec)
    if ($remainSec -le 2.0) { Stop-ChildNotStarted $Label }
    $p = [Diagnostics.Process]::Start($psi)
    $p.StandardInput.Close()
    $outTask = $p.StandardOutput.ReadToEndAsync(); $errTask = $p.StandardError.ReadToEndAsync()
    # r2 fix iteration 1 (adversary A2 on f17d974c): no clock read can be atomic with the start, so a pause right after the check above can still start the child
    # past the cap. What is left is read again AFTER the start and bounds the wait, with no floor (the old Max(1000, ...) gave even a child started past the
    # cap a full second): a child that started past the cap is killed at once and typed as killed at the cap, never left to run.
    # r4 (adversary A4 on 21714abc): read after the pipe setup too, right before the wait it bounds, so a pause in that setup grants no fresh seconds past the cap.
    # r4 fix iteration 1 (adversary A4 on 45bbdb76): the wait is this last sample alone, in whole milliseconds; the old Min with the integer floor of an earlier
    # sample cut up to a second off the child's real remainder (3.85 s left waited 3 s and killed a child that would have answered in time). The cap clock is
    # monotonic, so this sample is never later than any earlier one.
    $waitMs = [int][Math]::Max(0.0, [Math]::Floor((Get-NightlyLeftSec) * 1000.0))
    $timedOut = -not $p.WaitForExit($waitMs)
    # r8 fix iteration 1 (adversary pass 17 A1 on c0cc74f1, siblings: every caller's cap exit): a clock read right AFTER the wait. An exit the wait saw while
    # the cap had not passed was observed IN TIME, so a later step that crosses the cap (taking the output, the log step) is never reported as the child
    # outliving the cap. $capPassedAt names the step after which the cap was seen to pass: 'output' (the output was taken past it, so it is never read) or
    # 'log' (the output was taken in time; the cap passed in the log step or around it).
    $exitInTime = (-not $timedOut) -and ((Get-NightlyLeftSec) -gt 0.0); $capPassedAt = ''
    # r3 fix iteration 2 (adversary A5 on 78f0d7b8): "killed" only when this call's kill ran on a live child AND the child is gone afterwards; a child that had
    # already exited on its own (it is not killed), or one the kill did not end (still running), is never reported as killed.
    # r4 (adversary A1 on 21714abc): Windows Kill(true) returns normally on a process that already exited (the child can exit on its own between HasExited and
    # TerminateProcess), so Kill returning proves nothing. Killed is read from the exit the kill LEAVES: TerminateProcess ends the child with -1 (0xFFFFFFFF); a
    # child that exited on its own keeps its own code (the children here exit 0..255; a child that itself exits -1 at that instant is the one shape not told apart).
    # r4 fix iteration 1 (adversary A6 on 45bbdb76): Kill(true) terminates the root first and THEN throws (AggregateException) when a descendant cannot be
    # ended, so a throw does not mean the root was not killed. The attempt counts as made once it was asked for on a live root; the -1 exit says the root was
    # killed; the throw's text is kept and named in the result, so a descendant the kill could not end is never dropped.
    $killed = $false; $killError = ''
    if ($timedOut) {
        $killTried = $false
        if (-not $p.HasExited) { $killTried = $true; try { $p.Kill($true) } catch { $killError = ([string]$_.Exception.Message -replace '\s+', ' ').Trim() } }
        $gone = $p.WaitForExit(15000)
        $killed = $killTried -and $gone -and $p.ExitCode -eq -1
    }
    # r2 fix iteration 2 (adversary A1 on 76c7b057, siblings :605/:730/:777/:813/:881): the parent can pause after the read above while the child runs on and exits
    # past the cap, and WaitForExit then sees an exit. An exit SEEN past the cap is never acted on (the rule for every answer here): it is typed as past the cap,
    # its exit code and output are not used (um-run's UMRUN_RETURNED past the deadline was accepted as a submission).
    # r3 (adversary A3 on 45237673, siblings :743/:826 and the log label): such a child exited on its own, nobody killed it, so it is typed apart (killed=$false,
    # its log says exit-seen-past-cap with the code it really returned) and no caller says "was killed" about it.
    [void]$outTask.Wait(15000); [void]$errTask.Wait(15000)
    $out = $(if ($outTask.IsCompleted) { $outTask.Result } else { '' }); $err = $(if ($errTask.IsCompleted) { $errTask.Result } else { '' })
    # r3 fix iteration 2 (adversary A6 on 78f0d7b8): the past-cap check runs AFTER the output is collected (a parent pause, or a held inherited pipe, can put the
    # collection past the cap), so output first SEEN past the cap is never consumed as the child's answer.
    # r4 (adversary A2 on 21714abc): after the output is TAKEN (.Result), not only waited for, and once more after the log write below (a stalled synchronous
    # write). The rule for every answer here: what classifies a result is a clock read taken AFTER the result was observed. Past it the caller only matches text
    # it already holds, so a pause there changes no observation.
    if (-not $timedOut -and (Get-NightlyLeftSec) -le 0.0) { $timedOut = $true; $capPassedAt = 'output' }
    $exitLabel = $(if ($killed) { 'killed-at-cap' } elseif ($timedOut -and $p.HasExited -and $exitInTime) { "exit-seen-in-time (code $($p.ExitCode); the cap passed before it was used, not acted on)" } elseif ($timedOut -and $p.HasExited) { "exit-seen-past-cap (code $($p.ExitCode), not acted on)" } elseif ($timedOut) { 'still-running-at-cap (kill not confirmed)' } else { $p.ExitCode })
    if ($killError) { $exitLabel = "$exitLabel (the tree kill reported: $killError; a descendant may outlive it)" }
    $logPath = Join-Path $script:WorkDir "$Label.log"
    # r5 (adversary A5 on 0a9653bf, sibling :522): a failed write is never silent, and the result only names what THIS write left in the log
    # r6 (adversary A2 on 0623953d, siblings :686/:860/:896/:897/:965, the callers that point at this log): the write is a stage operation like any share read
    # (an SMB -BuildRoot can stall it), so it runs on a worker bounded by what is LEFT of the cap (Invoke-Bounded: under 1 s left it is never started, and a
    # write still running at the deadline is abandoned and counted). A child seen past the cap therefore leaves no log; its result says so, never a stall.
    # The worker runspace does not inherit this script's EAP (the $HashByName rule): under its default Continue a failed write came back ok, so it is Stop here.
    $logError = ''
    $lw = Invoke-Bounded { param($lp, $lt) $ErrorActionPreference = 'Stop'; [IO.File]::WriteAllText($lp, $lt) } @($logPath, "exit=$exitLabel`n$out$(if ($err) { "`n--- stderr ---`n$err" })") ([Math]::Max(0.0, (Get-NightlyLeftSec)))
    # r6 fix iteration 1 (adversary A4 on 5e5b805b, siblings :540/:543): $logError is the WHOLE phrase after "the log <path>", and it says only what is known: a
    # write never started wrote nothing; a write that threw failed; a write whose answer did not come (or came past the cap) may have landed, in whole or in
    # part, so what the log holds is not known (a late take is never read as "could not be written").
    if (-not $lw.ok) {
        $why = ([string]$lw.error -replace '\s+', ' ').Trim()
        $logError = $(if ($why -like 'not started:*') { "was not written ($why)" } elseif ($lw.timedOut) { "write did not answer inside the cap ($why); what the log holds is not known (this call's text, part of it, or an older call's)" } else { "could not be written ($why)" })
        # r6 fix iteration 1 (adversary A5 on 5e5b805b, siblings: every caller's success path): the failure is printed here, once, as a typed line, so no caller
        # (a success path included: STAGE_SKIP_ALREADY, a reuse, OK from um-run) can drop it
        [Console]::Out.WriteLine("STAGE_NIGHTLY_CHILD_LOG_NOT_WRITTEN label=$Label log=$logPath $logError")
    }
    if (-not $timedOut -and (Get-NightlyLeftSec) -le 0.0) {
        # the write stalled past the cap: the exit was not delivered in time, so it is typed past the cap.
        # r5 (adversary A5 on 0a9653bf, siblings :528/:531): the log is NOT written a second time. A second synchronous write once the deadline was observed is one
        # more unbounded stage operation the cap no longer covers (an SMB -BuildRoot can stall it). The result says what the log holds instead: the exit this
        # write recorded (it is not acted on), or that the write failed, never a label this call did not write (r4 it1 A7 claimed an in-time label after a
        # failed first write, when the log held only older text).
        # r8 (adversary pass 16 A3 on 677db389, siblings :721/:896/:932/:1001): the exit and the output were observed IN TIME (the check above passed after
        # they were taken); the cap passed in the log step or around it. The result stays past the cap (nothing acts on it), but it says so apart
        # (endedInTime, capPassedAt 'log', the exit seen in time), so no caller reports a child that ended in time as one that outlived the cap.
        # r8 fix iteration 1 (pass 17 A3): the label never says the exit was seen past the cap, and never that the log write is what crossed it (the write may
        # have ended in time, or never started, before a pause put the check past the cap); the log phrase says what is known of the write.
        $timedOut = $true; $capPassedAt = 'log'
        $exitLabel = "exit-seen-in-time (code $($p.ExitCode); the cap passed before it was used, not acted on)" + $(if ($logError) { "; the log $logPath $logError" } else { "; the log $logPath was written before the cap was seen to pass and names exit=$($p.ExitCode), which is not acted on" })
    } elseif ($timedOut -and $logError) { $exitLabel = "$exitLabel; the log $logPath $logError" }
    # r5 fix iteration 2 (adversary A2 on e267bc13): an in-time result whose log write failed is never silent either: logError names it on EVERY result (the
    # log may still hold an older call's text), and the callers' failure exits name it beside the log they point at
    [pscustomobject]@{ label = $Label; exit = $(if ($timedOut) { $null } else { $p.ExitCode }); timedOut = $timedOut; killed = $killed; capState = $(if ($timedOut) { $exitLabel } else { '' }); started = $true; out = $out; err = $err; logError = $(if ($logError) { "the log $logPath $logError" } else { '' })
        endedInTime = ($timedOut -and $exitInTime); capPassedAt = $capPassedAt; exitSeenInTime = $(if ($timedOut -and $exitInTime) { $p.ExitCode } else { $null }) }
}

function Get-LastLine([string]$Text, [string]$Pattern) { @($Text -split "`r?`n" | Where-Object { $_ -match $Pattern }) | Select-Object -Last 1 }

# ------------------------------------------------------------------ 1. the plan ----------------------------------------------------------------------------------------
$repo = $(if ($RepoRoot) { $RepoRoot } else { (Resolve-Path (Join-Path $here '..\..\..')).Path })
$mainRoot = Get-VenueMainRoot -From $repo
$tablePath = $(if ($VenueTablePath) { $VenueTablePath } else { Join-Path $here 'venues.json' })
$canonicalReceipt = [IO.Path]::GetFullPath((Join-Path $mainRoot '.claude-state\dual-venue\stage-nightly.jsonl'))
if (-not $ReceiptFile) { $ReceiptFile = $canonicalReceipt }
if (-not $GateDir) { $GateDir = Join-Path $mainRoot '.claude-state\hub-autopilot' }
$profiling = [IO.Path]::GetFullPath((Join-Path $here '..'))
$UmRun = $(if ($UmRunScript) { $UmRunScript } else { Join-Path $profiling 'um-run.ps1' })
$DllGen = $(if ($DllJobScript) { $DllJobScript } else { Join-Path $profiling 'ultramagnus\playback-attr-3-cuda-dll-job.ps1' })
$Assembler = $(if ($AssembleScript) { $AssembleScript } else { Join-Path $profiling 'bachelor\playback-attr-3-cuda-assemble.ps1' })
$StageGen = $(if ($StageJobScript) { $StageJobScript } else { Join-Path $profiling 'bachelor\playback-attr-3-cuda-stage-job.ps1' })
$SmokeGen = $(if ($SmokeRunnerJobScript) { $SmokeRunnerJobScript } else { Join-Path $profiling 'bachelor\attr3-stage-smoke-runner-job.ps1' })

$table = try { Read-DvVenueTable $tablePath } catch { Stop-Nightly 'USAGE' $_.Exception.Message }
$venueEntry = $table.venues.PSObject.Properties[$Venue]
if ($null -eq $venueEntry) { Stop-Nightly 'USAGE' "venues.json has no venue '$Venue'" }
$umEntry = $table.venues.PSObject.Properties['ultra-magnus']
if ($null -eq $umEntry) { Stop-Nightly 'USAGE' "venues.json has no venue 'ultra-magnus' (the DLL pair is always built there)" }
$share = $(if ($AgentShare) { $AgentShare } else { [string]$venueEntry.Value.agentShare }).TrimEnd('\')
$dllShare = $(if ($AgentShare) { $AgentShare } else { [string]$umEntry.Value.agentShare }).TrimEnd('\')
$agentRoot = [string]$venueEntry.Value.agentRoot
$receiptCert = Test-DvLocalReceiptRoot -Path $ReceiptFile
if (-not $receiptCert) { Stop-Nightly 'USAGE' "-ReceiptFile must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory (board-local state): $ReceiptFile" }
$ReceiptFile = $receiptCert   # r4 A2: write to the path that was certified
if (-not $AgentShare -and [IO.Path]::GetFullPath($ReceiptFile) -ine $canonicalReceipt) {
    Stop-Nightly 'USAGE' "the real $Venue share takes only the canonical receipt $canonicalReceipt (the once-per-night reservations live there and nowhere else); -ReceiptFile '$ReceiptFile' is refused"
}
$buildRootFull = [IO.Path]::GetFullPath($BuildRoot).TrimEnd('\')
foreach ($root in @($mainRoot, $repo)) {
    $rf = [IO.Path]::GetFullPath($root).TrimEnd('\')
    if ($buildRootFull -ieq $rf -or $buildRootFull.StartsWith($rf + '\', [StringComparison]::OrdinalIgnoreCase)) { Stop-Nightly 'USAGE' "-BuildRoot '$BuildRoot' is inside the checkout '$rf'; this driver never builds in a checkout" }
}

$now = $(if ($NowUtc) { [DateTime]::Parse($NowUtc, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AdjustToUniversal -bor [Globalization.DateTimeStyles]::AssumeUniversal) } else { $startedUtc })
$nightEdge = $now.Date.AddHours(8)
if ($now -ge $nightEdge) { $nightEdge = $nightEdge.AddDays(1) }
$nightKey = $nightEdge.ToString('yyyy-MM-dd')
$script:Row.nightKey = $nightKey
$script:WriteRow = -not $WhatIf

$commit = $SourceCommit
if (-not $commit) {
    $ref = (& $GitExe -C $repo rev-parse --verify --quiet 'refs/remotes/fork/master^{commit}' 2>$null)
    if ($LASTEXITCODE -ne 0 -or [string]$ref -cnotmatch '^[0-9a-f]{40}$') { Stop-Nightly 'SOURCE_COMMIT_UNRESOLVED' 'refs/remotes/fork/master does not resolve; pass -SourceCommit <40-hex> or fetch fork first (this driver never fetches)' }
    $commit = [string]$ref
}
$script:Row.sourceCommit = $commit
$names = Get-AttrCudaArtifactNames -SourceCommit $commit
$s12 = $names.shortSha
$cache = "$share\cache"
$cacheBuildJson = Join-Path $cache $names.buildManifestName
$buildDir = Join-Path $BuildRoot "build-$s12"
$dllBaseId = Get-AttrCudaDllPairJobId -SourceCommit $commit
$dllId = Get-AttrCudaDllPairJobId -SourceCommit $commit -JobIdSuffix $DllJobIdSuffix
$dllGenArgs = @('-SourceCommit', $commit)
if ($DllJobIdSuffix) { $dllGenArgs += @('-JobIdSuffix', $DllJobIdSuffix) }
$stageDefaultId = "playback-attr-3-cuda-stage-$s12"
# The ONLY leaf names this driver ever hands um-run as side files: this sha's build package (the DLL-pair source zip and the four artifacts the stage job verifies).
$PackageSideNames = @("$dllId-source.zip", $names.packageZipName, $names.exeName, $names.reconName, $names.buildManifestName)

if ($WhatIf) {
    Out-Line "STAGE_NIGHTLY_PLAN venue=$Venue sourceCommit=$commit nightKey=$nightKey agentShare=$share agentRoot=$agentRoot buildRoot=$BuildRoot receiptFile=$ReceiptFile maxTotalSec=$MaxTotalSec (plan only: nothing is built, submitted, probed or written)"
    Out-Line "STAGE_NIGHTLY_PLAN_STEP 1/4 dll-pair harvest $dllShare\outbox\$dllId.artifacts when that single-use JobId already built this sha, else $DllGen $($dllGenArgs -join ' ') then $UmRun -JobId $dllId -AgentShare $dllShare"
    Out-Line "STAGE_NIGHTLY_PLAN_STEP 2/4 assemble $Assembler -SourceCommit $commit -DllPairDir <the DLL-pair artifacts> -OutDir $buildDir (build-guard; skipped when the cache already holds this sha)"
    Out-Line "STAGE_NIGHTLY_PLAN_STEP 3/4 stage $StageGen -AgentRoot $agentRoot [-JobIdSuffix n<yyyyMMddHHmm> when $stageDefaultId is spent and the cache does not hold the manifest] then $UmRun -AgentShare $share; verify $cacheBuildJson by name"
    Out-Line "STAGE_NIGHTLY_PLAN_STEP 4/4 smoke-runner $SmokeGen -AgentRoot $agentRoot then $UmRun -AgentShare $share (skipped when $cache\<CACHE_DIR_NAME> exists)"
    Out-Line "STAGE_NIGHTLY_PLAN_GATES $GateDir\disk-floor.ps1 $GateDir\host-commit-gate.ps1; once per night: $ReceiptFile"
    Stop-Nightly 'PLAN_ONLY'
}

# ------------------------------------------------------------------ 2. once per night, one driver at a time --------------------------------------------------------------
$script:Deadline = $startedUtc.AddSeconds($MaxTotalSec)
$script:BudgetSec = [double]$MaxTotalSec
$script:ClockStepOn = ($TestClockStepBackSec -gt 0)
$script:Row.cFreeGiB.start = Get-CFree
$script:Row.commitGiB = Get-CommitGiB
# One driver per VENUE. No caller-selected path is in the name (CoS Dot b21fb3be): two -ReceiptFile values can no longer stage one venue side by side. Only the
# offline -AgentShare seam adds a hash of that share, so a temp-dir test never contends with a real nightly on the board host (production passes no -AgentShare).
$seamTag = $(if ($AgentShare) { '-seam-' + [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes(([IO.Path]::GetFullPath($share)).ToLowerInvariant()))).Substring(0, 12).ToLowerInvariant() } else { '' })
$mutexName = 'Global\MLV-VenueStageNightly-' + $Venue + $seamTag
$mtx = [Threading.Mutex]::new($false, $mutexName)
$got = $false
try { $got = $mtx.WaitOne(0) } catch [Threading.AbandonedMutexException] { $got = $true }
if (-not $got) { $mtx.Dispose(); Stop-Nightly 'AGENT_BUSY' "another Invoke-VenueStageNightly for $Venue holds $mutexName" }
$script:Mutex = $mtx

# Once per night counts RESERVATIONS, not only successes: a STAGE_RESERVED row holds its night for its sha whether its call ended STAGE_OK, failed, or never
# wrote its closing row. A reservation no row closes is reconciled here (listed in this call's row); it still holds the night unless it is this sha's, which resumes.
$receiptLines = try { @(Read-ReceiptLines) } catch { Stop-Nightly 'RECEIPT_IO_FAILED' "the receipt $ReceiptFile could not be read for the once-per-night check ($($_.Exception.Message)); an unknown night never admits" }
$reservations = [ordered]@{}
$built = $null
$n = 0
foreach ($line in $receiptLines) {
    $n++
    $prev = try { $line | ConvertFrom-Json } catch { $null }
    if ($null -eq $prev -or [string]$prev.nightKey -cne $nightKey -or [string]$prev.venue -cne $Venue) { continue }
    $rid = [string]$prev.reservationId
    if ([string]$prev.outcome -ceq 'STAGE_RESERVED') {
        if (-not $rid) { $rid = "unnamed-line-$n" }
        $reservations[$rid] = [ordered]@{ reservationId = $rid; sourceCommit = [string]$prev.sourceCommit; utc = (Format-RowUtc $prev.utc); endedAs = $null }
    } elseif ($rid -and $reservations.Contains($rid)) {
        $reservations[$rid].endedAs = [string]$prev.outcome
    }
    if ([string]$prev.outcome -ceq 'STAGE_OK' -and -not [string]::Equals([string]$prev.sourceCommit, $commit, [StringComparison]::Ordinal) -and -not $built) { $built = $prev }
}
$script:Row.reconciled = @(foreach ($x in @($reservations.Values | Where-Object { -not $_.endedAs })) {
    [ordered]@{ reservationId = $x.reservationId; sourceCommit = $x.sourceCommit; utc = $x.utc; state = 'incomplete' }
})
if ($built) {
    Stop-Nightly 'NIGHT_ALREADY_BUILT' "night $nightKey already staged $([string]$built.sourceCommit) on $Venue at $(Format-RowUtc $built.utc); at most one build per night"
}
$holder = @($reservations.Values | Where-Object { -not [string]::Equals([string]$_.sourceCommit, $commit, [StringComparison]::Ordinal) }) | Select-Object -First 1
if ($holder) {
    $how = $(if ($holder.endedAs) { "ended $($holder.endedAs)" } else { 'never completed (no row closes it: its call died, or its closing row was lost)' })
    Stop-Nightly 'NIGHT_RESERVED' "night $nightKey on $Venue is held by reservation $($holder.reservationId) for $($holder.sourceCommit) at $($holder.utc), which $how; at most one commit per night, so $commit is not staged tonight (the hub inspects the $Venue cache)"
}
if ($script:Row.reconciled.Count -gt 0) { Say "resuming $commit over its incomplete reservation(s) $(($script:Row.reconciled | ForEach-Object { $_.reservationId }) -join ', ')" }

# ------------------------------------------------------------------ 3. the venue is free and the share answers ------------------------------------------------------------
function Assert-VenueFree([string]$Before) {
    $status = Get-VenueClaimStatus -Venue $Venue -ClaimDir $ClaimDir
    $liveTickets = @($status.tickets | Where-Object { $_.state -cne 'STALE' })
    if ($status.claim.state -cin @('LIVE', 'BUSY') -or $liveTickets.Count -gt 0) {
        $holder = $(if ($status.claim.claim) { "pid=$($status.claim.claim.ownerPid) runDir=$($status.claim.claim.runDir)" } else { "claimState=$($status.claim.state)" })
        Stop-Nightly 'AGENT_BUSY' "the $Venue agent is in use ($holder liveTickets=$($liveTickets.Count)) $Before; this driver never builds or submits over another lane's chain"
    }
}
Assert-VenueFree 'before anything was built'
$reachSec = Get-ProbeSec "the agent share cache '$cache'"
$reach = Invoke-Bounded { param($p) Test-Path -LiteralPath $p -PathType Container } @($cache) $reachSec
if ($reach.timedOut -and ($reachSec -lt $ProbeTimeoutSec -or $reach.capCut)) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the agent share cache '$cache' did not answer in $($reach.error), the rest of the $MaxTotalSec s cap" }
if (-not $reach.ok -or $reach.value -ne $true) { Stop-ShareUnreachable "the agent share cache '$cache' did not answer as a directory ($(if ($reach.error) { $reach.error } else { 'not found' }))" }
if ((Get-NightlyLeftSec) -le 0.0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the agent share cache '$cache' answered after the $MaxTotalSec s cap ran out; an answer past the cap is never acted on" }

# ------------------------------------------------------------------ 4. idempotency: what the cache already holds, by name --------------------------------------------------
# r7 (adversary pass 14 A5 on 9f176f84, pass 13 A6): the venue mutexes admit one run per VENUE, so two venues starting the same sha in the same UTC second shared
# this directory: one generator's job file and smoke-runner-gen.log replaced the other's, and a cap state could name a log another run had overwritten. The
# venue and this process's id make the directory this run's own.
# r8 fix iteration 1 (adversary pass 17 A7 on c0cc74f1, pass 16 A4): two runspaces of ONE process (the seams give them different mutexes) shared that leaf
# within one UTC second, so the leaf also carries a per-invocation nonce.
$script:WorkDir = Join-Path $BuildRoot ('runs\' + $startedUtc.ToString('yyyyMMddTHHmmssZ') + "-$s12-$($Venue.ToLowerInvariant())-p$PID-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $script:WorkDir | Out-Null
Say "work dir $($script:WorkDir); venue $Venue share $share; sha $commit; night $nightKey"
$smokeOut = Join-Path $script:WorkDir 'smoke'
$g = Invoke-Child 'smoke-runner-gen' $SmokeGen @('-SourceCommit', $commit, '-OutDir', $smokeOut, '-AgentRoot', $agentRoot)
# r5 (adversary A6 on 0a9653bf, siblings :851/:956): every generator's cap exit carries Invoke-Child's capState, so a kill error (a descendant that may outlive
# the tree kill) or a log that could not be written reaches the typed result and the receipt, as the um-run and assembler exits already do
# r8 (adversary pass 16 A3 sibling; pass 17 A1/A3): a generator whose exit was seen in time, with the cap passing before its result was used (its output
# taken late, or the log step), is named as such, never "outlived"
if ($g.timedOut -and $g.endedInTime) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the smoke-runner generator exited in time (exit $($g.exitSeenInTime)), but the $MaxTotalSec s cap passed before its result was used ($($g.capState)), so its output is not acted on (see $($script:WorkDir)\smoke-runner-gen.log)" }
if ($g.timedOut) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the smoke-runner generator outlived the cap ($($g.capState)) (see $($script:WorkDir)\smoke-runner-gen.log)" }
$sm = [regex]::Match($g.out, '(?m)^RESULT=SMOKE_RUNNER_STAGE_JOB_EMITTED .*CACHE_DIR_NAME=(smoke-runner-[0-9a-f]{16}) JOB=(.+?\.job\.ps1)\s*$')
if ($g.exit -ne 0 -or -not $sm.Success) { Stop-Nightly 'SMOKE_RUNNER_STAGE_FAILED' "the smoke-runner generator exit $($g.exit) printed no CACHE_DIR_NAME (see $($script:WorkDir)\smoke-runner-gen.log$(if ($g.logError) { "; $($g.logError)" }))" }
$runnerDirName = $sm.Groups[1].Value
$runnerJob = $sm.Groups[2].Value
$runnerId = [IO.Path]::GetFileName($runnerJob) -replace '\.job\.ps1$', ''
$script:Row.smokeRunnerCacheDir = $runnerDirName

$cached = Read-Share $cacheBuildJson $HashByName @($cacheBuildJson)
$cachedWellFormed = $false
if ($cached.present) {
    $cj = try { $cached.text | ConvertFrom-Json } catch { $null }
    $cachedWellFormed = ($null -ne $cj) -and [string]::Equals([string]$cj.sourceCommit, $commit, [StringComparison]::Ordinal)
}
$missingArtifacts = @(foreach ($n in @($names.exeName, $names.reconName, $names.packageZipName)) { if (-not (Read-Share "$cache\$n" $PathByName @((Join-Path $cache $n), 'file'))) { $n } })
$runnerPresent = [bool](Read-Share "$cache\$runnerDirName" $PathByName @((Join-Path $cache $runnerDirName), 'dir'))
# VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r4 (adversary pass 6 A2 on 3bec2622): "already in the cache" is the SOUND staged build, decided by the one soundness read
# (Read-StagedSoundness), never by a parseable build.json plus three artifact NAMES: a build whose exe claim is sha256=[h] (refused by the leg's claim-shape
# predicate) was reported STAGE_SKIP_ALREADY. Unsound is not in the cache: this call builds and stages its own (the stage job replaces only an unsound build).
# A read that does not answer with time left is SHARE_UNREACHABLE, as every other by-name read of this step is (Read-Share); nothing is reserved or built.
$buildInCache = $false
if ($cached.present) {
    $step4 = Read-StagedSoundness 'before anything was built'
    # r18 merge of #814 into MINI3-CUTOVER-STATE-GAPS-1: #814's soundness-read SHARE_UNREACHABLE exit goes through Stop-ShareUnreachable too (same detail text;
    # an access-denied share root adds the typed SHARE_ACCESS_DENIED line first).
    if ($step4.state -ceq 'UNREACHABLE') { Stop-ShareUnreachable "the soundness read of the staged build of $commit did not answer before anything was built: $($step4.error)" }
    $buildInCache = Test-StagedSound $step4 $cached.hash
    if (-not $buildInCache) { Say "the $Venue cache holds a build.json for $commit that is not a sound staged build ($(Format-StagedSoundness $step4)); it is not taken as staged" }
}
if ($buildInCache -and $runnerPresent) {
    $script:Row.steps.dllPair = 'skipped'; $script:Row.steps.assemble = 'skipped'; $script:Row.steps.stage = 'in-cache'; $script:Row.steps.smokeRunner = 'in-cache'
    Stop-Nightly 'STAGE_SKIP_ALREADY' "$cacheBuildJson (a sound staged build of ${commit}: its manifest and the three artifacts it names verified) and $runnerDirName are already in the $Venue cache; nothing was built or submitted" -Manifest $cached.hash
}
if ($cachedWellFormed -and $missingArtifacts.Count -gt 0) {
    Stop-Nightly 'STAGE_FAILED' "the $Venue cache holds $($names.buildManifestName) for $commit but not $($missingArtifacts -join ', '); not re-assembled (a re-assemble makes a new manifest); the hub inspects the cache"
}

# ------------------------------------------------------------------ 5. the floors (the shared board gate scripts, never copied) ---------------------------------------------
$gateFiles = @((Join-Path $GateDir 'disk-floor.ps1'), (Join-Path $GateDir 'host-commit-gate.ps1'))
foreach ($gf in $gateFiles) { if (-not (Test-Path -LiteralPath $gf -PathType Leaf)) { Stop-Nightly 'GATE_UNAVAILABLE' "gate script missing: $gf (fail closed: a missing gate never admits)" } }
try { . $gateFiles[0]; . $gateFiles[1] } catch { Stop-Nightly 'GATE_UNAVAILABLE' "a gate script did not load: $($_.Exception.Message)" }
foreach ($fn in 'Test-DiskFloor', 'Test-HostCommitGate') { if (-not (Get-Command $fn -CommandType Function -ErrorAction SilentlyContinue)) { Stop-Nightly 'GATE_UNAVAILABLE' "the gate scripts in $GateDir define no $fn" } }

function Assert-Floors([string]$When) {
    $d = try { Test-DiskFloor -Caller $Caller -Card $GateCard } catch { Stop-Nightly 'GATE_UNAVAILABLE' "Test-DiskFloor threw $When : $($_.Exception.Message)" }
    if (-not $d.Ok) { Stop-Nightly 'DISK_FLOOR_REFUSED' "the disk floor refused $When" -Verbatim @([string]$d.Message) }
    $c = try { Test-HostCommitGate -Caller $Caller -Card $GateCard } catch { Stop-Nightly 'GATE_UNAVAILABLE' "Test-HostCommitGate threw $When : $($_.Exception.Message)" }
    if (Get-Command Write-HostCommitGateLog -CommandType Function -ErrorAction SilentlyContinue) { Write-HostCommitGateLog $c }
    if (-not $c.Ok) { Stop-Nightly 'HOST_COMMIT_REFUSED' "the host commit ceiling refused $When" -Verbatim @([string]$c.Message) }
    if ([string]$c.Code -ceq 'HOST_COMMIT_PROBE_FAILED') { Out-Line ([string]$c.Message) }
    if ($c.PSObject.Properties['CommitGiB'] -and [double]$c.CommitGiB -ge 0) { $script:Row.commitGiB = [double]$c.CommitGiB }
    Say "floors $When : $($d.Message) | $($c.Message)"
}
Assert-Floors 'before the build'

# ------------------------------------------------------------------ 5b. the reservation: persisted (and read back) BEFORE the first staging step ------------------------
# From here on the venue cache can change, so the night is reserved first. A reservation that is not in the receipt afterwards is RECEIPT_IO_FAILED and nothing is staged.
$rid = [guid]::NewGuid().ToString('N')
$reservation = [ordered]@{
    schema = 'mlv-app/venue-stage-nightly/v1'; utc = (Get-WallUtc).ToString('yyyy-MM-ddTHH:mm:ssZ'); nightKey = $nightKey; venue = $Venue; sourceCommit = $commit
    outcome = 'STAGE_RESERVED'; exitCode = $null; reservationId = $rid; resumes = @($script:Row.reconciled | ForEach-Object { $_.reservationId })
}
$why = 'not found when the receipt was read back'
$persisted = $false
try {
    Add-ReceiptLine ($reservation | ConvertTo-Json -Compress -Depth 4)
    $persisted = @(Read-ReceiptLines | Where-Object { $_.Contains('"reservationId":"' + $rid + '"') }).Count -eq 1
} catch { $why = $_.Exception.Message }
if (-not $persisted) { Stop-Nightly 'RECEIPT_IO_FAILED' "the reservation of night $nightKey on $Venue for $commit could not be persisted to $ReceiptFile ($why); staging did not start" }
$script:ReservationId = $rid
Say "reserved night $nightKey on $Venue for $commit (reservation $rid)"

# ------------------------------------------------------------------ um-run, classified ------------------------------------------------------------------------------------
function Assert-StagePackageSideFile([string[]]$Side, [string]$JobId, [string]$FailToken) {
    # The owner-footage gate (test_dual_venue_owner_footage_gate.py): a side file is copied through the venue share, so this driver hands um-run ONLY this sha's
    # build package from under -BuildRoot. Any other leaf name, or a package name outside -BuildRoot, is refused before um-run is called. This driver takes no clip.
    foreach ($s in @($Side)) {
        $full = [IO.Path]::GetFullPath([string]$s)
        if ([IO.Path]::GetFileName($full) -cnotin $PackageSideNames -or -not $full.StartsWith($buildRootFull + '\', [StringComparison]::OrdinalIgnoreCase)) {
            Stop-Nightly $FailToken "refused to hand um-run the side file '$s' for $JobId : only this sha's build package under $BuildRoot travels as a side file; nothing was submitted"
        }
    }
}

function Invoke-UmRun([string]$Step, [string]$JobFile, [string[]]$Side, [string]$JobId, [string]$Share, [int]$JobTimeoutSec, [string]$FailToken, [switch]$LaterHarvest) {
    # Returns 'OK' (um-run returned; the caller reads the outbox result BY NAME) or 'IN_USE' (the outbox already holds this JobId). Every other end is a typed exit:
    # UNRESOLVED (or killed at the cap) -> STAGE_UNRESOLVED, never retried here; RETRACTED (never claimed) -> AGENT_BUSY; no heartbeat -> SHARE_UNREACHABLE.
    # LEASE-NOT-AFTER-SINGLE-LEG-SUBMITTERS-1: the job's -NotAfterUtc is this call's deadline (um-run is killed at it: the helper's -CallerDeadlineUtc), except
    # for -LaterHarvest: a job a LATER call harvests by name and cannot re-submit (single-use JobId, no suffix) gets none.
    Assert-VenueFree "before the $Step submission"
    Assert-StagePackageSideFile -Side $Side -JobId $JobId -FailToken $FailToken
    # LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1: the waits are sized from a SAMPLE of what is left ($remain), but the bound is the ORIGINAL deadline
    # (-CallerDeadlineUtc $script:Deadline), never $remain counted again from the helper's later now: a delay between the sample and the call can then only
    # shorten what um-run is given, never move the bound past the deadline. ($remain still proves the waits fit: -CallerCapSec.) Invoke-Child kills um-run
    # at the cap from its own sample just before the child starts, so the kill can land up to the child's start-up time after the deadline; a job the
    # agent refuses in that sub-second window was going to be cut off anyway.
    $remain = Get-RemainingSec
    if ($remain -lt 30) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "only $remain s of the $MaxTotalSec s cap left before the $Step submission; nothing was submitted" }
    $timeoutSec = [Math]::Min($JobTimeoutSec, $remain); $admissionSec = [Math]::Min(7200, $remain)
    if ($TestNotAfterSampleDelayMs -gt 0) { Start-Sleep -Milliseconds $TestNotAfterSampleDelayMs }
    # r3 (STAGE-NOTAFTER-THROW-TYPED-EXIT-1): a deadline that passes between the sample and the bound is the cap running out, so it is the typed cap exit,
    # never an untyped throw out of the driver.
    Sync-NightlyDeadline   # VENUE-NIGHTLY-MONOTONIC-DEADLINE-1: the instant handed out is re-derived from the monotonic budget, after the delay above
    try {
        $notAfter = Get-DvJobNotAfter -TimeoutSec $timeoutSec -MaxQueueWaitSec $remain -MaxAdmissionWaitSec $admissionSec -MaxClaimedWaitSec $remain -CallerCapSec $remain -CallerDeadlineUtc $script:Deadline -LaterHarvest:$LaterHarvest
    } catch {
        if ([string]$_.Exception.Message -match '^DVE_NOT_AFTER_DEADLINE_PASSED') { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the $MaxTotalSec s deadline passed before the $Step submission's bound was computed; nothing was submitted ($($_.Exception.Message))" }
        throw
    }
    # um-run.ps1 reports every non-receipt end by THROWING; pwsh's own error view wraps and decorates that text, so the child catches it and prints the message
    # on ONE line (UMRUN_ERROR <message>). The returned result object is discarded: the outbox result.json is read by name afterwards.
    $lit = { param($s) "'" + ([string]$s).Replace("'", "''") + "'" }
    $call = '& ' + (& $lit $UmRun) + ' -ScriptPath ' + (& $lit $JobFile) + ' -JobId ' + (& $lit $JobId) + ' -AgentShare ' + (& $lit $Share) +
        " -TimeoutSec $timeoutSec -MaxQueueWaitSec $remain -MaxAdmissionWaitSec $admissionSec -MaxClaimedWaitSec $remain"
    # r2 (hub ruling on sol's r1 blocker): the bound is passed DROP-RELATIVE, capped by the ORIGINAL deadline: um-run's drop writes min(its own now +
    # budgetSec, $script:Deadline), so a slow start or side-file share before the drop never leaves the bound short of the waits, and never past the deadline.
    if ($null -ne $notAfter.budgetSec) {
        $call += " -NotAfterBudgetSec $($notAfter.budgetSec)"
        if ($notAfter.capUtc) { $call += ' -NotAfterCapUtc ' + (& $lit $notAfter.capUtc) }
    } elseif ($notAfter.notAfterUtc) { $call += ' -NotAfterUtc ' + (& $lit $notAfter.notAfterUtc) }
    if (@($Side).Count -gt 0) { $call += ' -SideFile @(' + ((@($Side) | ForEach-Object { & $lit $_ }) -join ', ') + ')' }
    $text = "try { `$null = $call; [Console]::Out.WriteLine('UMRUN_RETURNED'); exit 0 } catch { [Console]::Out.WriteLine('UMRUN_ERROR ' + (`$_.Exception.Message -replace '[\r\n]+', ' ')); exit 1 }"
    $bound = $(if ($null -ne $notAfter.budgetSec) { "drop+$($notAfter.budgetSec)s cap=$(if ($notAfter.capUtc) { $notAfter.capUtc } else { 'none' })" } elseif ($notAfter.notAfterUtc) { $notAfter.notAfterUtc } else { 'none' })
    Say "submit $Step $JobId -> $Share notAfter=$bound ($($notAfter.source)) deadline=$($script:Deadline.ToString('o'))"
    $c = Invoke-Child "umrun-$Step" '' @() -CommandText $text
    # r8 (adversary pass 16 A3 on 677db389): um-run EXITED IN TIME and its output was taken in time; only the child's log write ran past the cap. That is
    # still the cap's exit (nothing is acted on past it, and there is no time left to probe a share root), but the child state it reports is the one seen:
    # a drop refusal that says the job was never made visible is no job the agent can own (STAGE_CAP_EXCEEDED); any other end (UMRUN_RETURNED, UNRESOLVED:,
    # an untyped error) may have left a job, so it stays STAGE_UNRESOLVED, and the text says the exit was in time.
    # r8 fix iteration 1 (adversary pass 17 A1/A2/A3 on c0cc74f1): the in-time exit is told apart however the cap passed after it (capPassedAt). Its output
    # is read only when it was taken in time ('log'). um-run's own pre-drop refusals are no job the agent can own either (SHARE_ACCESS_DENIED, um-run.ps1
    # :188; 'No agent heartbeat', :191, both before the drop at :205).
    if ($c.timedOut -and $c.endedInTime) {
        if ($c.capPassedAt -ceq 'log') {
            $seenLine = Get-LastLine $c.out '^UMRUN_ERROR '
            $seenMsg = $(if ($seenLine) { $seenLine.Substring('UMRUN_ERROR '.Length).Trim() } else { '' })
            # r8 fix iteration 2 (adversary pass 18 A4/A5 on 5a3e7962): only refusals thrown BEFORE the job was ever visible count. A retraction (RETRACTED:,
            # um-run.ps1 :514-523) withdraws a job the agent may already have listed, and UMRUN_RETURNED is not proof the job ended (the result reader takes
            # any object at its name, unchecked, and it is never read here past the cap): both stay STAGE_UNRESOLVED below, as before this card.
            if ($seenMsg -match '^(UMRUN_NOT_AFTER_CAP_PASSED|UMRUN_NOT_AFTER_PLACEMENT_STALL|UMRUN_MOVE_ACCESS_DENIED|UMRUN_JOB_METADATA_VERIFY_FAILED|SHARE_ACCESS_DENIED)(\s|$)' -or $seenMsg -match '^No agent heartbeat') {
                Stop-Nightly 'STAGE_CAP_EXCEEDED' "um-run $Step ($JobId) exited in time (exit $($c.exitSeenInTime)) with a refusal thrown before any job was published: the job was never made visible, nothing was submitted ($seenMsg); the $MaxTotalSec s cap passed before the result was used ($($c.capState)), so nothing more is done"
            }
        }
        Stop-Nightly 'STAGE_UNRESOLVED' "um-run for $JobId exited in time (exit $($c.exitSeenInTime)), but the $MaxTotalSec s cap passed before its $(if ($c.capPassedAt -ceq 'log') { 'result was used' } else { 'output was taken, so its output is not read' }) ($($c.capState)); the agent may still own $JobId (not retried)"
    }
    if ($c.timedOut -and -not $c.killed) { Stop-Nightly 'STAGE_UNRESOLVED' "um-run for $JobId did not finish inside the $MaxTotalSec s cap and was not killed by this call ($($c.capState)), so its answer is not acted on; the agent may still own $JobId (not retried)" }
    if ($c.timedOut) { Stop-Nightly 'STAGE_UNRESOLVED' "um-run for $JobId was still waiting at the $MaxTotalSec s cap and was killed ($($c.capState)); the agent may still own $JobId (not retried)" }
    if ($c.exit -eq 0 -and $c.out -match '(?m)^UMRUN_RETURNED\s*$') { return 'OK' }
    $errLine = Get-LastLine $c.out '^UMRUN_ERROR '
    $msg = $(if ($errLine) { $errLine.Substring('UMRUN_ERROR '.Length).Trim() } else { '' })
    if (Test-UmRunJobIdInUseMessage -Message $msg -JobId $JobId) { return 'IN_USE' }
    if ($msg -match '^UNRESOLVED:') { Stop-Nightly 'STAGE_UNRESOLVED' "um-run $Step ($JobId): $msg (not retried in this call)" }
    if ($msg -match '^RETRACTED:') { Stop-Nightly 'AGENT_BUSY' "um-run $Step ($JobId) was never claimed: $msg" }
    # MINI3-CUTOVER-STATE-GAPS-1: um-run throws the typed 'SHARE_ACCESS_DENIED <root>' when the share ROOT cannot be read (System error 5: this host has no SMB
    # credential for it). It is printed verbatim FIRST, so no 'No agent heartbeat' text can come before it, and it keeps the SHARE_UNREACHABLE exit (41).
    if ($msg -match '^SHARE_ACCESS_DENIED (\S.*)$') { $deniedRoot = $Matches[1].Trim(); Stop-Nightly 'SHARE_UNREACHABLE' "um-run $Step : the share root $deniedRoot cannot be read (access denied, not a missing heartbeat): store the SMB credential for that host with cmdkey, tools\workstation\README.md step 6b" -Verbatim @("SHARE_ACCESS_DENIED $deniedRoot") }
    # r7 (pass 13 A1): each of the four exits below names the share the job was submitted to (-Root $Share) rather than leaning on $Share shadowing $share.
    if ($msg -match '^No agent heartbeat') { Stop-ShareUnreachable "um-run $Step : $msg" -Root $Share }
    # r2: the drop refuses a cap (this call's deadline) that passed before its claim, before any share write; r3/r4: or during placement, before the job's
    # rename. r5 (Grok G5): the text says what holds in every case: the job was never made visible.
    if ($msg -match '^UMRUN_NOT_AFTER_CAP_PASSED(\s|$)') { Stop-Nightly 'STAGE_CAP_EXCEEDED' "um-run $Step ($JobId): the $MaxTotalSec s deadline passed before the job was made visible; nothing was submitted ($msg)" }
    # r5 (Grok G5): r4's placement-stall refusal means the share stalled through every re-derivation and the drop rolled its claim back, the job never visible.
    # That is the share not answering in time with nothing submitted, so SHARE_UNREACHABLE, never the step's generic failure.
    if ($msg -match '^UMRUN_NOT_AFTER_PLACEMENT_STALL(\s|$)') { Stop-ShareUnreachable "um-run $Step ($JobId): the share stalled while the job was being placed; the job was never made visible, nothing was submitted ($msg)" -Root $Share }
    # NIGHTLY-UMRUN-MOVE-DENIED-TOKEN-MAP-1: the drop's other two typed share-side refusals. Every throw of both sits before the job's own rename (its
    # catch TRIES to roll the claim back; r4, adversary A9 on 21714abc: a handle held through the rollback can leave the claim, which the producer's own
    # message then says and $msg carries verbatim), so the job was never visible and nothing was submitted: the share refusing or tearing the job's metadata is
    # SHARE_UNREACHABLE like the placement stall, not the step's generic failure. Adversary A1/A3: like every SHARE_UNREACHABLE exit these four go through
    # Stop-ShareUnreachable (the root probe, so a denied root prints SHARE_ACCESS_DENIED first), and the tokens match whole, not as a prefix.
    if ($msg -match '^UMRUN_MOVE_ACCESS_DENIED(\s|$)') { Stop-ShareUnreachable "um-run $Step ($JobId): the share refused the job's metadata move; the job was never made visible, nothing was submitted ($msg)" -Root $Share }
    if ($msg -match '^UMRUN_JOB_METADATA_VERIFY_FAILED(\s|$)') { Stop-ShareUnreachable "um-run $Step ($JobId): the share did not hold the job's metadata intact; the job was never made visible, nothing was submitted ($msg)" -Root $Share }
    $last =$(if ($msg) { $msg } else { Get-LastLine ($c.out + "`n" + $c.err) '\S' })
    Stop-Nightly $FailToken "um-run $Step ($JobId) exit $($c.exit): $(if ($last) { ([string]$last).Trim() })"
}

# ------------------------------------------------------------------ 6. DLL pair (Ultra-Magnus) ----------------------------------------------------------------------------
$expected = $null                       # the manifest sha256 the stage must leave in the cache
if ($buildInCache) {
    # the build is in the cache but its runner is not: no build, no stage; only the runner is staged below
    $script:Row.steps.dllPair = 'skipped'; $script:Row.steps.assemble = 'skipped'; $script:Row.steps.stage = 'in-cache'
    $expected = $cached.hash
    $script:Row.jobIds.stage = $null
} else {
    $t0 = (Get-NightlyElapsedSec)
    $script:Row.jobIds.dllPair = $dllId
    $dllOutbox = "$dllShare\outbox"
    $pair = Read-Share "$dllOutbox\$dllId.result.json" $DllReuseByName @($reuseModule, $dllOutbox, $dllBaseId, $commit, $DllJobIdSuffix) -Root $dllShare
    if ($pair.Reusable) {
        $script:Row.steps.dllPair = 'harvested'
        Say "DLL pair harvested: $($pair.Line) (ended $($pair.EndedUtc)); not re-submitted"
    } elseif ($pair.Reason -cne 'result-missing') {
        Stop-Nightly 'DLLPAIR_FAILED' "the single-use JobId $dllId already has a result that is not a clean DLL pair for $commit ($($pair.Reason)); not re-submitted (a retry under a fresh id takes -DllJobIdSuffix)"
    } else {
        $dllOut = Join-Path $script:WorkDir 'dllpair'
        $gen = Invoke-Child 'dllpair-gen' $DllGen ($dllGenArgs + @('-OutDir', $dllOut))
        if ($gen.timedOut -and $gen.endedInTime) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the DLL-pair generator exited in time (exit $($gen.exitSeenInTime)), but the $MaxTotalSec s cap passed before its result was used ($($gen.capState)), so its output is not acted on (see $($script:WorkDir)\dllpair-gen.log)" }
        if ($gen.timedOut) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the DLL-pair generator outlived the cap ($($gen.capState)) (see $($script:WorkDir)\dllpair-gen.log)" }
        $dllJob = Join-Path $dllOut "$dllId.job.ps1"; $dllZip = Join-Path $dllOut "$dllId-source.zip"
        if ($gen.exit -ne 0 -or -not (Test-Path -LiteralPath $dllJob -PathType Leaf) -or -not (Test-Path -LiteralPath $dllZip -PathType Leaf)) { Stop-Nightly 'DLLPAIR_FAILED' "the DLL-pair generator exit $($gen.exit) did not emit $dllId.job.ps1 + -source.zip (see $($script:WorkDir)\dllpair-gen.log$(if ($gen.logError) { "; $($gen.logError)" }))" }
        $u = Invoke-UmRun 'dllpair' $dllJob @($dllZip) $dllId $dllShare 3600 'DLLPAIR_FAILED' -LaterHarvest
        if ($u -ceq 'IN_USE') { Stop-Nightly 'DLLPAIR_FAILED' "$dllId became in use between the by-name check and the submission; not re-submitted" }
        $pair = Read-Share "$dllOutbox\$dllId.result.json" $DllReuseByName @($reuseModule, $dllOutbox, $dllBaseId, $commit, $DllJobIdSuffix) -Root $dllShare
        if (-not $pair.Reusable) { Stop-Nightly 'DLLPAIR_FAILED' "the DLL-pair job ended but its result is not a clean pair for $commit ($($pair.Reason))" }
        $script:Row.steps.dllPair = 'built'
        Say "DLL pair built: $($pair.Line)"
    }
    $dllDir = [string]$pair.ArtifactsDir
    $script:Row.timings.dllPairSec = [math]::Round(((Get-NightlyElapsedSec) - $t0), 1)
    if ($script:Row.timings.dllPairSec -ge $FloorRecheckAfterSec) { Assert-Floors "after a $($script:Row.timings.dllPairSec) s DLL-pair wait, before the assemble" }

    # -------------------------------------------------------------- 7. assemble (this host, build-guard) --------------------------------------------------------------
    $t0 = (Get-NightlyElapsedSec)
    $localJson = Join-Path $buildDir $names.buildManifestName
    $local = $null
    if (Test-Path -LiteralPath $localJson -PathType Leaf) {
        $lj = try { [IO.File]::ReadAllText($localJson) | ConvertFrom-Json } catch { $null }
        $allLocal = @($names.exeName, $names.reconName, $names.packageZipName | Where-Object { -not (Test-Path -LiteralPath (Join-Path $buildDir $_) -PathType Leaf) }).Count -eq 0
        if ($lj -and [string]::Equals([string]$lj.sourceCommit, $commit, [StringComparison]::Ordinal) -and $allLocal) { $local = (Get-FileHash -LiteralPath $localJson -Algorithm SHA256).Hash.ToLowerInvariant() }
    }
    if ($local) {
        # an earlier call assembled this sha here but never got it into the cache: stage those bytes, do not assemble again
        $expected = $local
        $script:Row.steps.assemble = 'local-build-present'
        Say "assemble not needed: $localJson already holds $commit (sha256 $local)"
    } else {
        if (Test-Path -LiteralPath $buildDir) { $buildDir = Join-Path $BuildRoot ("build-$s12-r" + (Get-WallUtc).ToString('yyyyMMddHHmmss')) }
        Say "assemble $commit -> $buildDir (build-guard)"
        # STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1: the assembler's machine heavy-slot wait is bounded by THIS call's deadline (an env var, so a
        # stand-in assembler with a fixed parameter list is untouched), not the 60 min default whose refusal re-queued the caller as the youngest ticket.
        # It is set in the assembler child's environment only, never this process's (r3, adversary 8eb98036-A3 sibling).
        Sync-NightlyDeadline
        $a = Invoke-Child 'assemble' $Assembler @('-SourceCommit', $commit, '-DllPairDir', $dllDir, '-OutDir', $buildDir) -ChildEnv @{ MLV_HEAVY_SLOT_DEADLINE_UTC = $script:Deadline.ToString('o') }
        if ($a.timedOut -and $a.endedInTime) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the assembler exited in time (exit $($a.exitSeenInTime)), but the $MaxTotalSec s cap passed before its result was used ($($a.capState)), so its result is not acted on (see $($script:WorkDir)\assemble.log)" }
        if ($a.timedOut -and -not $a.killed) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the assembler did not finish inside the $MaxTotalSec s cap and was not killed by this call ($($a.capState)), so its result is not acted on (see $($script:WorkDir)\assemble.log)" }
        if ($a.timedOut) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the assembler was still running at the $MaxTotalSec s cap and was killed ($($a.capState)) (see $($script:WorkDir)\assemble.log)" }
        # A machine heavy-slot REQUEUE (heavy-slot code 75/76/77, or its holder gone before the action) is a capacity refusal
        # like the other two, never an assembly failure (MLV-VM-HEAVY-SLOT-ADOPT-1 r13, sol r12 B1).
        $guard = @($a.out -split "`r?`n" | Where-Object { $_ -match '^(BUILD_MEM_REFUSED|BUILD_SLOT_BUSY|BUILD_HEAVY_SLOT_REQUEUE)\b' })
        if ($a.exit -eq 3 -and $guard.Count -gt 0) { Stop-Nightly 'BUILD_GUARD_REFUSED' 'the build guard refused the assemble' -Verbatim $guard }
        $ok = [regex]::Match($a.out, '(?m)^RESULT=ASSEMBLE_OK SOURCE=([0-9a-f]{40}) .*MANIFEST_SHA256=([0-9a-f]{64})')
        if ($a.exit -ne 0 -or -not $ok.Success -or -not [string]::Equals($ok.Groups[1].Value, $commit, [StringComparison]::Ordinal)) {
            $fail = Get-LastLine $a.out '^RESULT=ASSEMBLE_FAILED'
            Stop-Nightly 'ASSEMBLE_FAILED' "the assembler exit $($a.exit) $(if ($fail) { $fail.Trim() } else { 'printed no RESULT=ASSEMBLE_OK for this sha' }) (see $($script:WorkDir)\assemble.log$(if ($a.logError) { "; $($a.logError)" }))"
        }
        $expected = $ok.Groups[2].Value
        $lh = $(if (Test-Path -LiteralPath (Join-Path $buildDir $names.buildManifestName) -PathType Leaf) { (Get-FileHash -LiteralPath (Join-Path $buildDir $names.buildManifestName) -Algorithm SHA256).Hash.ToLowerInvariant() } else { '' })
        if ($lh -cne $expected) { Stop-Nightly 'ASSEMBLE_FAILED' "the assembler printed MANIFEST_SHA256=$expected but $buildDir holds $(if ($lh) { $lh } else { 'no build.json' })" }
        $script:Row.steps.assemble = 'built'
    }
    $script:Row.buildDir = $buildDir
    $script:Row.timings.assembleSec = [math]::Round(((Get-NightlyElapsedSec) - $t0), 1)

    # -------------------------------------------------------------- 8. stage (suffix when the default JobId is spent and the cache does not match) ---------------------
    $t0 = (Get-NightlyElapsedSec)
    $suffix = ''
    $submit = $true
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1: the assemble can take hours, and another stager may have staged this sha meanwhile (2026-11-13: a second
    # lane's stage of 23a07757 replaced the manifest a running lease batch had pinned). A staged build is reused, never replaced: this call's own
    # assemble is left unstaged and the staged manifest is the one recorded. (The stage job refuses a replacement on the host as well.)
    # Reused only when SOUND: Read-StagedSoundness (Get-VenueStagedBuildManifest -VerifyArtifacts, the read the lease batch guards with, and step 4's
    # since r4) finds no content or artifact problem and the same manifest bytes. It is asked whenever a build.json is there (adversary A2/A3 on
    # 72577e87), and it is bounded like every other share probe here (A4): r2 (A3 on 90b1c58e) by min(-ProbeTimeoutSec, what is left of -MaxTotalSec),
    # so a reuse is never decided past the cap; a read cut short by the cap is STAGE_CAP_EXCEEDED. Anything else (unsound, changed, or a read that did
    # not answer) goes to the stage job, which replaces only an unsound build and refuses to replace a sound one (exit 7, STAGE_FAILED here, nothing written).
    $again = Read-Share $cacheBuildJson $HashByName @($cacheBuildJson)
    $sound = $null
    if ($again.present) {
        # r3 (adversary A2 on ce5a0380): a read that failed with time left (a held artifact, 0.09 s, ~100 s of the cap left) is an ordinary unreadable answer
        # here, and the stage job decides on the host (Read-StagedSoundness types only a read the cap cut short).
        $sound = Read-StagedSoundness 'before the stage submission'
        if (-not (Test-StagedSound $sound $again.hash)) {
            Say "the $Venue cache holds a build of $commit that is not reused: $(Format-StagedSoundness $sound); staging this call's build (the stage job replaces only an unsound build)"
            $sound = $null
        }
    }
    if ($null -ne $sound) {
        $submit = $false
        $expected = $sound.sha256
        $script:Row.steps.stage = 'reused-existing'
        $script:Row.jobIds.stage = $null
        Out-Line "STAGE_REUSED_EXISTING sha=$s12 manifest=$($expected.Substring(0, 8)) manifestSha256=$expected (staged by another stager while this call assembled; its own build $buildDir is not staged)"
    } elseif (Read-Share "$share\outbox\$stageDefaultId.result.json" $PathByName @("$share\outbox\$stageDefaultId.result.json", 'file')) {
        $prior = Read-Share "$share\outbox\$stageDefaultId.result.json" $StageReuseByName @($reuseModule, "$share\outbox\$stageDefaultId.result.json", $stageDefaultId, $commit, 'Stage')
        $now2 = Read-Share $cacheBuildJson $HashByName @($cacheBuildJson)
        if ($now2.present -and $now2.hash -ceq $expected) {
            $submit = $false
            $script:Row.steps.stage = 'cache-holds-expected'
            $script:Row.jobIds.stage = $stageDefaultId
            Say "the cache already holds manifest $expected (verified by name); $stageDefaultId not submitted"
        } else {
            $suffix = 'n' + (Get-WallUtc).ToString('yyyyMMddHHmm')
            Say "default stage JobId $stageDefaultId is spent (its result: $($prior.Reason)) but the cache holds $(if ($now2.present) { $now2.hash } else { 'NO build.json' }), not $expected; re-staging under $stageDefaultId-$suffix (an earlier STAGE_OK is never taken as proof of the cache)"
        }
    }
    $attempt = 0
    while ($submit) {
        $attempt++
        $stageId = $(if ($suffix) { "$stageDefaultId-$suffix" } else { $stageDefaultId })
        $stageOut = Join-Path $script:WorkDir "stage-$attempt"
        $sgArgs = @('-SourceCommit', $commit, '-BuildDir', $buildDir, '-OutDir', $stageOut, '-AgentRoot', $agentRoot)
        if ($suffix) { $sgArgs += @('-JobIdSuffix', $suffix) }
        $sg = Invoke-Child "stage-gen-$attempt" $StageGen $sgArgs
        if ($sg.timedOut -and $sg.endedInTime) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the stage generator exited in time (exit $($sg.exitSeenInTime)), but the $MaxTotalSec s cap passed before its result was used ($($sg.capState)), so its output is not acted on (see $($script:WorkDir)\stage-gen-$attempt.log)" }
        if ($sg.timedOut) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the stage generator outlived the cap ($($sg.capState)) (see $($script:WorkDir)\stage-gen-$attempt.log)" }
        $stageJob = Join-Path $stageOut "$stageId.job.ps1"
        if ($sg.exit -ne 0 -or -not (Test-Path -LiteralPath $stageJob -PathType Leaf)) { Stop-Nightly 'STAGE_FAILED' "the stage generator exit $($sg.exit) did not emit $stageId.job.ps1 (see $($script:WorkDir)\stage-gen-$attempt.log$(if ($sg.logError) { "; $($sg.logError)" }))" }
        $sides = @($names.packageZipName, $names.exeName, $names.reconName, $names.buildManifestName | ForEach-Object { Join-Path $buildDir $_ })
        $script:Row.jobIds.stage = $stageId
        $u = Invoke-UmRun 'stage' $stageJob $sides $stageId $share 3600 'STAGE_FAILED'
        if ($u -ceq 'IN_USE') {
            if (-not $suffix -and $attempt -eq 1) { $suffix = 'n' + (Get-WallUtc).ToString('yyyyMMddHHmm'); Say "$stageDefaultId turned out spent at submission; re-staging under $stageDefaultId-$suffix"; continue }
            Stop-Nightly 'STAGE_FAILED' "$stageId is already in use; not re-submitted"
        }
        $sr = Read-Share "$share\outbox\$stageId.result.json" $StageReuseByName @($reuseModule, "$share\outbox\$stageId.result.json", $stageId, $commit, 'Stage')
        if (-not $sr.Staged) { Stop-Nightly 'STAGE_FAILED' "the stage job $stageId ended without RESULT=STAGE_OK for $commit ($($sr.Reason))" }
        $script:Row.steps.stage = $(if ($suffix) { 'staged-suffix' } else { 'staged' })
        Say "stage result: $($sr.Line)"
        $submit = $false
    }
    $v = Read-Share $cacheBuildJson $HashByName @($cacheBuildJson)
    if (-not $v.present -or $v.hash -cne $expected) {
        Stop-Nightly 'STAGE_VERIFY_MISMATCH' "after STAGE_OK the cache $cacheBuildJson hashes $(if ($v.present) { $v.hash } else { 'MISSING' }), not the assembled $expected; never recorded as staged"
    }
    $script:Row.timings.stageSec = [math]::Round(((Get-NightlyElapsedSec) - $t0), 1)
}

# ------------------------------------------------------------------ 9. smoke runner ----------------------------------------------------------------------------------------
$t0 = (Get-NightlyElapsedSec)
$script:Row.jobIds.smokeRunner = $runnerId
if ($runnerPresent) {
    $script:Row.steps.smokeRunner = 'in-cache'
} else {
    $runnerResult = "$share\outbox\$runnerId.result.json"
    if (Read-Share $runnerResult $PathByName @($runnerResult, 'file')) {
        $prior = Read-Share $runnerResult $StageReuseByName @($reuseModule, $runnerResult, $runnerId, $commit, 'SmokeRunner')
        if (-not (Read-Share "$cache\$runnerDirName" $PathByName @((Join-Path $cache $runnerDirName), 'dir'))) {
            Stop-Nightly 'SMOKE_RUNNER_STAGE_FAILED' "the single-use JobId $runnerId is spent ($($prior.Reason)) but $runnerDirName is not in the $Venue cache; the runner generator has no suffix, so the hub re-stages it"
        }
        $script:Row.steps.smokeRunner = 'in-cache'
    } else {
        $u = Invoke-UmRun 'smoke-runner' $runnerJob @() $runnerId $share 1800 'SMOKE_RUNNER_STAGE_FAILED' -LaterHarvest
        if ($u -ceq 'IN_USE') { Stop-Nightly 'SMOKE_RUNNER_STAGE_FAILED' "$runnerId became in use between the by-name check and the submission; not re-submitted" }
        $sr = Read-Share $runnerResult $StageReuseByName @($reuseModule, $runnerResult, $runnerId, $commit, 'SmokeRunner')
        if (-not $sr.Staged) { Stop-Nightly 'SMOKE_RUNNER_STAGE_FAILED' "the smoke-runner job $runnerId ended without RESULT=SMOKE_RUNNER_STAGE_OK ($($sr.Reason))" }
        if (-not (Read-Share "$cache\$runnerDirName" $PathByName @((Join-Path $cache $runnerDirName), 'dir'))) { Stop-Nightly 'SMOKE_RUNNER_STAGE_FAILED' "$runnerId reported $($sr.Line) but $runnerDirName is not in the $Venue cache" }
        $script:Row.steps.smokeRunner = 'staged'
        Say "smoke-runner result: $($sr.Line)"
    }
}
$script:Row.timings.runnerSec = [math]::Round(((Get-NightlyElapsedSec) - $t0), 1)

# ------------------------------------------------------------------ 10. the by-name verify the receipt records --------------------------------------------------------------
$final = Read-Share $cacheBuildJson $HashByName @($cacheBuildJson)
if (-not $final.present -or $final.hash -cne $expected) {
    Stop-Nightly 'STAGE_VERIFY_MISMATCH' "the final by-name read of $cacheBuildJson hashes $(if ($final.present) { $final.hash } else { 'MISSING' }), not $expected; never recorded as staged"
}
# r4 fix iteration (adversary pass 7 A1 on 24f85549): the bytes are the expected ones, and they must also be a build a leg runs. A hash-only verify recorded
# STAGE_OK for an unsound build that every reuse read had refused (the local build held the same unsound manifest, and the spent default JobId's
# "cache holds the expected hash" fallback skipped the submission). STAGE_OK and STAGE_SKIP_ALREADY are recorded only for a SOUND staged build.
$finalSound = Read-StagedSoundness 'at the final verify' -FinalVerify
# r18 merge of #814: routed through Stop-ShareUnreachable as every other SHARE_UNREACHABLE share read is (same detail text).
if ($finalSound.state -ceq 'UNREACHABLE') { Stop-ShareUnreachable "the soundness read of the staged build of $commit did not answer at the final verify: $($finalSound.error); not recorded as staged" }
if (-not (Test-StagedSound $finalSound $final.hash)) {
    Stop-Nightly 'STAGE_VERIFY_MISMATCH' "the $Venue cache holds the expected $cacheBuildJson ($($final.hash)) but it is not a sound staged build ($(Format-StagedSoundness $finalSound)); never recorded as staged (the hub re-assembles)"
}
# r2 (adversary A3 on 90b1c58e): -MaxTotalSec is the cap on the whole call, STAGE_OK included: an outcome reached after it is never reported as STAGE_OK.
$overBy = -(Get-NightlyLeftSec)
if ($overBy -gt 0) { Stop-Nightly 'STAGE_CAP_EXCEEDED' "the $MaxTotalSec s cap ran out $([Math]::Round($overBy, 2)) s before the verified $cacheBuildJson ($($final.hash)) could be recorded; not recorded as staged" }
Stop-Nightly 'STAGE_OK' "$cacheBuildJson sha256 $($final.hash) (read by name) and $runnerDirName are in the $Venue cache; Invoke-VenueBaseline finds this manifest" -Manifest $final.hash
