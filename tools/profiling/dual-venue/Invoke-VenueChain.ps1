# Invoke-VenueChain.ps1 -- the TRACKED venue chain runner (VENUE-CHAIN-RUNNER-1). RUN THIS ON THE VM.
#
# Runs an ordered list of legs (-LegSpec paths, or a tracked -LegSet) on ONE venue through Invoke-VenueLeg.ps1, with Wait-VenueQuiet.ps1 in front of
# every leg. It replaces the hand-written per-lane chains under fleet-runs, which failed three ways on 2026-10-09: two waiters each treated the other's
# WAITING as venue use and deadlocked (MUTUAL WAIT); nothing honoured Wait-VenueQuiet exit 6 (EXIT 6); a chain held the venue through every ~550 s quiet
# wait (HOLD WHILE WAITING). The contract:
#   1. ONE CLAIM PER VENUE (VenueChain.psm1): <ClaimDir>\<venue>.claim.json, taken atomically (CreateNew), naming owner pid + process creation time + run
#      dir + purpose + expiry. A claim whose pid is dead, whose pid was reused or whose expiry passed is stale and is broken with one CLAIM_STALE_BROKEN line.
#   2. NO HOLD WHILE WAITING. Per leg: [-PreferQuietWindows: wait, unclaimed, for a better hour] -> quiet probe WITHOUT the claim (Wait-VenueQuiet is
#      read-only) -> take the claim (while another chain's LIVE claim stands, wait unclaimed and poll) -> re-probe ONCE under the claim (-MaxWaitSec 0)
#      -> run the leg -> release -> cooldown unclaimed. Nothing here scans processes or lane prompts: a waiting chain is never a venue user, and the only
#      thing that blocks a chain is a LIVE claim. (A GATE_BUSY re-probe under the claim releases it and goes back to waiting.)
#      VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r6: the claim is read again right before each child launched under it (the re-probe, the leg, and the supplementary probe and leg); one
#      past its expiry or no longer holding this chain's nonce launches nothing: `CLAIM_LOST leg=<n> phase=under-claim|leg-launch reason=...` and the leg goes back to waiting.
#   2b. FIFO (VENUE-CLAIM-FIFO-1). The claim wait is a LINE, not a polling race: a chain that passed its quiet probe takes a TICKET (VenueChain.psm1 header) and
#      only the oldest LIVE ticket may try the claim; the others log CLAIM_HELD state=QUEUED with the whole line (position, pid, run dir, age). A ticket whose
#      owner is dead or silent for 3 x -ClaimPollSec is removed by the next waiter (TICKET_STALE_REMOVED); while its owner sits in a quiet probe the window is that
#      probe's real upper bound (QuietMaxWaitSec + um-run's waits + -ProbeAdmissionWaitSec, which the chain passes to the probe as -MaxAdmissionWaitSec), and a dead pid
#      is stale at once. A GATE_BUSY under the claim KEEPS the ticket for at most -TicketKeepMax (1) such cycles (TICKET_KEPT keeps=n/max); the next one, or a pre-claim
#      probe that is not quiet, gives the ticket up (TICKET_DROPPED keeps=n/max), so a waiter that is not ready never blocks one that is. The ticket is removed when the leg starts. A ticket holder polls its own turn every -TicketPollSec (5), faster than -ClaimPollSec; the venue
#      probe cadence is unchanged. Chains on the OLD code take no ticket: they still take any free claim and are never waited on (the line orders ticket holders
#      only). -NoTicket reverts a chain to the old race. -ClaimStatus prints the claim and the line (owner run dir, pid, age) and exits.
#   3. EXIT 6. Wait-VenueQuiet exit 6 (VENUE_QUIET_UNKNOWN), any exit code it does not document, or exit 0 without a QUIET / COOLDOWN_UNMET line means the
#      venue was NOT MEASURED: the leg is NOT run (`LEG <name> NOT_RUN VENUE_QUIET_UNKNOWN reason=...`) and the chain stops (-OnUnknown Stop, the default)
#      or goes on to the next leg (-OnUnknown Continue). A measured COOLDOWN_UNMET still runs the leg, as before, but the LEG line carries verdict=,
#      quietMean= and the leg's preLoadMean= and class= (QUIET_PRELOAD_OK when QUIET and preLoad <= 30 %: docs/cuda-playback-present-cadence.md:206 COUNTED
#      = QUIET plus preLoad <= 30; PASS and the exe match stay lane-side). VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: a leg whose smoke host load (result.json hostLoad,
#      VenueChain.psm1 Get-VenueLegHostLoad) is provisional or was not collected is class=HOSTLOAD_PROVISIONAL instead of QUIET_PRELOAD_OK (never counted; the line
#      REFERENCE_PROVISIONAL leg=<id> reason=hostload-<state> follows), and every LEG RAN line carries hostLoadState= / hostLoadProvisional=. Only a QUIET leg with a
#      pre-load <= 30 % takes that class: one whose pre-load is > 30 % or unknown keeps QUIET_PRELOAD_HIGH / QUIET_PRELOAD_UNKNOWN (still uncounted, the typed
#      line still printed), and a COOLDOWN_UNMET leg keeps that class (r3, sol r2). A FOREIGN_FLOOR line in EITHER the pre-claim or the under-claim probe keeps class=COOLDOWN_UNMET whatever the
#      under-claim verdict reads (the LEG line and the result carry preClaimForeignFloor= / underClaimForeignFloor=). The quiet gate itself is unchanged: threshold and waits pass straight through.
#   4. QUIET WINDOWS. -QuietRateTable prints the per-UTC-hour QUIET rate of the venue's PROBE lines in -GateLogPath (default every
#      <main checkout>\.claude-state\fleet-runs\*\gate.log) and exits. -PreferQuietWindows: when the current hour's observed rate is under -PreferRatePercent
#      (30) on at least -MinWindowProbes probes and a later hour within -WindowHorizonHours is at or above it, the chain waits (unclaimed) for that hour.
#   5. LOG. -ChainLog (default <RunDir>\chain.log): one line per event, UTC stamp first; the last line is CHAIN_RESULT=<json> (also printed on stdout).
#      The leg's own output goes to <RunDir>\leg-<name>.out.txt, each probe's to <RunDir>\quiet-<name>-<phase>.out.txt, probes append to <RunDir>\gate.log.
#      VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1: each of those transcript names (and -ChainLog) must be absent or a regular file. One that is a directory, a link or a device is judged
#      before any probe, claim or leg: `CHAIN_STOP TRANSCRIPT_PATH_REFUSED path=<p> kind=<k>`, every leg NOT_RUN TRANSCRIPT_PATH_REFUSED, exit 2, CHAIN_RESULT (stdout only when
#      it is -ChainLog); one that turns up later is the same typed stop at its probe, before the child. EXCEPT gate.log (r4, adversary r4 pass 6 A7): it is judged at the
#      preflight like the others, but one that turns non-file later is no stop: that probe runs with NO gate log (the r10 pin rule; its verdict is on stdout, the reason
#      `gate log not handed to the probe` on stderr).
#   6. SUPPLEMENTARY LEGS (VENUE-UM-SUPPLEMENTARY-WHEN-BACHELOR-HELD-1; owner directive 2026-10-18: every playback chain ALSO runs its legs on ultra-magnus when that agent is idle).
#      Only a -Venue bachelor chain, ON by default, off with -NoSupplementary. The same leg is offered on ultra-magnus (role supplementary) (a) after each Bachelor leg ran, and (b) once a leg
#      has waited more than -SupplementaryHeldSec (1800), checked each time the wait loop comes round (queue/heat gate that returns GATE_BUSY, claim line) AND once more when a Bachelor pre-claim
#      or under-claim quiet probe ends VENUE_QUIET_UNKNOWN (under the claim: Bachelor's claim is released first), before the leg is stopped. COVERAGE LIMIT: one probe BLOCKS the loop, and a heavy-slot admission hold inside it can last up to -ProbeAdmissionWaitSec
#      (7200), so the held offer for an admission hold is made when that probe returns (at the latest at the admission ceiling), NOT at 30 minutes; a hold inside the leg child is offered after the leg. An offer needs: the spec's
#      criteria.supplementary block for the backend; ultra-magnus's own claim FREE and no live ticket (Get-VenueSupplementaryIdle, never a process scan); the build ALREADY staged in its
#      cache (the chain stages and builds nothing); the venue's claim taken (one shot, never waited on) and, UNDER it before any work, still no live ticket (else YIELDED_TO_TICKET:
#      released at once, so a waiter that queued meanwhile is served first); one quiet probe (-MaxWaitSec 0) QUIET or COOLDOWN_UNMET. Anything else is one typed
#      `SUPPLEMENTARY_SKIPPED leg=<n> trigger=<t> reason=<R>` line (NO_SUPPLEMENTARY_CRITERIA, BACKEND_NOT_IN_SPEC, SPEC_UNREADABLE, SPEC_CHANGED_AFTER_PLAN, SPEC_READ_TIMEOUT, CHAIN_STOPPED, DEADLINE_NEAR, UM_BUSY, YIELDED_TO_TICKET, UM_NOT_QUIET,
#      UM_SHARE_UNREACHABLE, UM_SHARE_UNKNOWN, UM_REMOTE_JOB_UNRESOLVED, BUILD_NOT_STAGED, TRANSCRIPT_PATH_REFUSED, CLAIM_LOST, SUPPLEMENTARY_ERROR) and the chain goes on. A run writes `LEG <n> SUPPLEMENTARY_RUN` then SUPPLEMENTARY_RAN | SUPPLEMENTARY_FAILED |
#      SUPPLEMENTARY_TIMEOUT, each with `venue=ultra-magnus role=supplementary`, its own receipt (Invoke-VenueLeg) and leg-<n>-ultra-magnus-supplementary.out.txt. It is a bounded child
#      (-SupplementaryMaxSec, 1800, and never past the chain deadline). A supplementary result lives ONLY in CHAIN_RESULT's `supplementary` list: it is never in `legs`, never in ran / failed /
#      notRun, never moves exitCode, the streak rule or a verdict, and an exception in it is a typed skip, never a chain failure. The ultra-magnus build is hashed from ITS cache.
#      REMOTE JOB IDENTITY (VENUE-UM-SUPP-REMOTE-IDENTITY-AND-CACHE-BOUND-1): killing a timed-out client does not stop a remote job it already submitted, and the claim the chain then releases says
#      nothing about that job. The ids the client printed (`DVE_JOB_ID=<id>` lines of its stdout, see Get-VenueRemoteJobIds) go on the TIMEOUT entry (remoteJobIds, remoteJobState, venueIdle) and in
#      one `SUPPLEMENTARY_REMOTE_JOB` line, and are reconciled with named reads of <share>\outbox\<id>.result.json (Get-VenueRemoteJobState): FINISHED (every result landed) is the only idle answer.
#      NOT_FINISHED, or UNKNOWN (no id printed, an unusable id, the share silent) keeps the venue busy for the rest of the chain: every later offer is `SUPPLEMENTARY_SKIPPED ... reason=UM_REMOTE_JOB_UNRESOLVED
#      detail=jobId=<ids> ...` (never a run, never silently idle) until the result lands (`SUPPLEMENTARY_REMOTE_JOB_RECONCILED`). The cache read behind BUILD_NOT_STAGED / UM_SHARE_UNREACHABLE is bounded by
#      its 30 s -TimeoutSec: a read that does not answer is abandoned, never joined or disposed.
#
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueChain.ps1 -Venue bachelor -LegSet display-matrix -Backend cpu -RunDir <rd> `
#       -SourceCommit <40-hex> -BuildManifestSha256 <64-hex> [-PreferQuietWindows] [-OnUnknown Continue] [-DeadlineUtc <iso>]
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueChain.ps1 -QuietRateTable [-Venue bachelor] [-GateLogPath <gate.log>...]
#   pwsh -NoProfile -File tools\profiling\dual-venue\Invoke-VenueChain.ps1 -ClaimStatus [-Venue bachelor]
#
# Exit codes (a leg's OUTCOME is never the exit code: read CHAIN_RESULT and the receipts): 0 every leg ran (Invoke-VenueLeg exited 0 for each); 2 usage (including a Wait-VenueQuiet usage
# error); 3 DEADLINE (-DeadlineUtc passed before every leg ran: queue busy, a live claim, or a window; the rest are NOT_RUN DEADLINE); 4 GATE_UNREADABLE
# and 5 HOST_MISMATCH from Wait-VenueQuiet (the chain stops); 6 at least one leg was NOT_RUN VENUE_QUIET_UNKNOWN, or NOT_RUN VENUE_DRIVER_SCRIPT_MISSING
# (LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: the probe or leg script is gone, its worktree removed under the chain; one typed
# `VENUE_DRIVER_SCRIPT_MISSING path=<script>` line and the chain stops whatever -OnUnknown says); 7 (r2) at least one leg process exited
# non-zero, so it is LEG_FAILED / outcome INVALID in CHAIN_RESULT whatever DVE_OUTCOME it printed (a higher-priority code above is kept); 8 (r1, VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1)
# the chain stopped on a deterministic venue fault: -UnhealthyStreakStop consecutive RAN legs were VENUE_UNHEALTHY with the same DVE_DETAIL key (r1 of
# VENUE-CHAIN-STREAK-DETAIL-NORMALISE-1: the leading reason token, else the text with every number replaced by #, so 'freeDiskGiB 42.4 < 50' and '41.9 < 50' are one fault),
# or the first one carried an owner-only detail token; the rest are NOT_RUN VENUE_UNHEALTHY_STREAK. 8 replaces 0 or 7 (it stops the chain, 7 does not); codes 2-6 above are kept.
# -UnhealthyStreakStop 0 switches off the COUNT rule only: the owner-only first-occurrence stop applies whatever N is.
# -QuietScript / -LegScript / -ClaimDir / -NowUtc / -SupplementaryAgentShare / -TestSupplementaryCapSec (a bound under 60 s for the supplementary child) / -TestSpecReadDelaySec (a spec read that
# stalls) are seams for the offline tests (tools/repo_hygiene/test_venue_chain_runner.py); production passes none.
# PLAN PREFLIGHT (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1; EVERY-FRAME-VISUAL-LEG-SPEC-1 r3 adversary A1/A5/A6/A8 and r1 A2). Before CHAIN_START, a probe or a claim, every planned spec
# is judged by VenueLegSpecPreflight.psm1, the ONE preflight the lease batch calls too: its bytes are read with the bounded read (what is left before -DeadlineUtc less 2 s, under a
# 120 s cap); the leg's own refusals (Get-VenueLegSpecRefusal: schema, backend, shape, visual-capture pair, scale, display, card, legId) are a usage refusal (exit 2, `CHAIN_USAGE
# LEG_SPEC_INVALID|BAD_BACKEND ...`); a spec the chain's own outputs would write into (-ChainLog by identity, a runner-owned name in -RunDir) is `CHAIN_USAGE LEG_SPEC_IS_CHAIN_OUTPUT
# ...`; a read that does not answer within its cap is `CHAIN_USAGE SPEC_READ_TIMEOUT ...`. A read cut short by -DeadlineUtc itself is NOT a usage refusal: the plan falls through to the
# deadline guard (exit 3, `LEG <n> NOT_RUN DEADLINE reason=deadline-before-leg`, CHAIN_RESULT), as an expired deadline always did. Each plan entry keeps the sha256 and text of the
# bytes judged for it; a supplementary offer judges eligibility from that text after a bounded re-read proves the path still holds those bytes (else one typed final
# `SUPPLEMENTARY_SKIPPED ... reason=SPEC_CHANGED_AFTER_PLAN`), and never writes the entry's digest.
[CmdletBinding(DefaultParameterSetName = 'Chain')]
param(
    [ValidateSet('bachelor', 'ultra-magnus')][string]$Venue = 'bachelor',
    [Parameter(ParameterSetName = 'Chain')][string[]]$LegSpec = @(),
    [Parameter(ParameterSetName = 'Chain')][string]$LegSet = '',
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(1, 20)][int]$Repeats = 1,
    [Parameter(ParameterSetName = 'Chain')][ValidateSet('cuda', 'cpu')][string]$Backend,
    [Parameter(ParameterSetName = 'Chain', Mandatory = $true)][string]$RunDir,
    [Parameter(ParameterSetName = 'Chain', Mandatory = $true)][ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit,
    [Parameter(ParameterSetName = 'Chain', Mandatory = $true)][ValidatePattern('^[0-9a-f]{64}$')][string]$BuildManifestSha256,
    [Parameter(ParameterSetName = 'Chain')][string]$Purpose = '',
    [Parameter(ParameterSetName = 'Chain')][string]$SheetCopyDir = '',
    # passed through to Wait-VenueQuiet.ps1 (never relaxed here)
    [Parameter(ParameterSetName = 'Chain')][double]$ThresholdPercent = 20.0,
    # r11 (adversary pass 18 A1): the range of the ticket helper it is handed to (VenueChain.psm1 Get-VenueTicketProbeStaleSec), so a value that helper refuses is a
    # usage error here, before any decision, never a throw after a decided TRANSCRIPT_PATH_REFUSED stop and before its CHAIN_RESULT
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0, 86400)][int]$QuietMaxWaitSec = 600,
    [Parameter(ParameterSetName = 'Chain')][int]$RecheckSec = 90,
    [Parameter(ParameterSetName = 'Chain')][int]$CooldownSec = 120,
    [Parameter(ParameterSetName = 'Chain')][string]$DeadlineUtc = '',
    [Parameter(ParameterSetName = 'Chain')][ValidateSet('Stop', 'Continue')][string]$OnUnknown = 'Stop',
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(60, 86400)][int]$ClaimTtlSec = 10800,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(1, 3600)][int]$ClaimPollSec = 30,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(1, 3600)][int]$TicketPollSec = 5,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0, 20)][int]$TicketKeepMax = 1,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(1, 86400)][int]$ProbeAdmissionWaitSec = 7200,
    [Parameter(ParameterSetName = 'Chain')][switch]$NoTicket,
    [Parameter(ParameterSetName = 'Chain')][switch]$NoSupplementary,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0, 86400)][int]$SupplementaryHeldSec = 1800,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(60, 14400)][int]$SupplementaryMaxSec = 1800,
    [Parameter(ParameterSetName = 'Chain')][string]$SupplementaryAgentShare = '',
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0, 600)][int]$TestSupplementaryCapSec = 0,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0.0, 3600.0)][double]$TestSpecReadDelaySec = 0,
    [Parameter(ParameterSetName = 'Chain')][string]$ChainLog = '',
    [Parameter(ParameterSetName = 'Chain')][switch]$PreferQuietWindows,
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0, 50)][int]$UnhealthyStreakStop = 3,
    [Parameter(ParameterSetName = 'Table', Mandatory = $true)][switch]$QuietRateTable,
    [Parameter(ParameterSetName = 'Status', Mandatory = $true)][switch]$ClaimStatus,
    [string]$ClaimDir = '',
    [string[]]$GateLogPath = @(),
    [double]$PreferRatePercent = 30.0,
    [ValidateRange(1, 23)][int]$WindowHorizonHours = 6,
    [ValidateRange(1, 1000)][int]$MinWindowProbes = 3,
    [string]$NowUtc = '',
    [string]$QuietScript = '',
    [string]$LegScript = ''
)
$ErrorActionPreference = 'Stop'
# VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r8 (pass 12 A9): ValidateSet matches any case and keeps the caller's spelling, while every later check is ordinal (-ceq 'Stop', the
# claim and ticket readers' `venue -cne $Venue`). So each accepted spelling becomes the canonical word here, once, before anything reads it.
# r9 (adversary pass 15 A1): ValidateSet admits a spelling by the INVARIANT culture's ignore-case compare, which ignores characters such as U+00AD (soft hyphen), so an
# ordinal compare here sent 'ultra-<U+00AD>magnus' to bachelor and 'Conti<U+00AD>nue' to Stop. The word is chosen by that same compare, so the member ValidateSet matched is
# the member kept.
$OnUnknown = $(if ([cultureinfo]::InvariantCulture.CompareInfo.Compare([string]$OnUnknown, 'Continue', [Globalization.CompareOptions]::IgnoreCase) -eq 0) { 'Continue' } else { 'Stop' })
$Venue = $(if ([cultureinfo]::InvariantCulture.CompareInfo.Compare([string]$Venue, 'ultra-magnus', [Globalization.CompareOptions]::IgnoreCase) -eq 0) { 'ultra-magnus' } else { 'bachelor' })
# DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 r2 (adversary A3): a caller's $PSNativeCommandUseErrorActionPreference = $true is inherited by `& script`, and with Stop it turns a
# leg's or quiet probe's documented non-zero exit (a spec refusal, exit 6) into a terminating error before the typed result and the next leg. The raw launches below read
# $LASTEXITCODE themselves, as Invoke-VenueLeg's matrix walk does.
$PSNativeCommandUseErrorActionPreference = $false
$here = $PSScriptRoot
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the leg-spec preflight shared with Invoke-VenueLeaseBatch.ps1 (bounded read, the leg's refusals, the output identity guard)
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1 r2: the bounded supplementary child's warm-up (Invoke-VenueBoundedProcess, below), as the lease batch runner does: the job type's background
# compile starts here and DualVenueRunner.psm1 is held, so the child starts suspended in its job and its lease-end kill is proved by the job, long before the first leg
[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })

function Stop-Usage([string]$Message) {
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r2 (pass 4 A8): inside the output census with a transcript refusal already decided, a census usage refusal (a blank -SheetCopyDir, an
    # underivable strip folder, a legId that is no plain leaf) only keeps the chain log off: the typed TRANSCRIPT_PATH_REFUSED stop and CHAIN_RESULT still publish on stdout
    if ($script:censusUnderRefusal) { throw [System.OperationCanceledException]::new("CHAIN_USAGE $Message") }
    [Console]::Error.WriteLine("CHAIN_USAGE $Message"); exit 2
}

# `pwsh -File` passes an array argument as ONE string, so -LegSpec a.json,b.json and -GateLogPath x,y are split on commas (an entry that is itself an existing
# path is kept whole).
function Expand-PathList([string[]]$Items) {
    foreach ($i in $Items) {
        if ([string]::IsNullOrWhiteSpace($i)) { continue }
        if ((Test-Path -LiteralPath $i) -or $i -notlike '*,*') { $i; continue }
        $i -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ }
    }
}
$LegSpec = @(Expand-PathList $LegSpec)
$GateLogPath = @(Expand-PathList $GateLogPath)

function Get-GateLogs {
    if ($GateLogPath.Count -gt 0) { return @($GateLogPath) }
    $fr = Join-Path (Get-VenueMainRoot -From $here) '.claude-state\fleet-runs'
    @(Get-ChildItem -Path (Join-Path $fr '*\gate.log') -File -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
}

function Get-RateTable {
    $logs = Get-GateLogs
    $records = ConvertFrom-VenueGateLog -Path $logs -Venue $Venue
    [pscustomobject]@{ logs = $logs; table = (Get-VenueQuietRateTable -Records $records) }
}

if ($PSCmdlet.ParameterSetName -eq 'Table') {
    $now = $(if ($NowUtc) { [DateTimeOffset]::Parse($NowUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime } else { [DateTime]::UtcNow })
    $rt = Get-RateTable
    Write-Output "QUIET_RATE_SOURCES logs=$($rt.logs.Count)"
    Format-VenueQuietRateTable -Table $rt.table -Venue $Venue
    $w = Select-VenueQuietWindow -Table $rt.table -NowUtc $now -PreferRatePercent $PreferRatePercent -HorizonHours $WindowHorizonHours -MinProbes $MinWindowProbes
    Write-Output ('WINDOW_CHOICE=' + ($w | ConvertTo-Json -Compress))
    exit 0
}

if ($PSCmdlet.ParameterSetName -eq 'Status') {
    Format-VenueClaimStatus -Status (Get-VenueClaimStatus -Venue $Venue -ClaimDir $ClaimDir)
    exit 0
}

# ---------------------------------------------------------------- chain mode ----------------------------------------------------------------
if (-not $QuietScript) { $QuietScript = Join-Path $here 'Wait-VenueQuiet.ps1' }
if (-not $LegScript) { $LegScript = Join-Path $here 'Invoke-VenueLeg.ps1' }
foreach ($s in $QuietScript, $LegScript) { if (-not (Test-Path -LiteralPath $s -PathType Leaf)) { Stop-Usage "no script at '$s'" } }
if (($LegSpec.Count -gt 0) -eq [bool]$LegSet) { Stop-Usage 'name the legs with exactly one of -LegSpec <path>... or -LegSet <name>' }
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$RunDir = (Resolve-Path -LiteralPath $RunDir).Path
if (-not $ChainLog) { $ChainLog = Join-Path $RunDir 'chain.log' }
$t0 = [DateTime]::UtcNow
$deadline = $(if ($DeadlineUtc) { [DateTimeOffset]::Parse($DeadlineUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime } else { $t0.AddHours(6) })
$pwshExe = [Environment]::ProcessPath
if (-not $Purpose) { $Purpose = "Invoke-VenueChain $(Split-Path -Leaf $RunDir)" }

function L([string]$Message) {
    $line = "$([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')) $Message"
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r1 adversary A2): -ChainLog is written only once the identity guard proved it is no leg spec ($chainLogSafe); stdout always gets the line
    # r2 adversary A1 (r1 pass 3 A3): and every append goes through the identity-checked writer, so a -ChainLog name that became a link to a judged spec AFTER the guard is refused on
    # the handle the append would use (the spec is untouched; the log stops, stdout goes on). Any other write failure throws, as the append always did.
    if ($script:chainLogSafe) {
        $w = Write-VenueChainOutput -Path $script:chainLogFs -Text ($line + [Environment]::NewLine) -Append -SpecKeys $script:chainSpecKeys
        if ($w.state -ceq 'REFUSED') { $script:chainLogSafe = $false; Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT -ChainLog $($w.reason): the chain log is not written from here on" }
        elseif ($w.state -cne 'WRITTEN' -and ($script:transcriptRefusal -or $script:transcriptRefusalSeen -or $script:suppEvidenceSeen -or $script:stopReason -cin @('TRANSCRIPT_PATH_REFUSED', 'DEADLINE'))) {   # (r2 pass 4 A3: a supplementary refusal too; r10 pass 16 A3: a supplementary DEADLINE_NEAR skip)
            # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r1 (pass 2 A3): once a transcript refusal is decided, a chain log that cannot be written (read-only, held) never costs the typed
            # stop or CHAIN_RESULT: the log stops and stdout goes on. r8 (pass 13 A1, the pass 12 A2 sibling): so does a DEADLINE stop (a cut check's exit 3)
            $script:chainLogSafe = $false; Write-ChainDiag "the chain log '$ChainLog' was not writable ($($w.reason -replace '\s+', ' ')): the $(if ($script:stopReason) { $script:stopReason } elseif ($script:transcriptRefusal -or $script:transcriptRefusalSeen) { 'TRANSCRIPT_PATH_REFUSED' } else { 'CHAIN_RESULT' }) record goes to stdout only"
        }
        elseif ($w.state -cne 'WRITTEN') { throw "the chain log '$ChainLog' could not be written: $($w.reason)" }
    }
    Write-Output $line
}
function Write-ChainFile([string]$Path, [string]$Text) {
    # r2 adversary A1: a chain-owned output file (a probe's output, a leg transcript) written through the identity-checked writer (truncate and write). REFUSED (the name is a
    # judged spec by now) leaves the spec untouched and is reported on stderr; any other failure throws, as the direct write did.
    $w = Write-VenueChainOutput -Path $Path -Text $Text -SpecKeys $script:chainSpecKeys
    if ($w.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT $($w.reason): the output was not written"; return }
    if ($w.state -cne 'WRITTEN') { throw "'$Path' could not be written: $($w.reason)" }
}
$chainSpecKeys = [string[]]::new(0)
$chainLogFs = $ChainLog
# DV-PLANNED-SPEC-HASH-BIND-R9-RESIDUE-1 r2 (adversary pass 2 A2): a diagnostic written from a catch is best-effort too: a stderr that cannot be written (closed or disposed by the
# caller) never replaces the observed result, CHAIN_RESULT or the next leg.
function Write-ChainDiag([string]$Text) { try { [Console]::Error.WriteLine($Text) } catch { } }

# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (header, PLAN PREFLIGHT): the bounded read's cap, and $planDeadlineHit, set when -DeadlineUtc itself left no room for a read (or cut one short): the
# plan then falls through to the deadline guard in the leg loop (exit 3), never to a usage refusal and never to a probe.
$specReadCapSec = 120.0
$planDeadlineHit = $false
function Read-PlanSpec([string]$Path) {
    # One bounded read of a planned spec (VenueLegSpecPreflight.psm1, the lease batch's read). state OK (bytes) | FAILED (error) | TIMEOUT (no answer within the cap while the deadline
    # was further off) | DEADLINE (the room before -DeadlineUtc, less 2 s, was the bound and it ran out)
    # r1 adversary A8: the read is also handed -DeadlineUtc itself (no read starts, and no answer is taken, at or after it), and a timeout is classified by the room left NOW: only a
    # read that used its whole cap while the deadline is still more than the reserve away is the typed SPEC_READ_TIMEOUT; any other is the deadline's (the fall-through).
    # r6 (adversary pass 8 A6): STICKY. Once the deadline has cut one planning read short, no later entry is read or judged (a wall clock stepped back would otherwise hand the next
    # read a fresh allowance and a usage refusal could pre-empt the recorded deadline): every later entry is the deadline's too, and the plan falls through to exit 3.
    if ($script:planDeadlineHit) { return [pscustomobject]@{ state = 'DEADLINE'; bytes = $null; error = $null; bound = 0.0; identity = '' } }
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $specReadCapSec
    $capBound = ($bound -ge $specReadCapSec)
    $planRead = Read-VenueLegSpecBytesWithin -Path $Path -BoundSec $bound -DelayMs ([int][Math]::Round($TestSpecReadDelaySec * 1000.0)) -NotAfterUtc $deadline
    if ($planRead.state -ceq 'TIMEOUT') {
        # r9 (pass 14 A1 class): a read the -NotAfterUtc end cut (deadlineCut, from the native read's own clock reading) is the deadline's, whatever the wall clock reads now
        $roomNow = ($deadline - [DateTime]::UtcNow).TotalSeconds
        return [pscustomobject]@{ state = $(if ($capBound -and $roomNow -gt 2.0 -and -not [bool]$planRead.deadlineCut) { 'TIMEOUT' } else { 'DEADLINE' }); bytes = $null; error = $null; bound = $bound; identity = '' }
    }
    # r3 adversary (adversary-95105816.json A1): the identity of the handle the bytes were read through goes back with them; dropped here, every plan entry kept an empty
    # specIdentity and only the census identity was protected (a spec replaced between this read and the census left the judged file writable through -ChainLog)
    [pscustomobject]@{ state = $planRead.state; bytes = $planRead.bytes; error = $planRead.error; bound = $bound; identity = [string]$planRead.identity }
}
function Get-PlanSpecText([byte[]]$Bytes) {
    # decoded BOM-detected, as File.ReadAllText does (the text the legId and the planned leg type are read from)
    try { $rdr = [IO.StreamReader]::new([IO.MemoryStream]::new([byte[]]$Bytes), [Text.Encoding]::UTF8, $true); try { $rdr.ReadToEnd() } finally { $rdr.Dispose() } } catch { '' }
}
function Assert-PlanSpecRunnable([string]$Path, [byte[]]$Bytes, [string]$SpecText, [string]$LegBackend, [string]$PlannedSha) {
    # EFVLS r3 A8 / r1 A2: the refusals Invoke-VenueLeg throws before it generates or submits anything, judged on THESE bytes by the predicate the lease batch calls
    # (Get-VenueLegSpecRefusal), so a spec the leg refuses costs no probe, claim or queue place. The strict legType read is this plan's own (Get-VenuePlannedLegType).
    $strictType = Get-VenuePlannedLegType -SpecText $SpecText   # the planning read's own strict type (the same text), never a re-read at classification
    $rf = try { Get-VenueLegSpecRefusal -Bytes $Bytes -Path $Path -Backend $LegBackend -PlannedLegType $strictType }
    catch { [pscustomobject]@{ code = 'LEG_SPEC_INVALID'; message = "'$Path' cannot be run: the leg spec cannot be judged ($($_.Exception.Message -replace '\s+', ' '))" } }
    if ($rf.code) { Stop-Usage "$($rf.code) $($rf.message)$(if ($PlannedSha) { " (planned_sha256=$PlannedSha)" }); no probe or claim is taken on it" }
}

# The planned legs: name, spec path, backend ('' = whatever the spec lists, as Invoke-VenueLeg does with no -Backend).
$plan = [System.Collections.Generic.List[object]]::new()
if ($LegSet) {
    Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force
    $setPath = Join-Path $here "legsets\$LegSet.json"
    $sp = try { Get-DvLegSetPlan -LegSetPath $setPath -Repeats $Repeats -Backend $(if ($Backend) { $Backend } else { '' }) } catch { Stop-Usage $_.Exception.Message }
    # r6 (adversary-de8e3799.json A3): the planned leg type is read HERE, at planning, before any leg runs; a spec replaced later never grants an exemption
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A3): no second read of the path. The type is the planner's own (Get-DvLegSetPlan judged it from the
    # bytes it hashed), and the planner's raw sha256 goes to the child as -ExpectSpecSha256, so the leg runs the planned bytes or refuses DVE_LEG_SPEC_CHANGED
    # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 (sol r6 INV-3 sibling): each entry keeps the sha256 of the spec bytes the set planner judged (Get-DvLegSetPlan), and every leg child
    # below is bound to it with -ExpectSpecSha256, so bytes swapped in after planning (a committed visual twin's) are refused by the leg, never run in the planned speed slot
    foreach ($e in $sp.plan) {
        $ePlanned = $(if ($null -ne $e.PSObject.Properties['plannedLegType']) { $e.PSObject.Properties['plannedLegType'].Value } else { $null })
        # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A8, r1 A2, as the lease batch's -LegSet route): one bounded read of the entry's path; its bytes must be the ones the planner
        # judged (SPEC_CHANGED_AFTER_PREFLIGHT otherwise), and they must pass the leg's own refusals before any probe or claim. Their text is kept for the supplementary offer (A5).
        $eRead = Read-PlanSpec ([string]$e.specPath)
        if ($eRead.state -ceq 'TIMEOUT') { Stop-Usage "SPEC_READ_TIMEOUT '$($e.specPath)' cannot be run: the leg spec could not be read within $([Math]::Round($eRead.bound, 1)) s (planned_sha256=$($e.specSha256)); no probe or claim is taken on it" }
        if ($eRead.state -ceq 'FAILED') { Stop-Usage "LEG_SPEC_UNREADABLE '$($e.specPath)' could not be read after the leg-set planner judged it ($($eRead.error -replace '\s+', ' ')) (planned_sha256=$($e.specSha256))" }
        $eText = ''
        if ($eRead.state -ceq 'OK') {
            $eSha = Get-VenueLegSpecSha256 -Bytes ([byte[]]$eRead.bytes)
            if ($eSha -cne [string]$e.specSha256) { Stop-Usage "SPEC_CHANGED_AFTER_PREFLIGHT '$($e.specPath)' cannot be run: the leg spec read as sha256 $eSha after the leg-set planner judged sha256 $($e.specSha256) (planned_sha256=$($e.specSha256)); no probe or claim is taken on bytes the planner did not judge" }
            $eText = Get-PlanSpecText ([byte[]]$eRead.bytes)
            Assert-PlanSpecRunnable ([string]$e.specPath) ([byte[]]$eRead.bytes) $eText ([string]$e.backend) ([string]$e.specSha256)
        } else { $planDeadlineHit = $true }
        $plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}' -f $e.seq, $e.legId, $e.backend); spec = $e.specPath; backend = $e.backend; specSha256 = [string]$e.specSha256
            plannedLegType = $(if ($ePlanned -is [string] -and ($ePlanned -ceq 'export' -or $ePlanned -ceq 'playback')) { $ePlanned } else { 'unknown' }); specText = $eText
            legId = [string]$e.legId; specIdentity = $(if ($eRead.state -ceq 'OK') { [string]$eRead.identity } else { '' }) })   # (r2 pass 2 A1 sheet names; A4 the judged identity)
    }
} else {
    $seq = 0
    foreach ($ref in $LegSpec) {
        $seq++
        $path = $(if (Test-Path -LiteralPath $ref -PathType Leaf) { $ref } elseif (Test-Path -LiteralPath (Join-Path $here "legs\$ref") -PathType Leaf) { Join-Path $here "legs\$ref" } else { Stop-Usage "no leg spec at '$ref'" })
        $path = (Resolve-Path -LiteralPath $path).Path
        # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: ONE read of the spec's bytes names the leg AND gives the sha256 its child is bound to (RAW bytes, no line-ending normalisation:
        # the hash Invoke-VenueLeg's -ExpectSpecSha256 takes), decoded BOM-detected as File.ReadAllText does. Bytes that cannot be read here are a usage refusal before any claim:
        # an unread spec has no planned hash to bind the child to.
        # (r2, adversary A2: a direct assignment, so an empty file is a zero-length array; `$x = try { <empty array> }` enumerates it to $null and the hash then threw)
        # r6 (adversary-fa329743.json A4): the spec is read ONCE at planning; its legId and its planned leg type both come from that one decoded text (the same bytes the hash covers)
        # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A1): that one read is the shared BOUNDED read, never a synchronous ReadAllBytes a stalled share could hold past -DeadlineUtc.
        # No answer within the 120 s cap is the typed SPEC_READ_TIMEOUT; a read the deadline itself cut short leaves the entry unjudged and the plan falls through to the deadline guard.
        $specRead = Read-PlanSpec $path
        if ($specRead.state -ceq 'TIMEOUT') { Stop-Usage "SPEC_READ_TIMEOUT '$path' cannot be run: the leg spec could not be read within $([Math]::Round($specRead.bound, 1)) s; no probe or claim is taken on it" }
        if ($specRead.state -ceq 'FAILED') { Stop-Usage "LEG_SPEC_UNREADABLE '$path' could not be read to plan it ($($specRead.error -replace '\s+', ' '))" }
        $specJudged = ($specRead.state -ceq 'OK')
        if (-not $specJudged) { $planDeadlineHit = $true }
        $specBytes = [byte[]]::new(0)
        if ($specJudged) { $specBytes = [byte[]]$specRead.bytes }
        $specSha256 = $(if ($specJudged) { Get-VenueLegSpecSha256 -Bytes $specBytes } else { '' })
        $specText = Get-PlanSpecText $specBytes
        $legId = try { [string](($specText | ConvertFrom-Json).legId) } catch { '' }
        if ($legId -cnotmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,80}$') { $legId = [IO.Path]::GetFileNameWithoutExtension($path) }
        $plannedType = Get-VenuePlannedLegType -SpecText $specText   # r6 (adversary-de8e3799.json A3): read at planning, before any leg runs
        # EFVLS r3 A8 / r1 A2: the leg's own refusals on these bytes, before CHAIN_START, a probe or a claim
        if ($specJudged) { Assert-PlanSpecRunnable $path $specBytes $specText $(if ($Backend) { $Backend } else { '' }) '' }
        for ($r = 1; $r -le $Repeats; $r++) {
            $plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}' -f ($plan.Count + 1), $legId, $(if ($Backend) { $Backend } else { 'spec' })); spec = $path; backend = $(if ($Backend) { $Backend } else { '' }); specSha256 = $specSha256; plannedLegType = $plannedType; specText = $specText
                legId = $legId; specIdentity = $(if ($specJudged) { [string]$specRead.identity } else { '' }) })   # (r2 pass 2 A1 sheet names; A4 the judged identity)
        }
    }
}

# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A6): the chain's outputs must not be able to write into a judged spec. -ChainLog is appended to from CHAIN_START on, every probe's output
# is redirected to <RunDir>\quiet-<name>-<phase>.out.txt, and so on: a spec that IS one of them (by name, by another spelling or by a hard link: the same file identity) is refused
# here, before CHAIN_START, by the shared identity guard (Get-VenueChainOutputRefusal). Its reads are bounded like the spec read; the deadline cutting them short falls through to the
# deadline guard, as above.
# r1 adversary A1-A6/A8/A15: ONE bounded native pass compares the identity of every distinct spec (paths kept ordinally: two files of a case-sensitive folder are two specs) with
# the identity of every EXISTING file the chain writes or deletes: -ChainLog (its file system path: a provider-qualified spelling is resolved first), this venue's claim file and
# ultra-magnus's when a supplementary offer can claim it (a claim file the chain cannot parse is deleted as stale), the runner-owned names in -RunDir, everything under -RunDir\quiet
# and the ticket folders. A link, junction, UNC or 8.3 spelling reaches the same identity; a location the pass cannot read is refused (fail closed). Until the pass proves -ChainLog
# is not a spec, nothing is written to it ($chainLogSafe): a plan the deadline ended before the pass could run still prints its LEG and CHAIN_RESULT lines on stdout (exit 3).
function Resolve-ChainOutputFsPath([string]$Name, [string]$PathText) {
    # r7 (adversary c329548b A6): the FILE SYSTEM path of a chain output parameter, or a usage refusal. A provider-internal path (Env:TEMP is the bare text TEMP) was read by
    # the census and the native append as a file in the PROCESS directory; the base handed the original spelling to Add-Content and never retargeted it. The one rule is
    # VenueLegSpecPreflight.psm1 Resolve-VenueFileSystemPath (FileSystem provider, fully qualified), which the lease batch resolves -SheetCopyDir by too.
    $fs = Resolve-VenueFileSystemPath -Path $PathText
    if (-not $fs) { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT $Name '$PathText' is not a file system path (another provider's item, or a path that cannot be resolved); no probe or claim is taken" }
    $fs
}

# VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 (PR #1000 pass-7 A10): every transcript the chain opens in -RunDir must be absent or a regular file: each planned leg's two probe transcripts
# and its own, and, for a leg a supplementary offer can take, the ultra-magnus probe's (both triggers) and the supplementary leg's. The census above walks a DIRECTORY at such a
# name and clears it (it holds no spec), and opening it later threw before any verdict or CHAIN_RESULT (a probe's), or lost the transcript of a leg that ran anyway (a leg's).
# A name that is a directory, a link or a device, or whose kind cannot be read, is judged HERE, before any probe, claim or leg: every leg NOT_RUN TRANSCRIPT_PATH_REFUSED,
# exit 2, and the CHAIN_RESULT line. A name made after this check is the same typed stop at the probe's open (Invoke-QuietProbe).
$transcriptKindScript = {
    # one 'path=<p> kind=directory|link|device|unreadable' line per name that is neither absent nor a regular file
    # r3 (r2 pass 5 A2): $G is the caller's grant (synchronized: t0 = the Stopwatch timestamp the grant started at, bound = its seconds, stop = the caller gave up). No lookup
    # starts at or after -DeadlineUtc (UTC), past the grant by the MONOTONIC clock, or once the caller stopped waiting, so a worker never spends time outside its grant.
    # r5 (adversary pass 8 A3): the LAST line is '#KIND_READ_COMPLETE' only when every name was read; a worker its grant or the deadline cut prints none, so an empty answer
    # never stands for "every name checked" (the caller reads a missing marker as unanswered, whatever its own clock says)
    param([string[]]$Paths, [long]$NotAfterTicks = 0, [hashtable]$G = $null)
    $cut = $false
    foreach ($p in $Paths) {
        # r2 pass 4 A6: no lookup starts at or after -DeadlineUtc (the caller reads DEADLINE). r9 (pass 14 A1): the deadline's cut SAYS so ('#KIND_READ_CUT_DEADLINE'), so a
        # caller whose wall clock stepped back before it classified the answer still reads DEADLINE, never the cap's TIMEOUT (a kind=unanswered refusal, exit 2)
        # r11 (pass 18 A3): the cause is written into the synchronized grant BEFORE the marker is emitted, so a worker paused before its async completion still hands it over
        if ($NotAfterTicks -gt 0 -and [DateTime]::UtcNow.Ticks -ge $NotAfterTicks) { $cut = $true; if ($null -ne $G) { $G.cut = 'deadline' }; '#KIND_READ_CUT_DEADLINE'; break }
        if ($null -ne $G -and ($G.stop -or (([Diagnostics.Stopwatch]::GetTimestamp() - [long]$G.t0) / [double][Diagnostics.Stopwatch]::Frequency) -ge [double]$G.bound)) { $cut = $true; break }
        $k = ''
        try {
            $a = [IO.File]::GetAttributes($p)
            $k = $(if ($a -band [IO.FileAttributes]::Directory) { 'directory' } elseif ($a -band [IO.FileAttributes]::ReparsePoint) { 'link' } elseif ($a -band [IO.FileAttributes]::Device) { 'device' } else { '' })
        } catch [IO.FileNotFoundException] { } catch [IO.DirectoryNotFoundException] { } catch { $k = 'unreadable' }
        if ($k) { "path=$p kind=$k" }
    }
    # r10 (adversary pass 17 A1): the completion marker is published only after a FINAL clock sample: a last lookup that started before -DeadlineUtc and returned after it
    # is the deadline's cut (a caller whose clock stepped back would otherwise accept the late answer as OK)
    # r12 (adversary pass 19 A3): and a last lookup that returned past the MONOTONIC grant, or after the caller gave up, publishes no marker (an unanswered read)
    if (-not $cut) {
        if ($NotAfterTicks -gt 0 -and [DateTime]::UtcNow.Ticks -ge $NotAfterTicks) { if ($null -ne $G) { $G.cut = 'deadline' }; '#KIND_READ_CUT_DEADLINE' }
        elseif ($null -eq $G -or -not ($G.stop -or (([Diagnostics.Stopwatch]::GetTimestamp() - [long]$G.t0) / [double][Diagnostics.Stopwatch]::Frequency) -ge [double]$G.bound)) { '#KIND_READ_COMPLETE' }
    }
}
function Get-TranscriptAbandonedState([string]$WorkerCut, [string]$State) {
    # r11 (adversary pass 18 A3): the state of a worker given up on before its async completion. A worker that saw the deadline wrote 'deadline' into its synchronized
    # grant ($G.cut) before it emitted the cut, so that cause is kept even when the worker had not completed at the IsCompleted check (paused between the marker and
    # its completion): a full 30 s grant read the cap's TIMEOUT there (kind=unanswered, exit 2) where the chain owes DEADLINE (exit 3). Pure, so the sweep drives it.
    if ($WorkerCut -ceq 'deadline') { return 'DEADLINE' }
    $State
}
function Get-TranscriptRefusalsWithin([string[]]$Paths, [double]$CapSec = 30.0) {
    # r1 adversary A7: the kinds are read on a worker (the worker is abandoned, never joined: a stalled -RunDir share cannot hold the chain past its deadline).
    # r2 (r1 pass 3 A4): the bound is taken HERE, immediately before the worker starts (what is left before -DeadlineUtc less the 2 s reserve, -CapSec cap), never handed in from an
    # earlier sample; a bound <= 0 starts no worker. An answer is used only when it came within that bound, by a monotonic clock started with the worker, AND before -DeadlineUtc
    # (a caller descheduled past the bound finds a finished worker, and that late answer is refused too). state OK (lines: one 'path=<p> kind=<k>' per name that is neither absent
    # nor a regular file) | DEADLINE (the deadline bounded the read, or it had passed) | TIMEOUT (the full -CapSec ran out first).
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $CapSec
    if ($bound -le 0) { return [pscustomobject]@{ state = (Get-TranscriptKindAnswerState $bound $CapSec $false 0.0 ([DateTime]::UtcNow) $deadline); lines = [string[]]@() } }
    $g = [hashtable]::Synchronized(@{ t0 = [long]0; bound = [double]0; stop = $false; cut = '' })   # (r11 pass 18 A3: cut = the worker's own cause)
    $ps = [powershell]::Create()
    [void]$ps.AddScript($script:transcriptKindScript.ToString()).AddArgument([string[]]$Paths).AddArgument([long]$deadline.Ticks).AddArgument($g)
    # (r2 pass 4 A6: the grant is taken again AFTER the runspace is made, immediately before it starts, so setup time is never granted twice)
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $CapSec
    if ($bound -le 0) { $ps.Dispose(); return [pscustomobject]@{ state = (Get-TranscriptKindAnswerState $bound $CapSec $false 0.0 ([DateTime]::UtcNow) $deadline); lines = [string[]]@() } }
    $g.bound = $bound; $g.t0 = [Diagnostics.Stopwatch]::GetTimestamp()
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $h = $ps.BeginInvoke()
    $wc = @{ deadline = $false }   # r9 (pass 14 A1 / pass 11 A6): set when the wait itself ended on the deadline's room
    $answered = Wait-TranscriptWorker $h $sw $bound $wc
    $state = Get-TranscriptCutStateNow $wc.deadline $bound $CapSec $answered $sw.Elapsed.TotalSeconds
    # (r1 pass 2 A2: an abandoned worker is counted in VenueAbandonedReads, as the baseline's and the lease batch's are, so Complete-VenueProcess ends the process at once)
    # r10 (pass 16 A1): a worker that completed while its caller was descheduled past the wait's last slice is READ, never abandoned unread: its cause decides below
    # r11 (pass 18 A3): a worker still running here may have seen the deadline already (paused between its cut and its completion); its cause is read from $g
    if (-not $answered -and -not $h.IsCompleted) { $g.stop = $true; & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }; [void]$ps.BeginStop($null, $null); return [pscustomobject]@{ state = (Get-TranscriptAbandonedState ([string]$g.cut) $state); lines = [string[]]@() } }
    # r10 (pass 16 A1): the answer is read BEFORE a non-OK state returns, so a worker's own deadline cut ('#KIND_READ_CUT_DEADLINE') is kept: an answered worker judged
    # non-OK by a clock read late (a step undone) was disposed unread, and a full 30 s grant made the deadline's cut the cap's TIMEOUT (kind=unanswered, exit 2)
    $r = try { [string[]]@($ps.EndInvoke($h) | ForEach-Object { [string]$_ }) } catch { [string[]]@() } finally { $ps.Dispose() }
    if ($wc.deadline -or (@($r) -ccontains '#KIND_READ_CUT_DEADLINE') -or [string]$g.cut -ceq 'deadline') { return [pscustomobject]@{ state = 'DEADLINE'; lines = [string[]]@() } }
    if (-not $answered -or $state -cne 'OK') { return [pscustomobject]@{ state = $(if ($state -ceq 'OK') { 'TIMEOUT' } else { $state }); lines = [string[]]@() } }
    # r5 (adversary pass 8 A3): the worker's grant clock and this caller's stopwatch start apart, so the caller's OK alone does not prove the worker read every name: an answer
    # without the completion marker is an unanswered read (the deadline's or the cap's, by the same rule), never an empty OK
    # r9 (pass 14 A1): a worker the deadline cut says so, and that cause is kept: it is never judged again against a wall clock read later (one that stepped back read TIMEOUT)
    if (@($r)[-1] -cne '#KIND_READ_COMPLETE') { return [pscustomobject]@{ state = (Get-TranscriptCutStateNow ($wc.deadline -or (@($r) -ccontains '#KIND_READ_CUT_DEADLINE')) $bound $CapSec $false $sw.Elapsed.TotalSeconds); lines = [string[]]@() } }
    [pscustomobject]@{ state = 'OK'; lines = [string[]]@($r | Where-Object { $_ -cne '#KIND_READ_COMPLETE' }) }
}
function Get-TranscriptKindAnswerState([double]$BoundSec, [double]$CapSec, [bool]$Answered, [double]$ElapsedSec, [datetime]$NowUtc, [datetime]$DeadlineUtc) {
    # r2 (r1 pass 3 A4): the one rule for a kind answer, pure (the sweep test drives it with a fake clock). A bound <= 0 started no worker; an answer counts only when it came
    # within the bound (monotonic elapsed) AND the caller reads it before -DeadlineUtc. Otherwise the deadline's (it bounded the wait, or it has passed) or the cap's.
    if ($BoundSec -gt 0 -and $Answered -and $ElapsedSec -le $BoundSec -and $NowUtc -lt $DeadlineUtc) { return 'OK' }
    if ($BoundSec -lt $CapSec -or $NowUtc -ge $DeadlineUtc) { 'DEADLINE' } else { 'TIMEOUT' }
}
function Get-TranscriptAnswerStateNow([double]$BoundSec, [double]$CapSec, [bool]$Answered, [double]$ElapsedSec) {
    # r3 (r2 pass 5 A2): the rule above read now; a wait the deadline's room (less its 2 s reserve) ended, even under a full 30 s grant (a forward UTC step), is the deadline's
    # r4 (adversary r4 pass 6 A6): and an ANSWERED wait read inside that reserve is the deadline's too (a forward UTC step during the slice the worker signalled in): the reserve
    # ends the grant whatever the answer, so OK is never returned with 2 s or less of room
    Get-TranscriptAnswerStateAt $BoundSec $CapSec $Answered $ElapsedSec ([DateTime]::UtcNow) $deadline
}
function Get-TranscriptAnswerStateAt([double]$BoundSec, [double]$CapSec, [bool]$Answered, [double]$ElapsedSec, [datetime]$NowUtc, [datetime]$DeadlineUtc) {
    # r4: Get-TranscriptAnswerStateNow's rule, pure (the A6 sweep drives it with a fake clock)
    $s = Get-TranscriptKindAnswerState $BoundSec $CapSec $Answered $ElapsedSec $NowUtc $DeadlineUtc
    if ($s -cne 'DEADLINE' -and ($DeadlineUtc - $NowUtc).TotalSeconds -le 2.0) { 'DEADLINE' } else { $s }
}
function Get-TranscriptCutStateAt([bool]$DeadlineSeen, [double]$BoundSec, [double]$CapSec, [bool]$Answered, [double]$ElapsedSec, [datetime]$NowUtc, [datetime]$DeadlineUtc) {
    # r9 (pass 14 A1, pass 11 A6): the rule above with the cause already SEEN kept. A wait that ended on the deadline's room, or a worker that stopped at the deadline, is the
    # deadline's (DEADLINE, exit 3) whatever the wall clock reads when the answer is classified: a clock that stepped back after the cut made it the cap's TIMEOUT, then a
    # kind=unanswered refusal (TRANSCRIPT_PATH_REFUSED, exit 2). Pure, so the sweep drives it with a fake clock.
    if ($DeadlineSeen) { return 'DEADLINE' }
    Get-TranscriptAnswerStateAt $BoundSec $CapSec $Answered $ElapsedSec $NowUtc $DeadlineUtc
}
function Get-TranscriptCutStateNow([bool]$DeadlineSeen, [double]$BoundSec, [double]$CapSec, [bool]$Answered, [double]$ElapsedSec) {
    Get-TranscriptCutStateAt $DeadlineSeen $BoundSec $CapSec $Answered $ElapsedSec ([DateTime]::UtcNow) $deadline
}
function Get-TranscriptWaitSliceMs([double]$BoundSec, [double]$ElapsedSec, [datetime]$NowUtc, [datetime]$DeadlineUtc) {
    # r3 (r2 pass 5 A2): the next slice of a transcript worker's wait, pure (the sweep test drives it with a fake clock): at most 50 ms, never past what is left of the grant
    # (monotonic elapsed) nor of the room before -DeadlineUtc less its 2 s reserve (the wall clock, read again for EVERY slice, so a caller descheduled before the wait or a
    # forward UTC step during it is seen within one slice). 0 = stop waiting.
    $left = [Math]::Min([double]($BoundSec - $ElapsedSec), ($DeadlineUtc - $NowUtc).TotalSeconds - 2.0)   # r7 (hosted CI, the r10 Min/Max lint): a double first operand, never the Int32 overload
    # r10 (adversary pass 17 A4): rounded DOWN, never up to a 1 ms floor: a room under 1 ms is no slice (0 = stop), so a slice never exceeds the grant or the UTC room
    $ms = [Math]::Min(50.0, [Math]::Floor($left * 1000.0))
    if ($ms -lt 1.0) { return 0 }
    [int]$ms
}
function Wait-TranscriptAnswer([scriptblock]$WaitSlice, [scriptblock]$ElapsedSec, [scriptblock]$NowUtc, [double]$BoundSec, [datetime]$DeadlineUtc, [hashtable]$Cut = $null) {
    # r3 (r2 pass 5 A2): ONE WaitOne of a grant sampled before the wait slept through a delay before it and a UTC step during it. The wait is sliced (Get-TranscriptWaitSliceMs)
    # and its room recomputed before every slice; $true = the worker answered within a slice of its grant. The three seams are the clock and the wait (a fake in the sweep test).
    # r9 (pass 11 A6, pass 14 A1): a wait that ends because the room before -DeadlineUtc (less its 2 s reserve) ran out sets $Cut.deadline, from the SAME clock reading
    # that ended it, so the caller keeps the deadline's cause instead of reading the wall clock again (a clock stepped back made it the cap's TIMEOUT)
    while ($true) {
        $el = [double](& $ElapsedSec); $now = [datetime](& $NowUtc)
        $ms = Get-TranscriptWaitSliceMs $BoundSec $el $now $DeadlineUtc
        # (r10 pass 17 A4: the slice is 0 once the room is under 1 ms, so the room's cut is judged by that same rule, never by an exact 2.0 s that a rounding residue misses)
        if ($ms -le 0) { if ($null -ne $Cut -and (($DeadlineUtc - $now).TotalSeconds - 2.0) * 1000.0 -lt 1.0) { $Cut.deadline = $true }; return $false }
        if ([bool](& $WaitSlice $ms)) { return $true }
    }
}
function Wait-TranscriptWorker([IAsyncResult]$Handle, [Diagnostics.Stopwatch]$Sw, [double]$BoundSec, [hashtable]$Cut = $null) {
    $wh = $Handle.AsyncWaitHandle
    $waitSb = { param([int]$Ms) $wh.WaitOne($Ms) }.GetNewClosure()
    $elapsedSb = { $Sw.Elapsed.TotalSeconds }.GetNewClosure()
    Wait-TranscriptAnswer $waitSb $elapsedSb { [DateTime]::UtcNow } $BoundSec $deadline $Cut
}
# r3 (r2 pass 5 A3): a kind read or a pin that the DEADLINE cut short is not a transcript refusal: it is this one token (no 'path=' prefix, so no refusal text can equal it), and
# each caller routes it to the deadline's own stop: the plan's fall-through (exit 3, every leg NOT_RUN DEADLINE), a run-time DEADLINE stop, or the supplementary DEADLINE_NEAR.
$TranscriptDeadline = 'DEADLINE'
function Get-TranscriptPathRefusal([string]$Path) {
    # r2 (r1 pass 3 A6): a run-time kind read (a probe's, the leg's, the supplementary leg's) is the same bounded worker, so a stalled -RunDir share never holds the chain past its
    # deadline nor spends the launch room unseen. A name whose kind did not answer is refused (fail closed): '' only for a name proven absent or a regular file.
    # r3 (r2 pass 5 A3): a read the deadline cut is $TranscriptDeadline, never the refusal kind=unanswered.
    $tk = Get-TranscriptRefusalsWithin ([string[]]@($Path)) 30.0
    if ($tk.state -ceq 'OK') { return [string](@($tk.lines) -join ', ') }
    if ($tk.state -ceq 'DEADLINE') { return $script:TranscriptDeadline }
    "path=$Path kind=unanswered (its kind did not answer within 30 s)"
}
# r3 (r2 pass 5 A2): the pin's worker. $G is its grant (as the kind worker's): it checks the deadline, its monotonic grant and the caller's stop flag BEFORE the mutating
# OPEN_ALWAYS (a worker started late never creates the file past its grant) and answers rc 4 then. r3 (r2 pass 5 A1): the pin is taken at the folder's FINAL path
# (VenueLegSpecPreflight.psm1 PinFinal), so a junctioned -RunDir is pinned too; the caller writes that pinned path.
$transcriptPinScript = {
    param([string]$P, [long]$NotAfterTicks, [hashtable]$G)
    # r9 (pass 14 A1): the deadline's cut says so (cause = 'deadline', read from the same clock reading that cut it), so a caller whose wall clock stepped back keeps DEADLINE
    # r11 (pass 18 A3): the cause goes into the synchronized grant in the same statement that saw it, before the worker returns, so a caller that gives up on a worker
    # paused before its async completion still reads the deadline's cut
    $late = ([DateTime]::UtcNow.Ticks -ge $NotAfterTicks); if ($late -and $null -ne $G) { $G.cut = 'deadline' }
    if ($late -or $G.stop -or (([Diagnostics.Stopwatch]::GetTimestamp() - [long]$G.t0) / [double][Diagnostics.Stopwatch]::Frequency) -ge [double]$G.bound) {
        return [pscustomobject]@{ rc = 4; reason = 'the grant ended before the pin'; pin = $null; path = $null; cause = $(if ($late) { 'deadline' } else { 'grant' }) }
    }
    $h = $null; $pp = $null; $e = $null
    # r4 (adversary r4 pass 6 A2): the native pin carries the grant itself (the monotonic end of $G's bound, and the deadline less its 2 s reserve, where the caller gives up),
    # so a folder lookup that answers after the caller gave up creates nothing (rc 4)
    $qpcEnd = [long]$G.t0 + [long]([double]$G.bound * [Diagnostics.Stopwatch]::Frequency)
    $rc = [VenueLegSpecNative]::PinFinalBy($P, [string[]]@(), $qpcEnd, ($NotAfterTicks - 2 * [TimeSpan]::TicksPerSecond), [ref]$h, [ref]$pp, [ref]$e)
    if ($rc -eq 4 -and $null -ne $G -and ([string]$e).EndsWith(' (deadline)', [StringComparison]::Ordinal)) { $G.cut = 'deadline' }   # (r11 pass 18 A3: before the return, as above)
    # (r9: the native answer names the UTC end it saw with ' (deadline)', VenueLegSpecPreflight.psm1 LateWhy)
    [pscustomobject]@{ rc = $rc; reason = [string]$e; pin = $h; path = $pp; cause = $(if ($rc -eq 4 -and ([string]$e).EndsWith(' (deadline)', [StringComparison]::Ordinal)) { 'deadline' } elseif ($rc -eq 4) { 'grant' } else { '' }) }
}
function Lock-TranscriptName([string]$Path) {
    # r2 (r1 pass 3 A2): the kind check and the open are two steps, so a name replaced by a link between them (a link to an operator file) was opened THROUGH the link and its
    # target truncated. The name is pinned first (VenueLegSpecPreflight.psm1 Lock-VenueChainOutputName, the gate log's pin: the name itself is opened, never followed, created when
    # absent, and held without delete sharing, so it cannot be deleted, renamed or replaced while the pin is held), and the transcript is opened and written only under it.
    # Returns @{ refusal = '' | 'path=<p> kind=<k>'; pin }. A link or a directory AT the name is refused; one on the way to it (a junctioned -RunDir) keeps the base behaviour
    # (no pin; the open follows it, as it always did). A name that cannot be pinned at all (a denied ACL) is refused: its open would fail the same way.
    # r2 pass 4 A5: the pin's native open runs on a bounded worker too (the same bound and answer rule as the kind read): a share that stalls on it never holds the chain past
    # its deadline; an unanswered pin is the typed refusal kind=unanswered (a pin that answers after the worker was abandoned is released by the process exit).
    # r2 pass 4 A1: a pin that is not PINNED is classified by the NAME's own kind (the bounded kind read), never by matching its message text, which quotes the caller's path.
    # r2 pass 4 A9: a name that is still a regular file (or absent) after a pin that failed (another handle that shares no read) or met a link on the way (a junctioned
    # -RunDir) keeps the base behaviour: no pin, and the open or write itself decides.
    # r3 (r2 pass 5 A1): that base behaviour was the hole: the unpinned name was opened BY NAME later and followed a leaf replaced by a link meanwhile. The pin is taken at the
    # folder's FINAL path now (PinFinal), so a junctioned -RunDir is pinned and runs as before, and the caller opens and writes the returned `path` (the pinned one). A name
    # that still cannot be pinned (another handle that shares no read, a denied ACL) is refused, kind=unpinned (fail closed), never admitted unpinned.
    # r3 (r2 pass 5 A2, A3): the wait is sliced (Wait-TranscriptWorker), the worker checks its own grant before the OPEN_ALWAYS, and a pin the deadline cut is
    # $TranscriptDeadline (the caller's deadline stop), never kind=unanswered. Returns @{ refusal = '' | $TranscriptDeadline | 'path=<p> kind=<k> ...'; pin; path }.
    if (-not [System.Runtime.InteropServices.RuntimeInformation]::IsOSPlatform([System.Runtime.InteropServices.OSPlatform]::Windows)) { return @{ refusal = ''; pin = $null; path = $Path } }
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0
    if ($bound -le 0) { return @{ refusal = $script:TranscriptDeadline; pin = $null; path = $Path } }
    $g = [hashtable]::Synchronized(@{ t0 = [long]0; bound = [double]0; stop = $false; cut = '' })   # (r11 pass 18 A3: cut = the worker's own cause)
    $ps = [powershell]::Create()
    [void]$ps.AddScript($script:transcriptPinScript.ToString()).AddArgument($Path).AddArgument([long]$deadline.Ticks).AddArgument($g)
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0   # (pass 4 A6: taken again after the runspace is made, immediately before it starts)
    if ($bound -le 0) { $ps.Dispose(); return @{ refusal = $script:TranscriptDeadline; pin = $null; path = $Path } }
    $g.bound = $bound; $g.t0 = [Diagnostics.Stopwatch]::GetTimestamp()
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $h = $ps.BeginInvoke()
    $wc = @{ deadline = $false }   # r9 (pass 11 A6 / pass 14 A1 sibling :507): the wait's own deadline cut is kept
    $answered = Wait-TranscriptWorker $h $sw $bound $wc
    $state = Get-TranscriptCutStateNow $wc.deadline $bound 30.0 $answered $sw.Elapsed.TotalSeconds
    # r10 (pass 16 A1, sibling :531): a pin worker that completed while this caller was descheduled past the wait's last slice is read below (its rc 4 cause=deadline kept,
    # a late pin released and refused as late), never abandoned unread with its handle open
    if (-not $answered -and -not $h.IsCompleted) {
        $g.stop = $true; & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }; [void]$ps.BeginStop($null, $null)
        # r11 (pass 18 A3, sibling :537/:541): a pin worker still running here keeps the deadline's cut it already wrote into $g
        $state = Get-TranscriptAbandonedState ([string]$g.cut) $state
        return @{ refusal = $(if ($state -ceq 'DEADLINE') { $script:TranscriptDeadline } else { "path=$Path kind=unanswered (its pin did not answer within 30 s)" }); pin = $null; path = $Path }
    }
    $r = try { @($ps.EndInvoke($h))[0] } catch { [pscustomobject]@{ rc = 3; reason = $_.Exception.Message; pin = $null; path = $null } } finally { $ps.Dispose() }
    if ($state -cne 'OK' -or $r.rc -eq 4) {
        if ($r.pin) { $r.pin.Dispose() }
        # r9 (pass 14 A1, siblings :511/:513): the worker's own deadline cut (rc 4, cause 'deadline') is kept; it is never re-judged by a wall clock that stepped back
        $cut = ($state -ceq 'DEADLINE' -or [string]$r.cause -ceq 'deadline' -or [string]$g.cut -ceq 'deadline' -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0)
        return @{ refusal = $(if ($cut) { $script:TranscriptDeadline } else { "path=$Path kind=unanswered (its pin answered after the 30 s cap)" }); pin = $null; path = $Path }
    }
    if ($r.rc -eq 0 -and $r.pin -and $r.path) { return @{ refusal = ''; pin = $r.pin; path = [string]$r.path } }
    if ($r.pin) { $r.pin.Dispose() }
    # (r2 pass 4 A1: classified by the NAME's own kind, never by the pin's message text; a deadline-cut read is the deadline's)
    $kind = Get-TranscriptPathRefusal $Path
    if ($kind) { return @{ refusal = $kind; pin = $null; path = $Path } }
    @{ refusal = "path=$Path kind=unpinned (it could not be pinned: $($r.reason -replace '\s+', ' '); a write by name could follow a link made later)"; pin = $null; path = $Path }
}
$transcriptRefusal = ''; $chainLogRefused = $false; $script:transcriptRefusalSeen = $false; $script:suppEvidenceSeen = $false
if (-not $planDeadlineHit) {
    # r2 (r1 pass 3 A3): this runs BEFORE the identity census below, which walks a directory at a transcript name: an unlistable one (or one holding a spec) ended the run in a
    # LEG_SPEC_IS_CHAIN_OUTPUT usage refusal with no CHAIN_RESULT. With a refusal decided here, a census that cannot clear the outputs only keeps the chain log off.
    $chainLogFs = Resolve-ChainOutputFsPath '-ChainLog' $ChainLog
    $suppNames = ($Venue -ceq 'bachelor' -and -not [bool]$NoSupplementary)
    # (r1 adversary A1: gate.log, which every probe appends to by name, is the same class: a directory there is refused here too. A name that turns non-file later keeps the
    # r10 pin rule: the probe runs with no gate log.)
    $tNames = @('gate.log') + @(foreach ($pe in $plan) {
        "quiet-$($pe.name)-pre-claim.out.txt"; "quiet-$($pe.name)-under-claim.out.txt"; "leg-$($pe.name).out.txt"
        if ($suppNames -and -not (Get-VenueSupplementarySpecSkip -SpecPath ([string]$pe.spec) -Backend ([string]$pe.backend) -SpecText ([string]$pe.specText))) {
            "quiet-$($pe.name)-um-suppl-held.out.txt"; "quiet-$($pe.name)-um-suppl-after-leg.out.txt"; "leg-$($pe.name)-ultra-magnus-supplementary.out.txt"
        }
    })
    # (the sibling -ChainLog: a directory there threw at CHAIN_START's own append, before any CHAIN_RESULT. It is the same refusal, a link included (r1 adversary A2: the
    # header's rule, absent or a regular file), and the log is then never written: the lines and CHAIN_RESULT go to stdout.)
    $tPaths = @($tNames | ForEach-Object { Join-Path $RunDir $_ }) + @($chainLogFs)
    $tk = Get-TranscriptRefusalsWithin $tPaths 30.0
    # (r1 pass 2 A4, r2 pass 3 A5: no answer, or one that came at or after -DeadlineUtc, is the deadline's, never a refusal: the fall-through, exit 3. The census below is then
    # skipped, so the chain log stays off and the deadline's LEG lines and CHAIN_RESULT go to stdout: a -ChainLog that is a directory never throws at CHAIN_START.)
    if ($tk.state -ceq 'DEADLINE') { $planDeadlineHit = $true; $tRefused = @() }
    elseif ($tk.state -cne 'OK') { $chainLogRefused = $true; $tRefused = @("path=$RunDir kind=unreadable (the transcript names did not answer within 30 s)") }
    else { $tRefused = @($tk.lines) }
    # (r1 pass 2 A7: the -ChainLog line is matched whole, never by prefix: a -RunDir spelled '<log> kind=x' named another path)
    $clLines = @('directory', 'link', 'device', 'unreadable' | ForEach-Object { "path=$chainLogFs kind=$_" })
    if (@($tRefused | Where-Object { $clLines -ccontains $_ }).Count -gt 0) { $chainLogRefused = $true }
    $transcriptRefusal = @($tRefused) -join ', '
}

$chainLogSafe = $false
if (-not $planDeadlineHit) {
    $script:censusUnderRefusal = [bool]$transcriptRefusal
    try {
    $guardSpecs =[System.Collections.Generic.List[string]]::new()
    $guardSeen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($pe in $plan) { if ($guardSeen.Add([string]$pe.spec)) { $guardSpecs.Add([string]$pe.spec) } }
    # ($chainLogFs: resolved by the transcript kind preflight above, which runs first since r2)
    # (r1 adversary pass 3 A5: the ticket folders are this invocation's outputs only in ticket mode; -NoTicket never touches them, as on base)
    $claimFiles = @((Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir))
    $ticketDirs = @($(if (-not [bool]$NoTicket) { Get-VenueTicketDir -Venue $Venue -ClaimDir $ClaimDir }))
    # r2 adversary A3: ultra-magnus's claim file is an output only when a planned leg can be offered there (its planned text has the supplementary block for its backend), and its
    # ticket folder never is (the supplementary path only READS ultra-magnus tickets; its claim request takes no ticket)
    $suppPossible = ($Venue -ceq 'bachelor' -and -not [bool]$NoSupplementary -and @($plan | Where-Object { -not (Get-VenueSupplementarySpecSkip -SpecPath ([string]$_.spec) -Backend ([string]$_.backend) -SpecText ([string]$_.specText)) }).Count -gt 0)
    if ($suppPossible) { $claimFiles += Get-VenueClaimPath -Venue 'ultra-magnus' -ClaimDir $ClaimDir }
    # r1 adversary pass 3 A8: -SheetCopyDir is an output too: the look leg copies its contact sheet there with -Force as sheet-<legId>-<venue>-<backend>-<flavor>.png
    # r2 adversary pass 2 A1: each folder has its OWN names (a pattern never applies to another folder), and <RunDir>\chain.log is no output unless it IS -ChainLog (in -OutputFiles)
    # r2 adversary pass 2 A2: the sheet folder's names are the look sheet AND the visual strip (strip-<legId>-...png) of THIS plan's legs; a directory at such a name counts with
    # everything under it (the copy writes inside it)
    $topDirs = @($RunDir); $topPatterns = @('^(gate\.log|quiet-.+\.out\.txt|leg-.+\.out\.txt)\z')
    # r10 (adversary pass 13 A3): with no -SheetCopyDir the leg STILL copies its visual strip, with -Force, into <its receipt root>\..\sheets (Invoke-VenueLeg.ps1 $stripDir;
    # the chain passes no -ReceiptRoot, so the leg's default under its main checkout), a folder the census never listed. That folder (VenueLegSpecPreflight.psm1
    # Get-VenueLegDefaultStripDir, the leg's own rule) is listed now, for the strip names only: no look sheet is copied without -SheetCopyDir.
    # r13 (adversary r12 A1): the leg reads a -SheetCopyDir that is only white space (U+00A0 included) as ABSENT ([string]::IsNullOrWhiteSpace) and copies its strip into the
    # default folder, while a truthiness test here read it as a supplied folder and left that default folder out of the census. Such a value is refused (fail closed).
    if ($SheetCopyDir -and [string]::IsNullOrWhiteSpace($SheetCopyDir)) { Stop-Usage "SHEET_COPY_DIR_BLANK -SheetCopyDir is only white space, which the leg reads as no folder (it copies its strip into its default folder instead); give a folder or omit the parameter; no probe or claim is taken" }
    $stripOnly = -not $SheetCopyDir
    $defaultStripDir = $(if ($stripOnly) { Get-VenueLegDefaultStripDir -LegScript $LegScript } else { '' })
    # r13 (adversary r12 A2): '' is UNKNOWN, not "no folder": the helper returns it for a root the leg refuses AND for one it could not inspect (a venues.json held open, any
    # exception), and the leg may still certify the root and copy its strip. A folder the census cannot list is refused (fail closed), as an unresolvable -SheetCopyDir is.
    if ($stripOnly -and -not $defaultStripDir) { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT the leg's default strip folder (<its receipt root>\..\sheets) cannot be derived now, so a spec linked under one of its strip names cannot be ruled out; give -SheetCopyDir or retry; no probe or claim is taken" }
    if ($SheetCopyDir -or $defaultStripDir) {
        $sheetFs = $(if ($SheetCopyDir) { Resolve-ChainOutputFsPath '-SheetCopyDir' $SheetCopyDir } else { $defaultStripDir })
        # r7 (adversary pass 10 A3): Invoke-VenueLeg names the sheet and the strip by the spec's OWN legId ("$($spec.legId)"), which the plan name may have replaced (a legId the
        # chain's name rule refuses, such as _fx, plans under the file name), so both ids are this plan's outputs. A legId that is not one plain leaf (a separator, a drive colon,
        # '.' or '..') puts the copy outside this folder's listing, where no census can see it: that plan is refused.
        $specLegIds = @($plan | ForEach-Object { $j = try { ([string]$_.specText) | ConvertFrom-Json } catch { $null }; if ($null -ne $j) { "$($j.legId)" } })
        $badLeaf = @($specLegIds | Where-Object { $_ -match '[\\/:]' -or $_ -ceq '.' -or $_ -ceq '..' }) | Select-Object -First 1
        if ($null -ne $badLeaf) { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT the leg spec's legId '$badLeaf' is not one plain file name, so its sheet or strip copy (sheet-<legId>-...png, strip-<legId>-...png) lands outside '$sheetFs' and cannot be told apart from a judged spec ($(@($plan | ForEach-Object { [IO.Path]::GetFileName([string]$_.spec) } | Sort-Object -Unique) -join ', ')); no probe or claim is taken" }
        # r6 (adversary pass 8 A4): `<legId>-.+` let a LONGER id that starts with a planned one (m16-...-s1-teampart-t20 for m16-...-s1) match, refusing a plan whose sheets
        # never take that name. The leaf is now the leg's exact layout: sheet-<legId>-<venue>-<backend>-<flavor>.png and strip-<legId>-[pre-<n>-]<venue>-<backend>-<commit8>-<stamp>.png
        # (Invoke-VenueLeg.ps1), the venue being this chain's (or ultra-magnus when a supplementary leg is possible).
        # r8 (adversary pass 12 A1): the backend was `[^-]+`, so a -Backend cpu run refused a spec linked from sheet-<legId>-<venue>-cuda-...png, a name its leg never writes. Each plan
        # entry's ids (the plan's and the spec's own legId) now pair with THAT entry's backend as the leg resolves it (Invoke-VenueLeg.ps1: a blank -Backend is the spec's first listed
        # backend). An entry whose backend cannot be read keeps `[^-]+` (fail closed: a refusal, never a missed output).
        $venueAlt = (@($Venue) + $(if ($suppPossible) { @('ultra-magnus') } else { @() }) | ForEach-Object { [regex]::Escape([string]$_) }) -join '|'
        $legAlts = @($plan | ForEach-Object {
            $j = try { ([string]$_.specText) | ConvertFrom-Json } catch { $null }
            $ids = @(@([string]$_.legId) + $(if ($null -ne $j) { @("$($j.legId)") } else { @() }) | Where-Object { $_ } | ForEach-Object { [regex]::Escape($_) } | Sort-Object -Unique)
            $be = $(if (-not [string]::IsNullOrWhiteSpace([string]$_.backend)) { [string]$_.backend } elseif ($null -ne $j) { [string]@($j.backends)[0] } else { '' })
            if ($ids.Count -gt 0) { [pscustomobject]@{ ids = ($ids -join '|'); be = $(if ([string]::IsNullOrWhiteSpace($be)) { '[^-]+' } else { [regex]::Escape($be) }) } }
        })
        $sheetAlt = @($legAlts | ForEach-Object { '(?:' + $_.ids + ')-(?:' + $venueAlt + ')-' + $_.be }) -join '|'
        $stripAlt = @($legAlts | ForEach-Object { '(?:' + $_.ids + ')-(?:pre-\d+-)?(?:' + $venueAlt + ')-' + $_.be }) -join '|'
        if ($legAlts.Count -gt 0) {
            $topDirs += $sheetFs
            $topPatterns += $(if ($stripOnly) { '^strip-(?:' + $stripAlt + ')-[0-9a-f]{8}-\d{14}\.png\z' } else { '^(?:sheet-(?:' + $sheetAlt + ')-.+|strip-(?:' + $stripAlt + ')-[0-9a-f]{8}-\d{14})\.png\z' })
        }
    }
    $gBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0
    $og = Get-VenueChainOutputRefusal -SpecPaths @($guardSpecs) -OutputFiles (@($chainLogFs) + $claimFiles) -OutputTopDirs $topDirs `
        -OutputTopPatterns $topPatterns -OutputDeepDirs (@((Join-Path $RunDir 'quiet')) + $ticketDirs) -BoundSec $gBound -NotAfterUtc $deadline `
        -JudgedKeys @($plan | ForEach-Object { [string]$_.specIdentity }) -JudgedPaths @($plan | ForEach-Object { [string]$_.spec })   # r4 pass 7 A4: compared in the pass
    if ($og.state -cne 'OK' -and $transcriptRefusal) {
        # r2 (r1 pass 3 A3): a transcript refusal is already decided, so nothing is written in -RunDir: the census that cannot clear the outputs (a transcript directory it cannot
        # list, a spec inside one, its bound run out) keeps the chain log OFF, and the typed TRANSCRIPT_PATH_REFUSED stop, its LEG lines and CHAIN_RESULT go to stdout
        # r7 (hosted CI on c799638d, test_r1_adv_a3): a census that REFUSED found a leg spec AT a chain output (a probe transcript linked to the spec): the line keeps that code,
        # LEG_SPEC_IS_CHAIN_OUTPUT, as the census' own usage refusal prints it, so the operator sees which spec it was while the typed transcript stop stands
        $ogCode = $(if ($og.state -ceq 'REFUSED') { 'LEG_SPEC_IS_CHAIN_OUTPUT ' } else { '' })
        Write-ChainDiag "$($ogCode)the output census did not clear ($($og.state): $($og.reason -replace '\s+', ' ')): the TRANSCRIPT_PATH_REFUSED record goes to stdout only"
    } elseif ($og.state -ceq 'TIMEOUT') {
        # the deadline's: the fall-through (exit 3), -ChainLog untouched. r9 (pass 14 A1 class): a census the -NotAfterUtc end cut says so (deadlineCut) and stays the deadline's
        if ($gBound -lt 30.0 -or [bool]$og.deadlineCut -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0) { $planDeadlineHit = $true }
        else { Stop-Usage "SPEC_READ_TIMEOUT the leg specs cannot be told apart from the chain's outputs: $($og.reason); no probe or claim is taken" }
    } elseif ($og.state -cne 'OK') { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT $($og.reason); no probe or claim is taken on it" }
    else {
        # (r2 adversary pass 2 A4: the identities the census saw AND the identities whose bytes were judged, so a spec renamed aside and back is protected either way)
        $chainSpecKeys = [string[]]@(@($og.specKeys) + @($plan | ForEach-Object { [string]$_.specIdentity }) | Where-Object { $_ } | Sort-Object -Unique)
        $chainLogSafe = -not $chainLogRefused   # (a -ChainLog the kind preflight refused is never written: the lines and CHAIN_RESULT go to stdout)
        if ($chainLogSafe) {
            # r2 (r1 pass 3 A2 sibling): every chain log line is an append BY NAME, so a -ChainLog replaced by a link to another file after the preflight was appended through.
            # The name is pinned for the whole run (Lock-TranscriptName; released at process exit). A link or directory found here is the same typed refusal, stdout only.
            $script:chainLogPin = Lock-TranscriptName $chainLogFs
            # r3 (r2 pass 5 A3): a pin the deadline cut is the deadline's fall-through (exit 3, every leg NOT_RUN DEADLINE, stdout only), never a transcript refusal
            if ($script:chainLogPin.refusal -ceq $TranscriptDeadline) { $chainLogSafe = $false; $planDeadlineHit = $true }
            elseif ($script:chainLogPin.refusal) { $chainLogSafe = $false; $transcriptRefusal = @(@($transcriptRefusal) + @($script:chainLogPin.refusal) | Where-Object { $_ }) -join ', ' }
            else { $chainLogFs = $script:chainLogPin.path }   # r3 (r2 pass 5 A1): every append goes to the PINNED path (the folder's final path), never through a link on the way
        }
    }
    } catch [System.OperationCanceledException] {
        $chainLogSafe = $false
        Write-ChainDiag "the output census refused ($($_.Exception.Message -replace '\s+', ' ')): the TRANSCRIPT_PATH_REFUSED record goes to stdout only"
    } catch {
        # r10 (adversary pass 16 A4): with a transcript refusal already decided, a census input that THROWS (a -ClaimDir on a PowerShell drive that does not exist, any
        # lookup error) ended the run with no typed stop and no CHAIN_RESULT. It is the census not clearing the outputs: the chain log stays OFF and the decided
        # TRANSCRIPT_PATH_REFUSED stop, its LEG lines and CHAIN_RESULT go to stdout. With no refusal decided, the error ends the run as before.
        if (-not $transcriptRefusal) { throw }
        $chainLogSafe = $false
        Write-ChainDiag "the output census could not run ($($_.Exception.Message -replace '\s+', ' ')): the TRANSCRIPT_PATH_REFUSED record goes to stdout only"
    } finally { $script:censusUnderRefusal = $false }
}

function Get-LegSpecRefusalLine([string[]]$StdoutLines, [object]$Leg) {
    # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: the leg child's own typed refusal of a spec that is not the planned bytes (Invoke-VenueLeg prints these anchored whole-line STDOUT records
    # before anything is generated or submitted), naming THIS leg's planned hash; '' when there is none. A line that merely quotes a token is not one (the #892 r7 A1 rule).
    foreach ($l in @($StdoutLines)) {
        if ($l -cmatch '^DVE_LEG_SPEC_REFUSED planned_sha256=(?<p>[0-9a-f]{64}) read_sha256=(?<r>[0-9a-f]{64})$' -and $Matches['p'] -ceq [string]$Leg.specSha256) { return "DVE_CHAIN_SPEC_CHANGED leg=$($Leg.name) planned_sha256=$($Matches['p']) read_sha256=$($Matches['r'])" }
        if ($l -cmatch '^DVE_LEG_SPEC_UNREADABLE planned_sha256=(?<p>[0-9a-f]{64})$' -and $Matches['p'] -ceq [string]$Leg.specSha256) { return "DVE_CHAIN_SPEC_UNREADABLE leg=$($Leg.name) planned_sha256=$($Matches['p'])" }
    }
    ''
}

$results = [System.Collections.Generic.List[object]]::new()
$exitCode = 0
$stopReason = $null
# VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1: the running count of consecutive RAN legs that were VENUE_UNHEALTHY with the SAME DVE_DETAIL KEY (and the receipts that formed it).
# These details are owner-only (a retry cannot clear them): the first occurrence stops the chain whatever -UnhealthyStreakStop is, 0 included (0 only switches off the count rule).
# test_venue_chain_runner.py reads the tokens the emitters print and asserts each is in this list.
$ownerOnlyDetails = @('SCREENSAVER_SECURE_OWNER_ONLY', 'SESSION_LOCKED', 'SESSION_LOCKED_OWNER_ONLY')
$streakKey = $null
$streakRaw = $null
$streakIds = [System.Collections.Generic.List[string]]::new()
$streakStop = $null

function Get-UnhealthyDetailKey([string]$Detail) {
    # VENUE-CHAIN-STREAK-DETAIL-NORMALISE-1: the stable identity of a VENUE_UNHEALTHY fault. A detail that opens with a reason token (KEEPALIVE_FAILED,
    # SCREENSAVER_SECURE_OWNER_ONLY, ...) is that token. Free text ('leg not submitted: freeDiskGiB 42.4 < 50') is compared with every number (signed,
    # decimal, exponent) replaced by '#', so a measurement that moves between legs does not hide a deterministic fault.
    if ($Detail -cmatch '^([A-Z][A-Z0-9_]{2,})(?=$|[\s:;,.])') { return $Matches[1] }
    ([regex]::Replace($Detail, '[+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?', '#')).Trim()
}

$script:ClaimLaunchMarginSec = 5.0   # r6 pass 10 A2: the least claim life a launch may start on (the check and the start are two steps: a process census, a descheduled parent)
function Get-ChainClaimLoss([object]$Claim, [string]$OnVenue, [scriptblock]$Clock = $null, [double]$MinLeftSec = 0) {
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r6 (r5 pass 9 A1): the bounded kind reads and name pins this card added run UNDER a claim, and the chain renews no claim, so a short
    # -ClaimTtlSec (or a slow share) could let the claim expire while they ran, and a second chain could then break it and take the venue. Immediately before a child is
    # launched under a claim (the under-claim probe, the leg, the supplementary probe and the supplementary leg) the claim is checked again. '' when it is still THIS claim:
    # before its own expiry, and the claim file LIVE and holding its nonce. Otherwise the reason it was lost (fail closed: a file that cannot be read is no proof of holding).
    $e = $Claim.expiresUtc
    $exp = $null
    if ($e -is [DateTime]) { $exp = $e.ToUniversalTime() }
    else { $o = [DateTimeOffset]::MinValue; if ([DateTimeOffset]::TryParse([string]$e, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$o)) { $exp = $o.UtcDateTime } }
    if ($null -eq $exp) { return "reason=expiry-unreadable nonce=$($Claim.nonce)" }
    # -Clock: the offline sweep's fake clock only (read before AND after the claim read, as the real clock is); production passes none
    $clockNow = { if ($null -eq $Clock) { [DateTime]::UtcNow } else { ([DateTime](& $Clock)).ToUniversalTime() } }
    # r6 pass 10 A2: the claim must still have the launch margin left (plus -MinLeftSec, the child's own bound, for a bounded child that must finish under the claim)
    $need = [double]$MinLeftSec + $script:ClaimLaunchMarginSec
    $timeLoss = {
        param([DateTime]$At)
        if ($At -ge $exp) { return "reason=expired expiresUtc=$($Claim.expiresUtc) nonce=$($Claim.nonce)" }
        $left = ($exp - $At).TotalSeconds
        if ($left -lt $need) { return "reason=expiring leftSec=$([Math]::Round($left, 3)) needSec=$need expiresUtc=$($Claim.expiresUtc) nonce=$($Claim.nonce)" }
        ''
    }
    $now = & $clockNow
    $why = & $timeLoss $now
    if ($why) { return $why }
    $seen = $null
    try { $seen = Get-VenueClaim -Venue $OnVenue -ClaimDir $ClaimDir -NowUtc $now } catch { return "reason=unreadable error=$($_.Exception.Message -replace '\s+', '_') nonce=$($Claim.nonce)" }
    $holder = $(if ($seen.claim) { [string]$seen.claim.nonce } else { '' })
    # r6 pass 10 A3: only a WHOLE claim proves holding: LIVE with no reason. A record in its being-written grace is LIVE with reason=being-written and may carry no schema,
    # venue, pid or expiry, so a matching nonce in it is no proof (fail closed)
    if ($seen.state -cne 'LIVE' -or $null -ne $seen.reason -or $holder -cne [string]$Claim.nonce) {
        return "reason=not-ours state=$($seen.state)$(if ($seen.reason) { "/$($seen.reason)" }) nonce=$($Claim.nonce) holderNonce=$(if ($holder) { $holder } else { 'none' })"
    }
    # r6 pass 11 A3: the file may carry a SHORTER expiry than the one this chain cached at the grant (Update-VenueClaim rewrites only expiresUtc under the same nonce), so the
    # check after the read judges the earlier of the two. An expiry in the file that does not read is no proof of holding (fail closed).
    $fe = $seen.claim.expiresUtc
    $fileExp = $null
    if ($fe -is [DateTime]) { $fileExp = $(if ($fe.Kind -eq [DateTimeKind]::Unspecified) { [DateTime]::SpecifyKind($fe, [DateTimeKind]::Utc) } else { $fe.ToUniversalTime() }) }
    else { $o2 = [DateTimeOffset]::MinValue; if ([DateTimeOffset]::TryParse([string]$fe, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::AssumeUniversal, [ref]$o2)) { $fileExp = $o2.UtcDateTime } }
    if ($null -eq $fileExp) { return "reason=expiry-unreadable source=claim-file nonce=$($Claim.nonce)" }
    if ($fileExp -lt $exp) { $exp = $fileExp }
    # r6 pass 10 A1: the claim read may block, so the clock is read again AFTER it: a read that returned past the expiry (or inside the margin) is a loss, never a success
    # judged on the instant before the read
    $why = & $timeLoss (& $clockNow)
    if ($why) { return $why }
    ''
}

function Invoke-QuietProbe([string]$Name, [string]$Phase, [int]$MaxWaitSec, [string]$ProbeVenue = '', [int]$AdmissionWaitSec = 0, [object]$UnderClaim = $null) {
    # One Wait-VenueQuiet run. verdict: QUIET | COOLDOWN_UNMET | GATE_BUSY | GATE_UNREADABLE | HOST_MISMATCH | USAGE | VENUE_QUIET_UNKNOWN (not measured).
    # -ProbeVenue / -AdmissionWaitSec are used only by the supplementary (ultra-magnus) probe; the chain's own probes pass neither.
    # r6 (r5 pass 9 A1): -UnderClaim is the claim a probe runs under (the under-claim and supplementary probes): it is checked after the transcript checks and pins, right
    # before the launch, and a claim no longer held is verdict CLAIM_LOST (reason=...), with no probe launched.
    $pv = $(if ($ProbeVenue) { $ProbeVenue } else { $Venue })
    $ProbeAdmissionWaitSec = $(if ($AdmissionWaitSec -gt 0) { $AdmissionWaitSec } else { $ProbeAdmissionWaitSec })   # a LOCAL shadow: the script's own value is untouched
    $out = Join-Path $RunDir "quiet-$Name-$Phase.out.txt"
    # VENUE-CHAIN-PROBE-SCRIPT-MISSING-NAMED-1: the probe script vanished after the start-up check (a worktree removed under a live chain): name it, do not launch.
    # LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: typed VENUE_DRIVER_SCRIPT_MISSING (reason path=<script>), never VENUE_QUIET_UNKNOWN: the chain stops on it.
    $missing = Get-VenueDriverScriptMissing -Path @($QuietScript)
    if ($missing) {
        return [pscustomobject]@{ verdict = 'VENUE_DRIVER_SCRIPT_MISSING'; code = 'none'; mean = $null; reason = "path=$QuietScript"; waitedSec = $null; out = $out }
    }
    $qArgs = @('-NoProfile', '-NonInteractive', '-File', $QuietScript, '-Venue', $pv, '-WorkDir', (Join-Path $RunDir 'quiet'), '-GateLog', (Join-Path $RunDir 'gate.log'),
        '-ThresholdPercent', [string]$ThresholdPercent, '-MaxWaitSec', [string]$MaxWaitSec, '-RecheckSec', [string]$RecheckSec, '-MaxAdmissionWaitSec', [string]$ProbeAdmissionWaitSec)
    # r2 adversary A1: the probe's output is captured here and written through the identity-checked writer, never redirected by name into a file that may by now be a spec's link
    # r6 (Grok G4 A10, base parity): the base's `*> $out` opened (and truncated) the transcript BEFORE the child started, so a name that cannot be opened (a directory squatting on
    # it, a denied ACL) stopped the chain before any probe ran. The transcript is opened the same way here, through the identity check, before the child: a failure throws now.
    # r6 (adversary pass 8 A1): and the handle is HELD across the probe and the transcript written through it, as the base's redirect held it, so a reader that opens the file
    # during the probe cannot fail a second open; a write that still fails is reported on stderr and never replaces the observed verdict.
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1: a name that is no longer absent or a regular file (a directory or link made after the preflight), or that cannot be opened (a denied
    # ACL), is the typed TRANSCRIPT_PATH_REFUSED, before the child; it threw here, so the chain ended with no verdict and no CHAIN_RESULT. (r1 adversary A4: the kind is judged
    # BEFORE the open too: the open follows a link, so a link made after the preflight truncated its target and the probe ran.)
    # r2 (r1 pass 3 A2): and the name is PINNED (Lock-TranscriptName) between that check and the open, and held across the probe, so a link put at the name after the check
    # is never opened through (its target is never truncated); a link or directory found by the pin is the same typed refusal. (r1 pass 3 A6: the kind read is bounded.)
    # r3 (r2 pass 5 A1): the transcript is opened at the PINNED path (the folder's final path), never by the spelled name through a link on the way. r3 (r2 pass 5 A3): a kind
    # read or pin the deadline cut is the verdict DEADLINE (the caller's deadline stop; the supplementary caller's DEADLINE_NEAR), never TRANSCRIPT_PATH_REFUSED.
    $why = Get-TranscriptPathRefusal $out
    $tPin = $null
    if (-not $why) { $tPin = Lock-TranscriptName $out; $why = $tPin.refusal }
    $tx = $(if ($why) { $null } else { Open-VenueChainOutput -Path $(if ($tPin -and $tPin.path) { [string]$tPin.path } else { $out }) -SpecKeys $script:chainSpecKeys })
    if ($tx -and $tx.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT $($tx.reason): the output was not written" }
    elseif (-not $tx -or $tx.state -cne 'OPEN') {
        if ($tPin -and $tPin.pin) { $tPin.pin.Dispose() }
        if (-not $why) { $why = Get-TranscriptPathRefusal $out }
        if ($why -ceq $script:TranscriptDeadline) { return [pscustomobject]@{ verdict = 'DEADLINE'; code = 'none'; mean = $null; waitedSec = $null; out = $out; reason = 'deadline-at-probe' } }
        $script:transcriptRefusalSeen = $true   # r2 pass 4 A3
        return [pscustomobject]@{ verdict = 'TRANSCRIPT_PATH_REFUSED'; code = 'none'; mean = $null; waitedSec = $null; out = $out
            reason = $(if ($why) { $why } else { "path=$out kind=unopenable error=$($tx.reason -replace '\s+', '_')" }) }
    }
    # r10 (adversary pass 13 A2): the probe appends to -GateLog BY NAME (Wait-VenueQuiet.ps1 Write-Gate), so a gate.log replaced by a link to a judged spec after the census took
    # that append into the spec. The name is pinned across the probe (VenueLegSpecPreflight.psm1 Lock-VenueChainOutputName: created when absent, identity-checked against the
    # judged specs, held without delete sharing, so it cannot be deleted, renamed or replaced while the probe runs). A name that is a spec, a link or a directory, or that cannot
    # be pinned, is not handed to the probe: it runs with no gate log (its verdict is on stdout), and the reason goes to stderr.
    $gateLog = Join-Path $RunDir 'gate.log'
    $gatePin = Lock-VenueChainOutputName -Path $gateLog -SpecKeys $script:chainSpecKeys
    if ($gatePin.state -ceq 'REFUSED' -or $gatePin.state -ceq 'FAILED') {
        Write-ChainDiag "$(if ($gatePin.state -ceq 'REFUSED') { 'LEG_SPEC_IS_CHAIN_OUTPUT ' })gate log not handed to the probe ${Name}: $($gatePin.reason -replace '\s+', ' ')"
        $gi = [Array]::IndexOf($qArgs, '-GateLog'); $qArgs = @($qArgs[0..($gi - 1)] + $qArgs[($gi + 2)..($qArgs.Count - 1)])
    }
    # r6 (r5 pass 9 A1): the same checks and pins may have outlived the claim this probe runs under: it is read again here, and a probe is never launched under a lost claim
    $claimLoss = $(if ($null -ne $UnderClaim) { Get-ChainClaimLoss $UnderClaim $pv } else { '' })
    if ($claimLoss) {
        if ($gatePin.pin) { $gatePin.pin.Dispose() }
        if ($tx -and $tx.stream) { $tx.stream.Dispose() }
        if ($tPin -and $tPin.pin) { $tPin.pin.Dispose() }
        return [pscustomobject]@{ verdict = 'CLAIM_LOST'; code = 'none'; mean = $null; waitedSec = $null; out = $out; reason = $claimLoss }
    }
    # r4 (adversary r4 pass 6 A8): the transcript checks and the gate pin above run synchronously, so a slow share could spend the launch room unseen and the probe started
    # past -DeadlineUtc. The deadline is read again after them, as the leg launch reads it after its pin: past it, nothing is launched and the verdict is DEADLINE
    # (deadline-at-probe; the supplementary caller's DEADLINE_NEAR). r6 pass 10 A1: it is read AFTER the claim check above too, since that claim read may block.
    if ([DateTime]::UtcNow -ge $deadline) {
        if ($gatePin.pin) { $gatePin.pin.Dispose() }
        if ($tx -and $tx.stream) { $tx.stream.Dispose() }
        if ($tPin -and $tPin.pin) { $tPin.pin.Dispose() }
        return [pscustomobject]@{ verdict = 'DEADLINE'; code = 'none'; mean = $null; waitedSec = $null; out = $out; reason = 'deadline-at-probe' }
    }
    try {
        $probeOut = @(& $pwshExe @qArgs 2>&1 | ForEach-Object { [string]$_ })
        $code = $LASTEXITCODE
        if ($tx.stream) {
            $tw = Write-VenueChainOpenOutput -Stream $tx.stream -Text (($probeOut | ForEach-Object { $_ + [Environment]::NewLine }) -join '')
            if ($tw.state -cne 'WRITTEN') { Write-ChainDiag "probe transcript write failed for ${Name}: $($tw.reason -replace '\s+', ' ')" }
        }
    } finally {
        if ($tx.stream) { try { $tx.stream.Dispose() } catch { Write-ChainDiag "probe transcript close failed for ${Name}: $($_.Exception.Message -replace '\s+', ' ')" } }
        if ($gatePin.pin) { $gatePin.pin.Dispose() }
        if ($tPin -and $tPin.pin) { $tPin.pin.Dispose() }
    }
    $lines = @($probeOut | ForEach-Object { $_ -split "`r?`n" })
    $v = $lines | Where-Object { $_ -match '^(QUIET|COOLDOWN_UNMET) mean=' } | Select-Object -Last 1
    $u = $lines | Where-Object { $_ -like 'VENUE_QUIET_UNKNOWN *' } | Select-Object -Last 1
    $ff = $lines | Where-Object { $_ -match '^FOREIGN_FLOOR ' } | Select-Object -Last 1   # BACHELOR-VENUE-FOREIGN-FLOOR-FAST-FAIL-1 r3: the early-exit marker survives into the leg class
    $mean = $null; $reason = $null
    $verdict = switch ($code) {
        0 { if ($v) { ($v -split ' ')[0] } else { $reason = 'exit0-without-verdict'; 'VENUE_QUIET_UNKNOWN' } }
        2 { 'USAGE' }
        3 { 'GATE_BUSY' }
        4 { 'GATE_UNREADABLE' }
        5 { 'HOST_MISMATCH' }
        6 { $reason = $(if ($u -and $u -match '\breason=(\S+)') { $Matches[1] } else { 'exit6' }); 'VENUE_QUIET_UNKNOWN' }
        default { if ($code -eq 64 -and (Get-VenueDriverScriptMissing -Path @($QuietScript))) { $reason = "path=$QuietScript"; 'VENUE_DRIVER_SCRIPT_MISSING' } else { $reason = "undocumented-exit-$code"; 'VENUE_QUIET_UNKNOWN' } }
    }
    if ($v -and $v -match '\bmean=([0-9.]+)%') { $mean = [double]$Matches[1] }
    $waited = $(if (($v, $u | Where-Object { $_ }) -join ' ' -match '\bwaitedSec=(\d+)') { [int]$Matches[1] } else { $null })
    [pscustomobject]@{ verdict = $verdict; code = $code; mean = $mean; reason = $reason; waitedSec = $waited; out = $out; foreignFloor = [bool]$ff; foreignFloorLine = [string]$ff }
}

function Format-Mean($m) { if ($null -eq $m) { 'UNKNOWN' } else { '{0:0.0}' -f $m } }

function Stop-DriverScriptMissing([object]$Leg, [string]$PathReason, [string]$Phase) {
    # LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: a script the chain launches is gone (its worktree was removed under it). One typed line, the leg
    # NOT_RUN, and the chain STOPS whatever -OnUnknown says (exit 6, like any leg that was not measured): re-probing cannot bring the script back.
    Add-Result $Leg 'NOT_RUN' @{ verdict = 'VENUE_DRIVER_SCRIPT_MISSING'; reason = $PathReason; phase = $Phase }
    L "VENUE_DRIVER_SCRIPT_MISSING $PathReason leg=$($Leg.name) phase=$Phase (the chain stops whatever -OnUnknown says)"
    L "LEG $($Leg.name) NOT_RUN VENUE_DRIVER_SCRIPT_MISSING $PathReason phase=$Phase"
    $script:stopReason = 'VENUE_DRIVER_SCRIPT_MISSING'
    $script:exitCode = 6
}

function Add-Result([object]$Leg, [string]$Status, [hashtable]$Extra) {
    $r = [ordered]@{ name = $Leg.name; spec = $Leg.spec; backend = $Leg.backend; status = $Status }
    foreach ($k in $Extra.Keys) { $r[$k] = $Extra[$k] }
    $results.Add([pscustomobject]$r)
}

# VENUE-CLAIM-FIFO-1: this chain's place in the line for the leg being run ($null while it has none). It is taken at the claim wait (after a quiet pre-probe), kept
# across a GATE_BUSY under the claim for one more probe, and removed when the leg starts or the leg is given up. A ticket must out-live a quiet probe (Wait-VenueQuiet
# blocks the heartbeat), so the probe phases widen its stale-after to the probe's real upper bound, derived from what the probe can take (-QuietMaxWaitSec plus
# um-run's waits plus -ProbeAdmissionWaitSec, which is passed to the probe); while merely polling for the claim it is 3 x -ClaimPollSec (10 s floor).
# $ticketKeeps counts the GATE_BUSY-under-claim cycles this ticket has been kept through (-TicketKeepMax allows that many; the next one drops it).
$ticket = $null
$ticketKeeps = 0
$ticketPollStaleSec = [Math]::Max(10, 3 * $ClaimPollSec)
$ticketProbeStaleSec = Get-VenueTicketProbeStaleSec -QuietMaxWaitSec $QuietMaxWaitSec -AdmissionWaitSec $ProbeAdmissionWaitSec -MarginSec $ticketPollStaleSec

function Close-LegTicket([string]$LegName, [string]$Event, [string]$Why) {
    if ($null -eq $script:ticket) { return }
    # r7 (r6 pass 11 A4): the ticket is forgotten BEFORE its delete, so a delete that throws (its DELETE denied) is never tried again by a later close: the final 'leg-given-up'
    # close retried it outside any catch and threw past an already decided typed stop and CHAIN_RESULT. A ticket left on disk is a dead holder's, reaped once it is stale.
    $t = $script:ticket; $k = $script:ticketKeeps
    $script:ticket = $null
    $script:ticketKeeps = 0
    $r = Remove-VenueTicket -Ticket $t
    L "$Event leg=$LegName ticket=$($t.name) result=$r reason=$Why keeps=$k/$TicketKeepMax"
}

# SUPPLEMENTARY LEGS (header item 6). Everything below is best-effort and OUTSIDE the chain's verdicts: its results go to $suppResults only (never $results, $exitCode, $stopReason or the
# streak), and Invoke-Supplementary never throws. The ultra-magnus probe waits at most $suppProbeAdmissionSec for admission (the Bachelor probes keep -ProbeAdmissionWaitSec), so the
# longest a supplementary offer can hold the chain is that probe plus -SupplementaryMaxSec; the leg's own Bachelor ticket is told so (phase 'supplementary') and is not lost meanwhile.
$suppVenue = 'ultra-magnus'
$suppEnabled = ($Venue -ceq 'bachelor') -and -not $NoSupplementary
$suppResults = [System.Collections.Generic.List[object]]::new()
$suppState = @{}               # leg name -> @{ done; nextUtc }: offered until a leg ran or a skip that cannot change (spec, build); a transient skip is not retried inside $suppRetrySec
$suppRetrySec = 300
$suppProbeAdmissionSec = 120
$suppProbeStaleSec = Get-VenueTicketProbeStaleSec -QuietMaxWaitSec 0 -AdmissionWaitSec $suppProbeAdmissionSec -MarginSec $ticketPollStaleSec
# A supplementary client killed at its timeout may have SUBMITTED a remote job that keeps running on ultra-magnus: that job, not the (released) claim, decides whether the venue is idle.
# $null, or @{ leg; jobIds; state } while the killed client's jobs are not all proven finished; every later offer must reconcile it first (header item 6).
$script:suppRemote = $null

function Add-SuppResult([object]$Leg, [string]$Trigger, [string]$Status, [hashtable]$Extra) {
    $script:suppEvidenceSeen = $true   # r10 (pass 17 A3): any supplementary result keeps the primary exit and CHAIN_RESULT if the chain log stops taking writes
    $r = [ordered]@{ name = $Leg.name; spec = $Leg.spec; backend = $Leg.backend; venue = $suppVenue; role = 'supplementary'; trigger = $Trigger; status = $Status }
    foreach ($k in $Extra.Keys) { $r[$k] = $Extra[$k] }
    $suppResults.Add([pscustomobject]$r)
}

function Format-RemoteJobIds($Ids) { $v = @($Ids | ForEach-Object { if ($_) { $_ } else { 'UNUSABLE' } }); if ($v.Count -gt 0) { $v -join ',' } else { 'UNKNOWN' } }

function Write-SuppSkip([object]$Leg, [string]$Trigger, [string]$Reason, [string]$Detail, [bool]$Final) {
    if ($Reason -ceq 'TRANSCRIPT_PATH_REFUSED') { $script:transcriptRefusalSeen = $true }   # r2 pass 4 A3: a chain log that fails from here on falls back to stdout, CHAIN_RESULT included
    # r10 (adversary pass 16 A3): so does a supplementary DEADLINE_NEAR skip (r3 made a supplementary transcript check the deadline cut one, where it was a TRANSCRIPT_PATH_REFUSED
    # skip): a chain log that stops taking writes after it never costs the primary exit or CHAIN_RESULT; the skip stays supplementary evidence
    # r10 (pass 17 A3): every skip reason, not only DEADLINE_NEAR (Add-SuppResult and Invoke-SupplementaryCore set it too)
    $script:suppEvidenceSeen = $true
    Add-SuppResult $Leg $Trigger 'SKIPPED' @{ reason = $Reason; detail = $Detail }
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r1 adversary A10): the offer's state is settled BEFORE the log line, and the line is best effort, so a -ChainLog that cannot be written
    # never adds a second (SUPPLEMENTARY_ERROR) row for the same offer nor escapes the wrapper
    $st = $suppState[$Leg.name]
    if ($Final) { $st.done = $true } else { $st.nextUtc = [DateTime]::UtcNow.AddSeconds($suppRetrySec) }
    $skipLine = "SUPPLEMENTARY_SKIPPED leg=$($Leg.name) trigger=$Trigger reason=$Reason venue=$suppVenue role=supplementary$(if ($Detail) { " detail=$Detail" })"
    try { L $skipLine } catch { Write-ChainDiag "$skipLine (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
}

function Invoke-SupplementaryCore([object]$Leg, [string]$Trigger) {
    # r10 (adversary pass 17 A3, siblings :1073 :1097 :1106): from the first supplementary offer on, a chain log that stops taking writes falls back to stdout (a supplementary
    # line that could not be logged left the sink enabled, and the final CHAIN_RESULT append then threw past the primary exit)
    $script:suppEvidenceSeen = $true
    $st = $suppState[$Leg.name]
    if ($null -eq $st) { $st = @{ done = $false; nextUtc = [DateTime]::MinValue }; $suppState[$Leg.name] = $st }
    if ($st.done) { return }
    if ($Trigger -ceq 'held' -and [DateTime]::UtcNow -lt $st.nextUtc) { return }
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A5, A1): eligibility is judged from the PLANNED bytes (the text this entry was planned and shape-checked from), never from a
    # second read whose bytes the child is not bound to; it reads no file, so it keeps its place in the order. After the stop and deadline checks, a bounded re-read (handed the
    # deadline itself) proves the path still holds the planned bytes: bytes swapped after planning are one typed final skip, before ultra-magnus is claimed or probed (the child
    # would refuse them anyway). A re-read the deadline cuts short is DEADLINE_NEAR and one that uses its 30 s is SPEC_READ_TIMEOUT (both retried); one that fails is SPEC_UNREADABLE.
    $why = Get-VenueSupplementarySpecSkip -SpecPath $Leg.spec -Backend $Leg.backend -SpecText ([string]$Leg.specText)
    if ($why) { Write-SuppSkip $Leg $Trigger $why '' $true; return }
    if ($null -ne $stopReason) { Write-SuppSkip $Leg $Trigger 'CHAIN_STOPPED' "stopReason=$stopReason" $true; return }
    $remainSec = [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
    if ($remainSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec" $false; return }
    $idle = Get-VenueSupplementaryIdle -Venue $suppVenue -ClaimDir $ClaimDir
    if (-not $idle.idle) { Write-SuppSkip $Leg $Trigger 'UM_BUSY' "holder $($idle.holder) liveTickets=$($idle.liveTickets)" $false; return }
    $share = $SupplementaryAgentShare
    if (-not $share) { $share = try { [string](([IO.File]::ReadAllText((Join-Path $here 'venues.json')) | ConvertFrom-Json).venues.$suppVenue.agentShare) } catch { '' } }
    if (-not $share) { Write-SuppSkip $Leg $Trigger 'UM_SHARE_UNKNOWN' 'venues.json names no ultra-magnus agentShare' $true; return }
    if ($null -ne $script:suppRemote) {
        # A released claim is not proof the venue is idle: the client of an earlier supplementary leg was killed with remote jobs it had submitted. Reconcile them (named, bounded reads) before any offer.
        $rem = $script:suppRemote
        $rs = Get-VenueRemoteJobState -AgentShare $share -JobId $rem.jobIds -TimeoutSec 30
        if ($rs.state -cne 'FINISHED') { Write-SuppSkip $Leg $Trigger 'UM_REMOTE_JOB_UNRESOLVED' "jobId=$(Format-RemoteJobIds $rem.jobIds) state=$($rs.state) from leg=$($rem.leg) (a released claim is not proof ultra-magnus is idle)" $false; return }
        L "SUPPLEMENTARY_REMOTE_JOB_RECONCILED leg=$($Leg.name) jobId=$(Format-RemoteJobIds $rem.jobIds) state=FINISHED from leg=$($rem.leg) venue=$suppVenue role=supplementary"
        $script:suppRemote = $null
    }
    $built = Get-VenueStagedBuildManifest -AgentShare $share -SourceCommit $SourceCommit -TimeoutSec 30 -VerifyArtifacts
    if ($built.state -ceq 'UNREACHABLE') { Write-SuppSkip $Leg $Trigger 'UM_SHARE_UNREACHABLE' "$($built.error)" $false; return }
    if ($built.state -ceq 'NOT_STAGED') { Write-SuppSkip $Leg $Trigger 'BUILD_NOT_STAGED' "no staged build manifest for $($SourceCommit.Substring(0, 12)) at $($built.path); the chain stages and builds nothing" $true; return }
    # LEASE-BATCH-PLAN-ARTIFACT-PREFLIGHT-1: a staged manifest whose cached exe/dll/zip is absent or differs from its digest would fail in the leg job after the claim and the probe
    if ($built.artifactProblem) { $ap = $built.artifactProblem -split ' ', 2; Write-SuppSkip $Leg $Trigger $ap[0] "$($ap[1])" $true; return }
    # r2 adversary A5: the bounded re-read and its digest compare are the LAST step before the claim (after the idle, share, remote-job and staged-build reads), so bytes swapped
    # while those ran are still one typed SPEC_CHANGED_AFTER_PLAN skip before ultra-magnus is claimed or probed
    $sBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0
    $sRead = Read-VenueLegSpecBytesWithin -Path ([string]$Leg.spec) -BoundSec $sBound -NotAfterUtc $deadline
    # (r1 adversary pass 3 A6: the bound that ran out names the timeout -- the full 30 s cap is SPEC_READ_TIMEOUT whatever room is left, a deadline-limited bound is DEADLINE_NEAR)
    if ($sRead.state -ceq 'TIMEOUT') {
        $remainSec = [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
        # r9 (pass 14 A1 class): a re-read the -NotAfterUtc end cut (deadlineCut, the native read's own reading) is DEADLINE_NEAR under a full 30 s grant too
        if ($sBound -lt 30.0 -or [bool]$sRead.deadlineCut) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec (the leg spec's re-read)" $false; return }
        Write-SuppSkip $Leg $Trigger 'SPEC_READ_TIMEOUT' 'the leg spec did not answer a bounded 30 s re-read' $false; return
    }
    if ($sRead.state -cne 'OK') { Write-SuppSkip $Leg $Trigger 'SPEC_UNREADABLE' "$($sRead.error -replace '\s+', ' ')" $true; return }
    $sNowSha = Get-VenueLegSpecSha256 -Bytes ([byte[]]$sRead.bytes)
    if ($sNowSha -cne [string]$Leg.specSha256) { Write-SuppSkip $Leg $Trigger 'SPEC_CHANGED_AFTER_PLAN' "planned_sha256=$($Leg.specSha256) read_sha256=$sNowSha" $true; return }
    # (r1 adversary pass 3 A7: the re-read spent part of the room; the launch room is judged again, and the claim's lifetime below uses this fresh value, never the one before the read)
    $remainSec = [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
    if ($remainSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec (after the leg spec's re-read)" $false; return }
    $req = Request-VenueClaim -Venue $suppVenue -RunDir $RunDir -Purpose "$Purpose supplementary leg $($Leg.name)" -TtlSec ([Math]::Max(60, [Math]::Min($SupplementaryMaxSec, $remainSec) + $suppProbeStaleSec)) -ClaimDir $ClaimDir
    foreach ($b in $req.broken) { L "CLAIM_STALE_BROKEN venue=$suppVenue reason=$($b.reason) ownerPid=$($b.claim.ownerPid) runDir=$($b.claim.runDir) expiresUtc=$($b.claim.expiresUtc)" }
    if (-not $req.granted) { Write-SuppSkip $Leg $Trigger 'UM_BUSY' "claim state=$($req.state)" $false; return }
    $t0s = [DateTime]::UtcNow
    try {
        L "SUPPLEMENTARY_CLAIM_TAKEN leg=$($Leg.name) trigger=$Trigger venue=$suppVenue nonce=$($req.claim.nonce)"
        # Revalidate UNDER the claim, before any work: a UM waiter writes its ticket THEN tries the claim, this path wrote the claim THEN reads the line, so one of the two always
        # sees the other. A ticket that queued since the idle check above is served first: yield (the finally releases the claim) and do nothing (Dot 180e287f).
        $own = Get-VenueSupplementaryIdle -Venue $suppVenue -ClaimDir $ClaimDir -OwnNonce $req.claim.nonce
        if (-not $own.idle) { Write-SuppSkip $Leg $Trigger 'YIELDED_TO_TICKET' "liveTickets=$($own.liveTickets) claimState=$($own.claimState) (queued after the idle check)" $false; return }
        if ($script:ticket) { $pf = [string](Update-VenueTicket -Ticket $script:ticket -Phase 'supplementary' -StaleAfterSec ($suppProbeStaleSec + $SupplementaryMaxSec)); if ($pf -cne 'OK') { try { L "TICKET_PHASE_$pf ticket=$($script:ticket.name) phase=supplementary (the phase and its longer lifetime did not land; the probe goes on)" } catch { $null = $_ } } }   # r7 A15: a log line that cannot be written never stops the probe
        $sq = Invoke-QuietProbe $Leg.name "um-suppl-$Trigger" 0 $suppVenue $suppProbeAdmissionSec -UnderClaim $req.claim
        # r6 (r5 pass 9 A1): the ultra-magnus claim was lost before its probe launched: nothing ran under it, so the offer is skipped (not final; the finally releases only this nonce)
        if ($sq.verdict -ceq 'CLAIM_LOST') { Write-SuppSkip $Leg $Trigger 'CLAIM_LOST' "phase=probe $($sq.reason)" $false; return }
        # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1: the ultra-magnus probe's transcript name turned into a directory (or another non-file) after the preflight: no probe ran, and that
        # is its own final skip, never UM_NOT_QUIET (ultra-magnus was not measured busy). r2 (r1 pass 3 A1): settled BEFORE the event line, which is best effort here, so a chain
        # log that cannot take it never turns the typed skip into SUPPLEMENTARY_ERROR.
        $sqLine = "SUPPLEMENTARY_PROBE leg=$($Leg.name) venue=$suppVenue exit=$($sq.code) verdict=$($sq.verdict) mean=$(Format-Mean $sq.mean)$(if ($sq.reason) { " reason=$($sq.reason)" })"
        if ($sq.verdict -ceq 'TRANSCRIPT_PATH_REFUSED') {
            try { L $sqLine } catch { Write-ChainDiag "$sqLine (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
            Write-SuppSkip $Leg $Trigger 'TRANSCRIPT_PATH_REFUSED' "$($sq.reason)" $true; return
        }
        # r3 (r2 pass 5 A3): the probe's transcript check was cut by the deadline: the deadline's own skip (DEADLINE_NEAR, retried), never a final transcript skip
        if ($sq.verdict -ceq 'DEADLINE') {
            try { L $sqLine } catch { Write-ChainDiag "$sqLine (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
            Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "the ultra-magnus probe's transcript check was cut by -DeadlineUtc" $false; return
        }
        L $sqLine
        if ($sq.verdict -cnotin @('QUIET', 'COOLDOWN_UNMET')) { Write-SuppSkip $Leg $Trigger 'UM_NOT_QUIET' "verdict=$($sq.verdict) mean=$(Format-Mean $sq.mean)$(if ($sq.reason) { " reason=$($sq.reason)" })" $false; return }
        # r1 adversary A8: the supplementary leg's transcript name is judged again just before the child, as the primary leg's. r2 (r1 pass 3 A6): judged BEFORE the launch room is
        # read, by the bounded worker, so the time the kind read takes is never handed to the child as cap; (r1 pass 3 A2) and the name is then PINNED across the child and its
        # transcript write, so it cannot become a link to another file between the check and the write.
        $sOut = Join-Path $RunDir "leg-$($Leg.name)-ultra-magnus-supplementary.out.txt"
        # r3 (r2 pass 5 A3): a check or pin the deadline cut is DEADLINE_NEAR (not final), never a final transcript skip; r3 (A1): the transcript goes to the pinned path
        $sWhy = Get-TranscriptPathRefusal $sOut
        if ($sWhy -ceq $TranscriptDeadline) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "the supplementary transcript check was cut by -DeadlineUtc" $false; return }
        if ($sWhy) { Write-SuppSkip $Leg $Trigger 'TRANSCRIPT_PATH_REFUSED' $sWhy $true; return }
        $sPin = Lock-TranscriptName $sOut
        if ($sPin.refusal -ceq $TranscriptDeadline) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "the supplementary transcript pin was cut by -DeadlineUtc" $false; return }
        if ($sPin.refusal) { Write-SuppSkip $Leg $Trigger 'TRANSCRIPT_PATH_REFUSED' $sPin.refusal $true; return }
        $sOutPinned = $(if ($sPin.path) { [string]$sPin.path } else { $sOut })
        try {
        $capSec = [Math]::Min($SupplementaryMaxSec, [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))
        if ($TestSupplementaryCapSec -gt 0) { $capSec = $TestSupplementaryCapSec }   # offline test seam only (header): production passes none
        if ($capSec -lt 60 -and $TestSupplementaryCapSec -eq 0) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$capSec after the probe" $false; return }
        $sArgs = @('-NoProfile', '-NonInteractive', '-File', $LegScript, '-Venue', $suppVenue, '-LegSpec', $Leg.spec, '-SourceCommit', $SourceCommit, '-BuildManifestSha256', $built.sha256)
        if ($Leg.backend) { $sArgs += @('-Backend', $Leg.backend) }
        $sArgs += @('-ExpectSpecSha256', [string]$Leg.specSha256)   # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: the supplementary child runs the planned bytes or nothing
        if ($SheetCopyDir) { $sArgs += @('-SheetCopyDir', $SheetCopyDir) }
        L "LEG $($Leg.name) SUPPLEMENTARY_RUN venue=$suppVenue role=supplementary trigger=$Trigger quietVerdict=$($sq.verdict) quietMean=$(Format-Mean $sq.mean) capSec=$capSec umManifestSha256=$($built.sha256) spec=$($Leg.spec) backend=$(if ($Leg.backend) { $Leg.backend } else { 'spec' })"
        # r6 (r5 pass 9 A1): the supplementary leg runs only under this chain's live ultra-magnus claim (the kind read and pin above may have outlived it). r6 pass 10 A2: the
        # claim must also outlive the whole bounded child it is about to start (its cap, plus the launch margin), and (pass 10 A1) it is read BEFORE the cap's final read below
        $sClaimLoss = Get-ChainClaimLoss $req.claim $suppVenue -MinLeftSec $capSec
        if ($sClaimLoss) { Write-SuppSkip $Leg $Trigger 'CLAIM_LOST' "phase=leg-launch $sClaimLoss" $false; return }
        # r2 pass 5 A4: the cap is read again IMMEDIATELY before the launch (the RUN line above may have used the room): the child never gets more than what is left
        if ($TestSupplementaryCapSec -eq 0) {
            $capSec = [Math]::Min($capSec, [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))
            if ($capSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$capSec at the launch" $false; return }
        }
        $sr = Invoke-VenueBoundedProcess -FilePath $pwshExe -ArgumentList $sArgs -TimeoutSec $capSec
        # R2-RESIDUE-2 r1 (adversary A2 on 36c22ed2): started=$false means the process listing before the launch used the whole allowance and NOTHING was launched: no client was killed and no job exists, so
        # no unresolved-job guard is armed; the offer is skipped like a deadline too near
        if ($sr.started -eq $false) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "the process listing before the launch used the whole $capSec s allowance: nothing was launched" $false; return }
        if ($sr.timedOut) {
            # Arm the unresolved-job guard at once, BEFORE any fallible step (the output write below, the receipt read, the share reads): the client was killed, the job it submitted was not,
            # and an exception from here on must leave the venue read as busy-or-unknown, never idle. Armed with no ids first, so even a failure reading the ids fails closed.
            $script:suppRemote = @{ leg = $Leg.name; jobIds = @(); state = 'UNKNOWN' }
            $script:suppRemote.jobIds = @(Get-VenueRemoteJobIds -Text $sr.stdout)
        }
        # DV-PLANNED-SPEC-HASH-BIND-R9-R2-RESIDUE-1 (adversary pass 2 A1): the transcript copy is best-effort (as the primary leg's is): a write that fails (a directory squatting on the path) must not pre-empt
        # the typed refusal read from the child's stdout below, nor turn a timeout/failure into SUPPLEMENTARY_ERROR; the armed remote-job guard above and the receipt/refusal reads do not depend on it
        try { Write-ChainFile $sOutPinned ($sr.stdout + $(if ($sr.stderr) { "`n--- stderr ---`n$($sr.stderr)" } else { '' })) } catch { Write-ChainDiag "supplementary transcript write failed for $($Leg.name): $($_.Exception.Message -replace '\s+', ' ')" }
        } finally { if ($sPin.pin) { $sPin.pin.Dispose() } }   # r2 (r1 pass 3 A2): the name's pin is held across the child and the transcript write
        $sLines = @($sr.stdout -split "`r?`n")
        $so = $sLines | Where-Object { $_ -match '^DVE_OUTCOME=(\S+)' } | Select-Object -Last 1
        $sOutcome = $(if ($so -and $so -match '^DVE_OUTCOME=(\S+)') { $Matches[1] } else { 'NONE' })
        $sp = $sLines | Where-Object { $_ -match '^DVE_RECEIPT_PATH=(.+)$' } | Select-Object -Last 1
        $sReceipt = $(if ($sp -and $sp -match '^DVE_RECEIPT_PATH=(.+)$') { $Matches[1].Trim() } else { $null })
        $sd = $sLines | Where-Object { $_ -match '^DVE_DETAIL=' } | Select-Object -Last 1
        $sDetail = $(if ($sd) { ($sd -replace '^DVE_DETAIL=', '').Trim() } else { '' })
        $sRole = $null
        try { if ($sReceipt -and (Test-Path -LiteralPath $sReceipt -PathType Leaf)) { $sRole = [string](([IO.File]::ReadAllText($sReceipt) | ConvertFrom-Json).venue.role) } } catch { }
        $sStatus = $(if ($sr.timedOut) { 'TIMEOUT' } elseif ($sr.exit -ne 0) { 'FAILED' } else { 'RAN' })
        # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: a supplementary child that refused other bytes than the planned ones says so on its own typed line (classified from its stdout only)
        # (BATCH-3 r9, adversary pass 11 A4: on every status but RAN, a TIMEOUT included: a child that printed its refusal and was then cut at the cap still refused the bytes)
        $sSpecRefusal = $(if ($sStatus -cne 'RAN' -and -not $sReceipt) { Get-LegSpecRefusalLine $sLines $Leg } else { '' })
        # (r2, adversary A5: the label's log write may fail; it never replaces the observed child failure recorded by Add-SuppResult below)
        if ($sSpecRefusal) { try { L "$sSpecRefusal venue=$suppVenue role=supplementary (the spec bytes are not the planned ones; the leg was refused before anything ran and is no measurement)" } catch { Write-ChainDiag "$sSpecRefusal venue=$suppVenue role=supplementary (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" } }
        # Whatever the leg printed, a leg that died or timed out is INVALID evidence, never a measurement (the Bachelor rule); and nothing here is read as a timing verdict.
        $shownOutcome = $(if ($sStatus -ceq 'RAN') { $sOutcome } else { 'INVALID' })
        $extra = @{ quietVerdict = $sq.verdict; quietMean = $sq.mean; outcome = $shownOutcome; printedOutcome = $sOutcome; legExit = $sr.exit; timedOut = $sr.timedOut; receipt = $sReceipt; receiptRole = $sRole
            umManifestSha256 = $built.sha256; elapsedSec = [int]([DateTime]::UtcNow - $t0s).TotalSeconds; outcomeDetail = $sDetail }
        if ($sSpecRefusal) { $extra.specRefusal = ($sSpecRefusal -split ' ', 2)[0] }   # BATCH-3 r9 (adversary pass 11 A4): on the row, as the primary leg's LEG_FAILED carries it
        if ($sr.timedOut) {
            # The client was killed, the job it submitted was not: keep the job's identity (what the client printed before it went silent) and reconcile it BEFORE the venue is read as idle.
            # No id printed = nothing to look up = the venue is busy-or-unknown, never open. The claim is still released below; it is not the proof.
            $rjIds = $script:suppRemote.jobIds   # kept above, where the guard was armed at the timeout
            $rjs = Get-VenueRemoteJobState -AgentShare $share -JobId $rjIds -TimeoutSec 30
            $extra.remoteJobIds = $rjIds; $extra.remoteJobState = $rjs.state; $extra.venueIdle = ($rjs.state -ceq 'FINISHED')
            L "SUPPLEMENTARY_REMOTE_JOB leg=$($Leg.name) jobId=$(Format-RemoteJobIds $rjIds) state=$($rjs.state) venueIdle=$($extra.venueIdle)$(if ($rjs.error) { " reason=$($rjs.error)" }) venue=$suppVenue role=supplementary (a released claim is not proof of idleness; later offers reconcile this first)"
            if ($rjs.state -ceq 'FINISHED') { $script:suppRemote = $null } else { $script:suppRemote.state = $rjs.state }
        }
        Add-SuppResult $Leg $Trigger $sStatus $extra
        L "LEG $($Leg.name) SUPPLEMENTARY_$sStatus venue=$suppVenue role=supplementary trigger=$Trigger exit=$($sr.exit) outcome=$shownOutcome printedOutcome=$sOutcome receipt=$sReceipt receiptRole=$sRole quietVerdict=$($sq.verdict) quietMean=$(Format-Mean $sq.mean)$(if ($sDetail) { " detail=$sDetail" }) (supplementary: no timing verdict, no effect on the chain result)"
        $st.done = $true
    } finally {
        # r2 (r1 pass 3 A1 sibling): the claim is released first and the line is best effort, so a chain log that cannot take it never adds a SUPPLEMENTARY_ERROR row for an offer
        # whose own row is already settled (a TRANSCRIPT_PATH_REFUSED skip)
        # (r2 pass 4 A4: a release that throws (a claim file it cannot delete) is reported on the line, never a second SUPPLEMENTARY_ERROR row for a settled offer)
        $relResult = try { Release-VenueClaim -Venue $suppVenue -Nonce $req.claim.nonce -ClaimDir $ClaimDir } catch { "RELEASE_FAILED error=$($_.Exception.Message -replace '\s+', '_')" }
        $relLine = "SUPPLEMENTARY_CLAIM_RELEASED leg=$($Leg.name) venue=$suppVenue result=$relResult"
        try { L $relLine } catch { Write-ChainDiag "$relLine (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
    }
}

function Invoke-Supplementary([object]$Leg, [string]$Trigger) {
    if (-not $suppEnabled) { return }
    try { Invoke-SupplementaryCore $Leg $Trigger }
    catch {
        if (-not $suppState.ContainsKey($Leg.name)) { $suppState[$Leg.name] = @{ done = $false; nextUtc = [DateTime]::MinValue } }
        Write-SuppSkip $Leg $Trigger 'SUPPLEMENTARY_ERROR' ($_.Exception.Message -replace '\s+', ' ') $true
    }
}

$rateTable = $null
if ($PreferQuietWindows -and -not $transcriptRefusal -and -not $planDeadlineHit) {   # r1 adversary A6: a refused plan reads no gate logs (a malformed one threw before the refusal was published); r2 (r1 pass 3 A5): nor does a plan the deadline already ended (every leg is NOT_RUN DEADLINE before any window is chosen)
    $rt = Get-RateTable
    $rateTable = $rt.table
    L "QUIET_RATE_TABLE logs=$($rt.logs.Count) hours=$(@($rateTable).Count) (for -PreferQuietWindows)"
}
# r10 (adversary pass 16 A4 sibling :1101): the claim path named here is the same fallible lookup the census makes; under a decided transcript refusal the census error
# is kept off the run, so this line names the lookup error instead of throwing before the typed stop and CHAIN_RESULT
$chainStartClaim = try { Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir } catch { "<unresolved: $($_.Exception.Message -replace '\s+', ' ')>" }
L "CHAIN_START venue=$Venue legs=$($plan.Count) runDir=$RunDir claim=$chainStartClaim deadline=$($deadline.ToString('o')) onUnknown=$OnUnknown threshold=$ThresholdPercent quietMaxWaitSec=$QuietMaxWaitSec preferQuietWindows=$([bool]$PreferQuietWindows) pid=$PID quietScript=$QuietScript legScript=$LegScript supplementary=$([bool]$suppEnabled) supplementaryHeldSec=$SupplementaryHeldSec supplementaryMaxSec=$SupplementaryMaxSec"

if ($transcriptRefusal) { $stopReason = 'TRANSCRIPT_PATH_REFUSED'; $exitCode = 2; L "CHAIN_STOP TRANSCRIPT_PATH_REFUSED $transcriptRefusal (a transcript name in -RunDir is not a regular file; no probe, claim or leg)" }

$legIndex = 0
foreach ($leg in $plan) {
    $legIndex++
    if ($transcriptRefusal) { Add-Result $leg 'NOT_RUN' @{ verdict = 'TRANSCRIPT_PATH_REFUSED'; reason = $transcriptRefusal }; L "LEG $($leg.name) NOT_RUN TRANSCRIPT_PATH_REFUSED $transcriptRefusal"; continue }
    if ($null -ne $stopReason) { Add-Result $leg 'NOT_RUN' @{ verdict = $stopReason; reason = 'chain-stopped' }; L "LEG $($leg.name) NOT_RUN $stopReason reason=chain-stopped"; continue }
    $ran = $false
    $ticket = $null; $ticketKeeps = 0
    $legPreFF = $false; $legPreFFLine = ''; $legReFF = $false; $legReFFLine = ''   # r4: a FOREIGN_FLOOR on ANY probe of this leg sticks across GATE_BUSY retries of the same leg, never into the next
    $legWaitStart = [DateTime]::UtcNow   # the supplementary 'held' clock: how long this leg has waited in any gate
    while (-not $ran) {
        # (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: $planDeadlineHit = the deadline left the plan preflight no room; that plan ends here, before any probe, exactly as an expired deadline does)
        if ($planDeadlineHit -or [DateTime]::UtcNow -ge $deadline) { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'deadline-before-leg' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=deadline-before-leg"; break }
        # (a0) held more than -SupplementaryHeldSec in a gate: offer the same leg on ultra-magnus (header item 6); the Bachelor path below is unchanged
        if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) { Invoke-Supplementary $leg 'held' }
        # (a) a better quiet window, waited for WITHOUT the claim
        if ($PreferQuietWindows) {
            $w = Select-VenueQuietWindow -Table $rateTable -NowUtc ([DateTime]::UtcNow) -PreferRatePercent $PreferRatePercent -HorizonHours $WindowHorizonHours -MinProbes $MinWindowProbes -DeadlineUtc $deadline
            L "WINDOW leg=$($leg.name) action=$($w.action) reason=$($w.reason) currentHour=$('{0:00}' -f $w.currentHour)Z currentRate=$($w.currentRate) currentProbes=$($w.currentProbes)$(if ($w.action -ceq 'WAIT') { " targetHour=$('{0:00}' -f $w.targetHour)Z targetRate=$($w.targetRate) waitSec=$($w.waitSec) (no claim held)" })"
            if ($w.action -ceq 'WAIT') {
                Close-LegTicket $leg.name 'TICKET_DROPPED' 'waiting-for-a-better-window'
                $until = [DateTimeOffset]::Parse($w.targetUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime
                while ([DateTime]::UtcNow -lt $until -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Seconds ([int][Math]::Max(1.0, [Math]::Min(60.0, ($until - [DateTime]::UtcNow).TotalSeconds))) }
                continue
            }
        }
        # (b) the quiet wait, WITHOUT the claim
        if ($ticket) { $pf = [string](Update-VenueTicket -Ticket $ticket -Phase 'probing' -StaleAfterSec $ticketProbeStaleSec); if ($pf -cne 'OK') { try { L "TICKET_PHASE_$pf ticket=$($ticket.name) phase=probing leg=$($leg.name) (the phase and its longer lifetime did not land; the probe goes on)" } catch { $null = $_ } } }   # r7 A15: a log line that cannot be written never stops the probe   # a ticket kept across a GATE_BUSY: held for this ONE probe
        $pre = Invoke-QuietProbe $leg.name 'pre-claim' $QuietMaxWaitSec
        if ($pre.foreignFloor) { $legPreFF = $true; $legPreFFLine = $pre.foreignFloorLine }
        # r2 (r1 pass 3 A1): a returned transcript refusal is the chain's stop BEFORE its first event line, so a chain log that cannot take that line falls back to stdout (L)
        # and never throws the typed stop and CHAIN_RESULT away
        if ($pre.verdict -ceq 'TRANSCRIPT_PATH_REFUSED') { $stopReason = $pre.verdict; $exitCode = 2 }
        elseif ($pre.verdict -ceq 'DEADLINE') { $stopReason = 'DEADLINE'; $exitCode = 3 }   # r3 (r2 pass 5 A3): the probe's transcript check was cut by the deadline: its stop, exit 3
        L "QUIET leg=$($leg.name) phase=pre-claim exit=$($pre.code) verdict=$($pre.verdict) mean=$(Format-Mean $pre.mean) waitedSec=$($pre.waitedSec)$(if ($pre.reason) { " reason=$($pre.reason)" }) (no claim held)"
        if ($pre.verdict -ceq 'USAGE') { $stopReason = 'USAGE'; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = 'USAGE'; reason = 'wait-venuequiet-usage' }; L "LEG $($leg.name) NOT_RUN USAGE reason=wait-venuequiet-usage"; break }
        if ($pre.verdict -ceq 'TRANSCRIPT_PATH_REFUSED') { $stopReason = $pre.verdict; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = $pre.verdict; reason = $pre.reason; phase = 'pre-claim' }; L "CHAIN_STOP TRANSCRIPT_PATH_REFUSED $($pre.reason) phase=pre-claim"; L "LEG $($leg.name) NOT_RUN TRANSCRIPT_PATH_REFUSED $($pre.reason) phase=pre-claim"; break }
        if ($pre.verdict -ceq 'DEADLINE') { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'deadline-at-probe'; phase = 'pre-claim' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=deadline-at-probe phase=pre-claim"; break }
        if ($pre.verdict -in @('GATE_UNREADABLE', 'HOST_MISMATCH')) { $stopReason = $pre.verdict; $exitCode = $(if ($pre.verdict -ceq 'GATE_UNREADABLE') { 4 } else { 5 }); Add-Result $leg 'NOT_RUN' @{ verdict = $pre.verdict; reason = 'phase=pre-claim' }; L "LEG $($leg.name) NOT_RUN $($pre.verdict) phase=pre-claim"; break }
        if ($pre.verdict -ceq 'VENUE_DRIVER_SCRIPT_MISSING') { Stop-DriverScriptMissing $leg $pre.reason 'pre-claim'; break }
        if ($pre.verdict -ceq 'VENUE_QUIET_UNKNOWN') {
            # (a1) the probe blocked the wait loop (heavy-slot admission can hold it up to -ProbeAdmissionWaitSec) and ended not measured: the leg has been held, so make the held
            # offer NOW, before -OnUnknown Stop sets stopReason (a stopped chain skips every offer as CHAIN_STOPPED). The Bachelor verdict, exit code and stop below are unchanged.
            if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) {
                Invoke-Supplementary $leg 'held'
            }
            Add-Result $leg 'NOT_RUN' @{ verdict = 'VENUE_QUIET_UNKNOWN'; reason = $pre.reason; phase = 'pre-claim' }
            L "LEG $($leg.name) NOT_RUN VENUE_QUIET_UNKNOWN reason=$($pre.reason) phase=pre-claim (the venue was not measured; onUnknown=$OnUnknown)"
            $exitCode = 6; if ($OnUnknown -ceq 'Stop') { $stopReason = 'VENUE_QUIET_UNKNOWN' }
            break
        }
        if ($pre.verdict -ceq 'GATE_BUSY') { Close-LegTicket $leg.name 'TICKET_DROPPED' 'not-quiet-after-one-probe'; if ([DateTime]::UtcNow.AddSeconds($ClaimPollSec) -lt $deadline) { Start-Sleep -Seconds $ClaimPollSec }; continue }
        # (c) the claim: only now, about to run. A LIVE claim of another chain is waited out unclaimed; stale claims are broken once each.
        $claim = $null; $lastHolder = ''
        $claimSleepSec = $(if ($NoTicket) { $ClaimPollSec } else { [Math]::Min($ClaimPollSec, $TicketPollSec) })   # a ticket holder polls only its OWN turn faster; the probe cadence is untouched
        while ($true) {
            $rq = @{ Venue = $Venue; RunDir = $RunDir; Purpose = "$Purpose leg $($leg.name)"; TtlSec = $ClaimTtlSec; ClaimDir = $ClaimDir }
            if (-not $NoTicket) { $rq['UseTicket'] = $true; $rq['TicketStaleAfterSec'] = $ticketPollStaleSec; if ($ticket) { $rq['Ticket'] = $ticket } }
            $req = Request-VenueClaim @rq
            if ($req.ticket -and ($null -eq $ticket -or $req.ticket.name -cne $ticket.name)) { L "TICKET_TAKEN leg=$($leg.name) ticket=$($req.ticket.name) runDir=$RunDir pid=$PID$(if ($ticket) { ' (the earlier ticket was lost: back of the line)' })" }
            if ($req.ticket) { if ($null -eq $ticket -or $req.ticket.name -cne $ticket.name) { $ticketKeeps = 0 }; $ticket = $req.ticket }   # a new place in the line starts a new keep count
            if ($req.note) { try { L "$($req.note) leg=$($leg.name)" } catch { $null = $_ } }   # r7 A15: best effort. Grok CoS G7: the flip to waiting stayed BUSY, the request came back QUEUED (tried again at the next poll)
            foreach ($st in $req.staleTickets) { L "TICKET_STALE_REMOVED venue=$Venue reason=$($st.reason) ownerPid=$($st.ticket.ownerPid) runDir=$($st.ticket.runDir) ticket=$($st.name)" }
            foreach ($b in $req.broken) { L "CLAIM_STALE_BROKEN venue=$Venue reason=$($b.reason) ownerPid=$($b.claim.ownerPid) ownerCreatedUtc=$($b.claim.ownerCreatedUtc) runDir=$($b.claim.runDir) expiresUtc=$($b.claim.expiresUtc)" }
            if ($req.granted) { $claim = $req.claim; break }
            $holder = $(if ($req.claim) { "pid=$($req.claim.ownerPid) runDir=$($req.claim.runDir) purpose=$($req.claim.purpose) expiresUtc=$($req.claim.expiresUtc)" } else { $req.state })
            $lineText = $(if ($req.ticket) { " position=$($req.position)/$(@($req.queue).Count) queue=[$(Format-VenueTicketQueue $req.queue)]" } else { '' })
            $lineKey = "$holder|$(@($req.queue | ForEach-Object { $_.name }) -join ',')"   # ages move every poll: log when the holder or the line changes, not every second
            if ($lineKey -cne $lastHolder) { L "CLAIM_HELD leg=$($leg.name) state=$($req.state) holder $holder$lineText -> wait (no claim held)"; $lastHolder = $lineKey }
            if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) { Invoke-Supplementary $leg 'held' }   # held in the claim line: same offer as (a0)
            if ([DateTime]::UtcNow.AddSeconds($claimSleepSec) -ge $deadline) { break }
            Start-Sleep -Seconds $claimSleepSec
        }
        if ($null -eq $claim) { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'claim-held' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=claim-held"; break }
        L "CLAIM_TAKEN leg=$($leg.name) nonce=$($claim.nonce) expiresUtc=$($claim.expiresUtc)"
        $released = $false
        try {
            # (d) ONE re-probe under the claim: the measurement nearest the leg is the one its line carries
            if ($ticket) { $pf = [string](Update-VenueTicket -Ticket $ticket -Phase 'probing' -StaleAfterSec $ticketProbeStaleSec); if ($pf -cne 'OK') { try { L "TICKET_PHASE_$pf ticket=$($ticket.name) phase=probing leg=$($leg.name) (the phase and its longer lifetime did not land; the probe goes on)" } catch { $null = $_ } } }   # r7 A15: a log line that cannot be written never stops the probe
            $re = Invoke-QuietProbe $leg.name 'under-claim' 0 -UnderClaim $claim
            if ($re.verdict -ceq 'CLAIM_LOST') {
                # r6 (r5 pass 9 A1): the claim was lost before the probe launched (expired, or another chain holds the venue now): no probe ran, and the leg goes back to the line
                # for a claim of its own. The ticket is given up (a new one queues at the back); the finally below releases only a claim still holding this nonce.
                L "CLAIM_LOST leg=$($leg.name) phase=under-claim $($re.reason) (no probe launched; back to waiting)"
                Close-LegTicket $leg.name 'TICKET_DROPPED' 'claim-lost-under-claim'
                continue
            }
            if ($re.foreignFloor) { $legReFF = $true; $legReFFLine = $re.foreignFloorLine }
            if ($re.verdict -ceq 'TRANSCRIPT_PATH_REFUSED') { $stopReason = $re.verdict; $exitCode = 2 }   # r2 (r1 pass 3 A1): the stop state first, as the pre-claim probe's
            elseif ($re.verdict -ceq 'DEADLINE') { $stopReason = 'DEADLINE'; $exitCode = 3 }   # r3 (r2 pass 5 A3)
            L "QUIET leg=$($leg.name) phase=under-claim exit=$($re.code) verdict=$($re.verdict) mean=$(Format-Mean $re.mean)$(if ($re.reason) { " reason=$($re.reason)" })"
            if ($re.verdict -ceq 'GATE_BUSY') {
                L "CLAIM_RELEASED leg=$($leg.name) result=$(Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir) reason=gate-busy-under-claim (back to waiting)"; $released = $true
                if ($ticket) {
                    # the ONE allowed keep (-TicketKeepMax) holds the place for one more quiet probe; the next GATE_BUSY under the claim gives it up and rejoins at the back
                    if ($ticketKeeps -lt $TicketKeepMax) { $ticketKeeps++; L "TICKET_KEPT leg=$($leg.name) ticket=$($ticket.name) keeps=$ticketKeeps/$TicketKeepMax (keeps its place in the line for one more quiet probe)" }
                    else { Close-LegTicket $leg.name 'TICKET_DROPPED' 'gate-busy-under-claim-after-kept-cycles' }
                }
                continue
            }
            # (r2 pass 5 A5: under a transcript refusal the ticket's close is best effort, so a ticket it cannot delete never pre-empts the typed stop below)
            # (r7, pass 12 A2: a check the deadline cut is the typed DEADLINE stop, exit 3: its close is best effort too)
            if ($re.verdict -cin @('TRANSCRIPT_PATH_REFUSED', 'DEADLINE')) { try { Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-starting' } catch { Write-ChainDiag "ticket close failed for $($leg.name): $($_.Exception.Message -replace '\s+', ' ')" } }
            else { Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-starting' }
            if ($re.verdict -ceq 'USAGE') { $stopReason = 'USAGE'; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = 'USAGE'; reason = 'phase=under-claim' }; L "LEG $($leg.name) NOT_RUN USAGE phase=under-claim"; break }
            if ($re.verdict -ceq 'TRANSCRIPT_PATH_REFUSED') { $stopReason = $re.verdict; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = $re.verdict; reason = $re.reason; phase = 'under-claim' }; L "CHAIN_STOP TRANSCRIPT_PATH_REFUSED $($re.reason) phase=under-claim"; L "LEG $($leg.name) NOT_RUN TRANSCRIPT_PATH_REFUSED $($re.reason) phase=under-claim"; break }
            if ($re.verdict -ceq 'DEADLINE') { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'deadline-at-probe'; phase = 'under-claim' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=deadline-at-probe phase=under-claim"; break }
            if ($re.verdict -in @('GATE_UNREADABLE', 'HOST_MISMATCH')) { $stopReason = $re.verdict; $exitCode = $(if ($re.verdict -ceq 'GATE_UNREADABLE') { 4 } else { 5 }); Add-Result $leg 'NOT_RUN' @{ verdict = $re.verdict; reason = 'phase=under-claim' }; L "LEG $($leg.name) NOT_RUN $($re.verdict) phase=under-claim"; break }
            if ($re.verdict -ceq 'VENUE_DRIVER_SCRIPT_MISSING') { Stop-DriverScriptMissing $leg $re.reason 'under-claim'; break }
            $legMissing = Get-VenueDriverScriptMissing -Path @($LegScript)
            if ($legMissing) { Stop-DriverScriptMissing $leg ($legMissing -replace '^VENUE_DRIVER_SCRIPT_MISSING ', '') 'leg-launch'; break }
            if ($re.verdict -ceq 'VENUE_QUIET_UNKNOWN') {
                # (d1) the under-claim probe blocked in heavy-slot admission and ended not measured: same held offer as (a1), made AFTER Bachelor's claim is released (ultra-magnus is
                # offered while Bachelor is free, never while this chain holds it) and BEFORE -OnUnknown Stop sets stopReason. The leg never ran, so no after-leg offer follows.
                if ($suppEnabled -and ([DateTime]::UtcNow - $legWaitStart).TotalSeconds -ge $SupplementaryHeldSec) {
                    L "CLAIM_RELEASED leg=$($leg.name) result=$(Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir) reason=not-measured-under-claim (the held offer follows)"; $released = $true
                    Invoke-Supplementary $leg 'held'
                }
                Add-Result $leg 'NOT_RUN' @{ verdict = 'VENUE_QUIET_UNKNOWN'; reason = $re.reason; phase = 'under-claim' }
                L "LEG $($leg.name) NOT_RUN VENUE_QUIET_UNKNOWN reason=$($re.reason) phase=under-claim (the venue was not measured; onUnknown=$OnUnknown)"
                $exitCode = 6; if ($OnUnknown -ceq 'Stop') { $stopReason = 'VENUE_QUIET_UNKNOWN' }
                break
            }
            # (e) the leg
            $out = Join-Path $RunDir "leg-$($leg.name).out.txt"
            # r1 adversary A8: the leg's transcript name is judged again just before the child (a directory made there after the preflight lost the transcript of a leg that ran)
            # r2 (r1 pass 3 A2, A6): the kind read is bounded, and the name is then PINNED across the child and the transcript write (a link put there later is never written through)
            $legWhy = Get-TranscriptPathRefusal $out
            $legPin = $null
            if (-not $legWhy) { $legPin = Lock-TranscriptName $out; $legWhy = $legPin.refusal }
            # r3 (r2 pass 5 A3): a check or pin the deadline cut is the deadline's stop (exit 3), never TRANSCRIPT_PATH_REFUSED; r3 (A1): the transcript goes to the pinned path
            if ($legWhy -ceq $TranscriptDeadline) { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'deadline-at-leg-launch' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=deadline-at-leg-launch"; break }
            $legOutPinned = $(if ($legPin -and $legPin.path) { [string]$legPin.path } else { $out })
            if ($legWhy) { $stopReason = 'TRANSCRIPT_PATH_REFUSED'; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = 'TRANSCRIPT_PATH_REFUSED'; reason = $legWhy; phase = 'leg-launch' }; L "CHAIN_STOP TRANSCRIPT_PATH_REFUSED $legWhy phase=leg-launch"; L "LEG $($leg.name) NOT_RUN TRANSCRIPT_PATH_REFUSED $legWhy phase=leg-launch"; break }
            $lArgs =@('-NoProfile', '-NonInteractive', '-File', $LegScript, '-Venue', $Venue, '-LegSpec', $leg.spec, '-SourceCommit', $SourceCommit, '-BuildManifestSha256', $BuildManifestSha256)
            if ($leg.backend) { $lArgs += @('-Backend', $leg.backend) }
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A3) + DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 (sol r6 INV-3 sibling): the leg runs the bytes the planner
            # judged or nothing (Invoke-VenueLeg refuses DVE_LEG_SPEC_CHANGED before it generates or submits anything); every planned leg (set or -LegSpec) now carries its hash
            $lArgs += @('-ExpectSpecSha256', [string]$leg.specSha256)
            if ($SheetCopyDir) { $lArgs += @('-SheetCopyDir', $SheetCopyDir) }
            L "LEG $($leg.name) RUN verdict=$($re.verdict) quietMean=$(Format-Mean $re.mean) spec=$($leg.spec) backend=$(if ($leg.backend) { $leg.backend } else { 'spec' })"
            # DV-PLANNED-SPEC-HASH-BIND-R9-RESIDUE-1 r1 (sol r9): this child's output is CAPTURED (both streams, in arrival order) and everything below is read from that capture, never
            # from <RunDir>\leg-<name>.out.txt read back from disk: a second run sharing the RunDir and the leg name may have written that transcript, and a refusal record found in it
            # would be published as THIS child's observed spec hash. The file is only the operator's copy of the capture. The typed refusal is classified from the child's STDOUT only,
            # as the supplementary route does (a whole line on stderr is not the child's refusal record).
            try {
            # r2 pass 4 A5 / pass 5 A4: the bounded kind read, the pin and the RUN line may have used the room: the deadline is read IMMEDIATELY before the launch, and a leg
            # never launches at or after -DeadlineUtc (the pin by the finally below, the claim by the outer finally)
            # r6 (r5 pass 9 A1): the claim is read again first: the leg runs only under THIS chain's live claim. A lost one launches nothing and goes back to the line (the
            # pin by the finally below, a claim still holding this nonce released by the outer finally). r6 pass 10 A1: that read may block, so the deadline is read AFTER it.
            $legClaimLoss = Get-ChainClaimLoss $claim $Venue
            if ($legClaimLoss) { L "CLAIM_LOST leg=$($leg.name) phase=leg-launch $legClaimLoss (the leg was not launched; back to waiting)"; continue }
            if ([DateTime]::UtcNow -ge $deadline) { $stopReason = 'DEADLINE'; $exitCode = 3; Add-Result $leg 'NOT_RUN' @{ verdict = 'DEADLINE'; reason = 'deadline-at-leg-launch' }; L "LEG $($leg.name) NOT_RUN DEADLINE reason=deadline-at-leg-launch"; break }
            $legCaptured = @(& $pwshExe @lArgs 2>&1)
            $legCode = $LASTEXITCODE
            $legLines = @($legCaptured | ForEach-Object { [string]$_ })
            $legStdoutLines = @($legCaptured | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] } | ForEach-Object { [string]$_ })
            # (r2, adversary pass 1 A2: the operator's copy is written best-effort; a write failure never costs the refusal, exit 7, CHAIN_RESULT or the next leg)
            try { Write-ChainFile $legOutPinned (($legLines | ForEach-Object { $_ + [Environment]::NewLine }) -join '') } catch { Write-ChainDiag "leg transcript write failed for $($leg.name): $($_.Exception.Message -replace '\s+', ' ')" }
            } finally { if ($legPin -and $legPin.pin) { $legPin.pin.Dispose() } }
            # (r2, adversary pass 1 A1: outcome, receipt and detail are the child's STDOUT records too; a DVE_ line on its stderr is no result of the leg)
            $o = $legStdoutLines | Where-Object { $_ -match '^DVE_OUTCOME=(\S+)' } | Select-Object -Last 1
            $outcome = $(if ($o -and $o -match '^DVE_OUTCOME=(\S+)') { $Matches[1] } else { 'NONE' })
            $p = $legStdoutLines | Where-Object { $_ -match '^DVE_RECEIPT_PATH=(.+)$' } | Select-Object -Last 1
            $receipt = $(if ($p -and $p -match '^DVE_RECEIPT_PATH=(.+)$') { $Matches[1].Trim() } else { $null })
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5): the sha256 of the receipt bytes the child wrote ('' when it printed none: the read is unknown)
            # (a STDOUT record of the child, like the outcome, receipt path and detail: a whole line on its stderr is no result of the leg)
            $rs = $legStdoutLines | Where-Object { $_ -cmatch '^DVE_RECEIPT_SHA256=[0-9A-Fa-f]{64}$' } | Select-Object -Last 1
            $receiptSha = $(if ($rs) { $rs.Substring('DVE_RECEIPT_SHA256='.Length) } else { '' })
            $dl = $legStdoutLines | Where-Object { $_ -match '^DVE_DETAIL=' } | Select-Object -Last 1
            $detail = $(if ($dl) { ($dl -replace '^DVE_DETAIL=', '').Trim() } else { '' })
            if ($legCode -ne 0) {
                # Invoke-VenueLeg exits 0 whenever it wrote a receipt (any outcome, INVALID included); non-zero means it died without one. Whatever
                # DVE_OUTCOME it printed before dying is not evidence: the leg is LEG_FAILED / INVALID, never RAN, and the chain exits 7. It goes on to the next leg.
                Add-Result $leg 'LEG_FAILED' @{ verdict = $re.verdict; quietMean = $re.mean; outcome = 'INVALID'; printedOutcome = $outcome; legExit = $legCode; receipt = $null }
                L "LEG $($leg.name) LEG_FAILED exit=$legCode outcome=INVALID printedOutcome=$outcome verdict=$($re.verdict) quietMean=$(Format-Mean $re.mean) (the leg exited non-zero: no usable receipt)"
                # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: a leg that refused other bytes than the planned ones (or could not read the planned spec) is named on its own typed line and in its
                # result (specRefusal). It stays LEG_FAILED / INVALID, exit 7, so the label never turns a leg into a measurement either way. The out file holds both of the leg's
                # streams (*>), so the record is read only from a leg that wrote no receipt line, as a whole anchored line naming this leg's planned hash.
                # (r2, adversary A5: the exit code is set BEFORE the label, and the label's log write may fail without costing the result, CHAIN_RESULT or the next leg)
                if ($exitCode -eq 0) { $exitCode = 7 }
                $specRefusal = $(if (-not $receipt) { Get-LegSpecRefusalLine $legStdoutLines $leg } else { '' })
                if ($specRefusal) {
                    $results[$results.Count - 1] | Add-Member -NotePropertyName specRefusal -NotePropertyValue (($specRefusal -split ' ', 2)[0]) -Force
                    try { L "$specRefusal (the spec bytes are not the planned ones; the leg was refused before anything ran and is no measurement)" }
                    catch { Write-ChainDiag "$specRefusal (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
                }
            } else {
                # The leg's own pre-load sample (cpuQuiescence.timeMeanPercent of the run's summary, never the receipt file): one reader, VenueChain.psm1's, which knows both the
                # playback and the export evidence layouts (EXPORT-VENUE-LEG-1 r3: this script's own copy had the playback path only). BACHELOR-QUIET-PRELOAD-UNKNOWN-1 r2
                # (adversary A1/A2/A4 on 682bf7e7): read ONCE; the class and the count gate below both use this one sample, so nothing re-reads the summary later.
                # r2 fix 1 (adversary A1/A2 on 0e2657ae): bound to the receipt bytes the child published (the same sha the host-load read below binds) and its summary hash
                # r2 fix 2 (adversary A2 on 5bd81413): its receipt and um-run.json reads are bounded like the host-load read's (20 s or what is left before -DeadlineUtc)
                $preLoadSample = Get-VenueLegPreLoadSample -ReceiptPath $receipt -ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline; $preLoad = $preLoadSample.mean
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1: the smoke's own host-load verdict (VenueChain.psm1's one reader); provisional or not collected is never a counted class
                # r6 (sol r5 B2): the export exemption comes only from the leg's PLANNED type (its spec's legType), never from the receipt's shape
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r2 (adversary-07b6a932.json A5): read only from the receipt bytes the child wrote (a receipt and result.json swapped in together read unknown)
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R3-MERGE-RESIDUE-1 r1 (adversary-55dcf49e.json A4): the two file reads are bounded by 20 s or what is left before -DeadlineUtc, whichever is less
                # (as the lease batch does): without it the reader's own default gave a stalled result.json a fresh 20 s past the deadline, so a final leg overran it and a baseline parent
                # killed the chain with the result lost. Under 1 s left the read is not started and the standing is unknown (uncounted, the safe side).
                $hl = Get-VenueLegHostLoad -ReceiptPath $receipt -PlannedLegType ([string]$leg.plannedLegType) -ExpectReceiptSha256 $receiptSha -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline
                # R2-RESIDUE-1 r2 (adversary-f1221390.json A2): a standing this caller sees after its own -DeadlineUtc is never acted on, whatever the reader returned (the caller can be suspended after the reader's last check)
                # R2-NARROW-1 r7 (sol r7 A3): the guard is VenueChain.psm1's one Limit-VenueHostLoadToDeadline (the baseline applies the same one)
                $hl = Limit-VenueHostLoadToDeadline -Standing $hl -DeadlineUtc $deadline
                $hlRefusal = Get-VenueReferenceHostLoadRefusal -LegId $(if ($receipt) { [IO.Path]::GetFileNameWithoutExtension($receipt) } else { "leg:$($leg.name)" }) -Standing $hl
                # a FOREIGN_FLOOR early exit in ANY probe of the leg (either phase, any attempt, GATE_BUSY retries included) leaves it contended: a later QUIET reading never promotes it to a counted class
                $class = $(if ($re.verdict -ceq 'COOLDOWN_UNMET' -or $legPreFF -or $legReFF) { 'COOLDOWN_UNMET' } elseif ($null -eq $preLoad) { $(if ($hlRefusal -and $preLoadSample.unverifiedQuiet) { 'HOSTLOAD_PROVISIONAL' } else { 'QUIET_PRELOAD_UNKNOWN' }) } elseif ($preLoad -le 30.0) { $(if ($hlRefusal) { 'HOSTLOAD_PROVISIONAL' } else { 'QUIET_PRELOAD_OK' }) } else { 'QUIET_PRELOAD_HIGH' })
                # BACHELOR-QUIET-PRELOAD-UNKNOWN-1 (adversary A1 on c42da8ac / 047211cd; r2: the one sample, no second read): a pre-load read from a PRESENTMON_UNAVAILABLE terminal counts only with a PASS/FAIL receipt
                if ($class -ceq 'QUIET_PRELOAD_OK' -and -not (Test-VenueLegTerminalSampleCountable -Sample $preLoadSample -Outcome $outcome)) { $class = 'QUIET_PRELOAD_NO_VERDICT' }
                $ranExtra = @{ verdict = $re.verdict; quietMean = $re.mean; preClaimVerdict = $pre.verdict; preClaimMean = $pre.mean; preLoadMean = $preLoad; class = $class; hostLoadState = [string]$hl.state; hostLoadProvisional = [bool]$hl.provisional; preClaimForeignFloor = $legPreFF; underClaimForeignFloor = $legReFF; outcome = $outcome; legExit = $legCode; receipt = $receipt; receiptSha256 = $receiptSha }
                # adversary-7efea617.json A2: the sha256 the leg PUBLISHED for its receipt (DVE_RECEIPT_SHA256, the one the host-load read above is bound to) travels in the
                # chain row ('' when the child printed none), so a consumer that re-reads the receipt later compares those bytes with it and never with its own read
                if ($legPreFF) { $ranExtra['preClaimForeignFloorLine'] = $legPreFFLine }
                if ($legReFF) { $ranExtra['underClaimForeignFloorLine'] = $legReFFLine }
                if ($detail) { $ranExtra['outcomeDetail'] = $detail }
                Add-Result $leg 'RAN' $ranExtra
                L "LEG $($leg.name) RAN exit=$legCode outcome=$outcome verdict=$($re.verdict) quietMean=$(Format-Mean $re.mean) preLoadMean=$(Format-Mean $preLoad) class=$class hostLoadState=$($hl.state) hostLoadProvisional=$([bool]$hl.provisional) receipt=$receipt$(if ($legPreFF) { ' preClaimForeignFloor=1' })$(if ($legReFF) { ' underClaimForeignFloor=1' })$(if ($detail) { " detail=$detail" })"
                # r1 (adversary-b0c05520.json A5): whatever the class; A4: this added append never ends the chain (a held chain.log still gets the line on stdout)
                # (a leg that printed no receipt measured nothing: its pre-load is QUIET_PRELOAD_UNKNOWN and it has no host load to name)
                if ($hlRefusal -and $receipt) { try { L $hlRefusal } catch { Write-Output $hlRefusal } }
                # VENUE-CHAIN-UNHEALTHY-STREAK-STOP-1: only a RAN leg counts or resets (LEG_FAILED / NOT_RUN never reach here). VENUE_UNHEALTHY with a detail extends the
                # streak when the detail KEY is the same (Get-UnhealthyDetailKey), otherwise starts it at 1; anything else (a different outcome, or no detail to compare) resets it.
                # -UnhealthyStreakStop 0 switches off the count only: the owner-only first occurrence stops the chain whatever N is.
                $rid = $(if ($receipt) { [IO.Path]::GetFileNameWithoutExtension($receipt) } else { "leg:$($leg.name)" })
                if ($outcome -ceq 'VENUE_UNHEALTHY' -and $detail) {
                    $key = Get-UnhealthyDetailKey $detail
                    if ($key -cne $streakKey) { $streakKey = $key; $streakIds.Clear() }
                    $streakRaw = $detail
                    $streakIds.Add($rid)
                } else { $streakKey = $null; $streakRaw = $null; $streakIds.Clear() }
                $ownerOnly = ($null -ne $streakKey) -and ($ownerOnlyDetails -ccontains $streakKey)
                if ($null -ne $streakKey -and ($ownerOnly -or ($UnhealthyStreakStop -gt 0 -and $streakIds.Count -ge $UnhealthyStreakStop))) {
                    $stopReason = 'VENUE_UNHEALTHY_STREAK'
                    if ($exitCode -eq 0 -or $exitCode -eq 7) { $exitCode = 8 }
                    $streakStop = [ordered]@{ detail = $streakRaw; key = $streakKey; n = $streakIds.Count; threshold = $UnhealthyStreakStop; ownerOnly = [bool]$ownerOnly; receipts = @($streakIds) }
                    L "CHAIN_STOP VENUE_UNHEALTHY_STREAK detail=$streakRaw n=$($streakIds.Count) threshold=$UnhealthyStreakStop receipts=$($streakIds -join ',')$(if ($ownerOnly) { ' ownerOnly=1 (a retry cannot clear it)' })$(if ($streakRaw -cne $streakKey) { " key=[$streakKey]" })"
                }
            }
            $ran = $true
        } finally {
            if (-not $released) {
                # r2 pass 5 A5: under a transcript stop, a release that throws (a claim file it cannot delete) is reported on the line, never thrown past the typed stop and
                # CHAIN_RESULT; every other path keeps the base behaviour
                if ($stopReason -cin @('TRANSCRIPT_PATH_REFUSED', 'DEADLINE')) {   # r7 (pass 12 A2): a decided DEADLINE stop (exit 3) too
                    $relResult = try { Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir } catch { "RELEASE_FAILED error=$($_.Exception.Message -replace '\s+', '_')" }
                    L "CLAIM_RELEASED leg=$($leg.name) result=$relResult"
                } else { L "CLAIM_RELEASED leg=$($leg.name) result=$(Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir)" }
            }
        }
        if (-not $ran) { break }
    }
    # r7 (r6 pass 11 A4 sibling): a pre-claim transcript refusal can stop the chain with a ticket KEPT across a GATE_BUSY under the claim; under a transcript stop this close is
    # best effort as the leg-starting one is (r2 pass 5 A5), so a ticket it cannot delete never costs the typed stop or CHAIN_RESULT. Every other path keeps the base behaviour.
    if ($stopReason -cin @('TRANSCRIPT_PATH_REFUSED', 'DEADLINE')) { try { Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-given-up' }   <# r7 (pass 12 A2): and a DEADLINE stop #> catch { Write-ChainDiag "ticket close failed for $($leg.name): $($_.Exception.Message -replace '\s+', ' ')" } }
    else { Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-given-up' }
    if ($ran) { Invoke-Supplementary $leg 'after-leg' }   # the Bachelor leg is done and its claim released; the cooldown below is unchanged and still runs in full
    if ($ran -and $legIndex -lt $plan.Count -and $null -eq $stopReason -and $CooldownSec -gt 0) {
        L "COOLDOWN ${CooldownSec} s (no claim held)"
        Start-Sleep -Seconds $CooldownSec
    }
}

$summary = [ordered]@{
    schema = 'mlv-app/venue-chain-result/v1'; venue = $Venue; runDir = $RunDir; startedUtc = $t0.ToString('o'); finishedUtc = [DateTime]::UtcNow.ToString('o')
    exitCode = $exitCode; stopReason = $stopReason; legs = @($results)
    ran = @($results | Where-Object { $_.status -ceq 'RAN' }).Count; failed = @($results | Where-Object { $_.status -ceq 'LEG_FAILED' }).Count; notRun = @($results | Where-Object { $_.status -ceq 'NOT_RUN' }).Count
    supplementary = @($suppResults)   # ultra-magnus runs and typed skips (header item 6): never counted in legs / ran / failed / notRun, never in exitCode
}
if ($streakStop) { $summary['unhealthyStop'] = $streakStop }
$resultLine = 'CHAIN_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 6)
if ($chainLogSafe) {   # (r1 adversary A2: never into a -ChainLog the identity guard did not clear; r2 adversary A1: and only through the identity-checked writer)
    $w = Write-VenueChainOutput -Path $chainLogFs -Text ($resultLine + [Environment]::NewLine) -Append -SpecKeys $chainSpecKeys
    if ($w.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT -ChainLog $($w.reason): CHAIN_RESULT goes to stdout only" }
    elseif ($w.state -cne 'WRITTEN' -and ($transcriptRefusal -or $script:transcriptRefusalSeen -or $script:suppEvidenceSeen -or $stopReason -cin @('TRANSCRIPT_PATH_REFUSED', 'DEADLINE'))) { Write-ChainDiag "the chain log '$ChainLog' was not writable ($($w.reason -replace '\s+', ' ')): CHAIN_RESULT goes to stdout only" }   # r1 pass 2 A3; r8 (pass 13 A1): a DEADLINE stop too
    elseif ($w.state -cne 'WRITTEN') { throw "the chain log '$ChainLog' could not be written: $($w.reason)" }
}
Write-Output $resultLine
Complete-VenueProcess -ExitCode $exitCode   # a share read abandoned at its timeout would otherwise keep this process alive until it ends
exit $exitCode
