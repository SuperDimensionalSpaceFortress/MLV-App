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
#   6. SUPPLEMENTARY LEGS (VENUE-UM-SUPPLEMENTARY-WHEN-BACHELOR-HELD-1; owner directive 2026-10-18: every playback chain ALSO runs its legs on ultra-magnus when that agent is idle).
#      Only a -Venue bachelor chain, ON by default, off with -NoSupplementary. The same leg is offered on ultra-magnus (role supplementary) (a) after each Bachelor leg ran, and (b) once a leg
#      has waited more than -SupplementaryHeldSec (1800), checked each time the wait loop comes round (queue/heat gate that returns GATE_BUSY, claim line) AND once more when a Bachelor pre-claim
#      or under-claim quiet probe ends VENUE_QUIET_UNKNOWN (under the claim: Bachelor's claim is released first), before the leg is stopped. COVERAGE LIMIT: one probe BLOCKS the loop, and a heavy-slot admission hold inside it can last up to -ProbeAdmissionWaitSec
#      (7200), so the held offer for an admission hold is made when that probe returns (at the latest at the admission ceiling), NOT at 30 minutes; a hold inside the leg child is offered after the leg. An offer needs: the spec's
#      criteria.supplementary block for the backend; ultra-magnus's own claim FREE and no live ticket (Get-VenueSupplementaryIdle, never a process scan); the build ALREADY staged in its
#      cache (the chain stages and builds nothing); the venue's claim taken (one shot, never waited on) and, UNDER it before any work, still no live ticket (else YIELDED_TO_TICKET:
#      released at once, so a waiter that queued meanwhile is served first); one quiet probe (-MaxWaitSec 0) QUIET or COOLDOWN_UNMET. Anything else is one typed
#      `SUPPLEMENTARY_SKIPPED leg=<n> trigger=<t> reason=<R>` line (NO_SUPPLEMENTARY_CRITERIA, BACKEND_NOT_IN_SPEC, SPEC_UNREADABLE, SPEC_CHANGED_AFTER_PLAN, SPEC_READ_TIMEOUT, CHAIN_STOPPED, DEADLINE_NEAR, UM_BUSY, YIELDED_TO_TICKET, UM_NOT_QUIET,
#      UM_SHARE_UNREACHABLE, UM_SHARE_UNKNOWN, UM_REMOTE_JOB_UNRESOLVED, BUILD_NOT_STAGED, SUPPLEMENTARY_ERROR) and the chain goes on. A run writes `LEG <n> SUPPLEMENTARY_RUN` then SUPPLEMENTARY_RAN | SUPPLEMENTARY_FAILED |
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
# stalls) / -TestPathLookupDelaySec (a path lookup before the spec read that stalls) are seams for the offline tests (tools/repo_hygiene/test_venue_chain_runner.py); production passes none.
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
    [Parameter(ParameterSetName = 'Chain')][int]$QuietMaxWaitSec = 600,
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
    [Parameter(ParameterSetName = 'Chain')][ValidateRange(0.0, 3600.0)][double]$TestPathLookupDelaySec = 0,
    [Parameter(ParameterSetName = 'Chain')][ValidateSet('', 'split', 'scripts', 'rundir', 'legspec')][string]$TestPathLookupSite = '',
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

# (VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1: a usage refusal after a path lookup was abandoned exits past its worker, as the chain's last line does)
# (r3, pass 5 A9: the line is best-effort, so a caller's disposed Console.Error never skips the exit past an abandoned worker)
function Stop-Usage([string]$Message) { try { [Console]::Error.WriteLine("CHAIN_USAGE $Message") } catch { }; Complete-VenueProcess -ExitCode 2; exit 2 }

$t0 = [DateTime]::UtcNow
$deadline = $(if ($DeadlineUtc) { [DateTimeOffset]::Parse($DeadlineUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime } else { $t0.AddHours(6) })
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (header, PLAN PREFLIGHT): the bounded read's cap, and $planDeadlineHit, set when -DeadlineUtc itself left no room for a read (or cut one short): the
# plan then falls through to the deadline guard in the leg loop (exit 3), never to a usage refusal and never to a probe.
$specReadCapSec = 120.0
$planDeadlineHit = $false
# VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1 (PR #1000 pass-6 A2, scalar part): every lookup of a caller-supplied path that runs BEFORE the bounded spec read (the comma split's
# Test-Path, the -QuietScript/-LegScript check, -RunDir's New-Item and Resolve-Path, each -LegSpec's Test-Path and Resolve-Path) ran synchronously, so a share that stopped
# answering consumed -DeadlineUtc before the spec read, the guard or any typed line. Each now runs on VenueChain.psm1's bounded worker (Invoke-VenueBoundedRead: given up on and
# abandoned, never joined, at its bound; Complete-VenueProcess exits past it) under the spec read's own bound (what is left before -DeadlineUtc less 2 s, under the 120 s cap) and
# its end. state OK (value) | FAILED (the lookup threw: error) | TIMEOUT (it used its whole cap while the deadline is further off: the typed `CHAIN_USAGE PATH_LOOKUP_TIMEOUT`,
# exit 2) | DEADLINE (the deadline was the bound and it ran out: $planDeadlineHit, the fall-through to exit 3 and CHAIN_RESULT, as a cut spec read). STICKY like Read-PlanSpec:
# once the deadline cut one, no later lookup starts. -TestPathLookupDelaySec is the offline seam (a lookup that stalls; -TestPathLookupSite names the one site that stalls,
# blank = every site); production passes neither.
# r1 adversary (adversary-fb729403.json): A2 the bound is measured from ONE sample (the stopwatch started before it) and its end, less the 2 s reserve, is the end of the wait
# AND of any answer acted on (-Clock/-EndSec on the wait; both ends on the answer: r2 A5/A6), so the worker's 1 s floor never grants more than the bound; A3 the WORKER holds both ends too and starts no path step
# (the seam's stall, each test, the creation, each resolution) once either has passed (a late worker is the deadline's, never FAILED); A1 the body is spliced into the worker's
# own text (no script block built at run time); A6 every path is made absolute HERE first (ConvertTo-ChainLookupPath: lexical, no I/O), so a drive-relative 'C:fx.json' keeps
# the caller's per-drive location, which a fresh worker runspace does not have, and no lookup depends on the worker's own location.
# r2 (r1 pass 3, adversary-e8d6b2e1.json): A2 the waiter's cut is STICKY and SHARED: $a.cut (one StrongBox both hold) is set by whichever side sees an end first (the waiter on
# its monotonic end OR the UTC end, the worker in Assert-LookupInTime), and the worker reads it before every step, so a wall clock the worker sees differently (stepped past the
# end and back) never lets it go on after the waiter gave it up; A7 the worker runs under the caller's $WhatIfPreference and $ConfirmPreference (a fresh runspace inherits
# neither); A1 a PSDrive that is not a native drive letter is handed to the worker as itself (its name, root and location: $a.drv), never rewritten to its root, so the
# provider's own answer (a path outside the drive's base is refused) is the one acted on.
# r3 (r2 pass 5, adversary-5c343786.json): A3 Assert-LookupInTime samples each clock ONCE and types the cut by those samples (a UTC end seen is 'utc'; a re-read after a wall
# clock pulse can no longer turn it into 'end'), and every writer of the shared cut (here, VenueChain.psm1's -CutState and Invoke-ChainPathLookup) records it under the table's
# lock, so a later 'end' never overwrites an earlier 'utc'; A2 the worker's own location and drive steps emit nothing (a caller default Set-Location:PassThru printed a PathInfo
# before the answer, which then read as no answer); A8 a caller drive's root is compared ordinally (a case-sensitive folder 'Temp' is not 'temp')
# r3 iteration 1 (adversary-b972e1fb.json): A2 the guard reads the shared cut LAST, after its clock samples, so the step it admits follows the newest cut read (the gap
# between that read and the call itself stays: no file system API takes a deadline; DISTINGUISHED as r1 pass 3 A6); A3 the drive replacement passes -WhatIf:$false and
# -Confirm:$false explicitly (a caller default Remove-PSDrive:WhatIf left the worker's own drive in place); A4 the worker runs under the caller's FileSystem provider home
# ($a.home), so '~' names the caller's home
$chainPathLookupHead = 'param($a) $ErrorActionPreference = ''Stop''; $WhatIfPreference = [bool]$a.whatIf; $ConfirmPreference = $a.confirm; if ($a.pdv) { $PSDefaultParameterValues = $a.pdv }; function Assert-LookupInTime { $utcPast = [DateTime]::UtcNow.Ticks -ge $a.endTicks; $monoPast = $a.clock.Elapsed.TotalSeconds -ge $a.clockEndSec; $seenCut = [bool]$a.cut.cut; if ($seenCut -or $utcPast -or $monoPast) { [Threading.Monitor]::Enter($a.cut.SyncRoot); try { if (-not $a.cut.by -and ($utcPast -or $monoPast)) { $a.cut.by = $(if ($utcPast) { ''utc'' } else { ''end'' }) }; $a.cut.cut = $true } finally { [Threading.Monitor]::Exit($a.cut.SyncRoot) }; throw [TimeoutException]::new(''the lookup end had passed; no further path was touched'') } }; try { if ($a.delayMs -gt 0) { [Threading.Thread]::Sleep([int]$a.delayMs) }; Assert-LookupInTime; if ($a.home) { (Get-PSProvider -PSProvider FileSystem).Home = [string]$a.home }; foreach ($d in $a.drv) { Assert-LookupInTime; $e = Get-PSDrive -LiteralName $d.n -ErrorAction Ignore; if ($e -and -not [string]::Equals($e.Root, $d.r, [StringComparison]::Ordinal)) { Assert-LookupInTime; $null = Remove-PSDrive -LiteralName $d.n -Force -WhatIf:$false -Confirm:$false; $e = $null }; if (-not $e) { Assert-LookupInTime; [void](New-PSDrive -Name $d.n -PSProvider FileSystem -Root $d.r -WhatIf:$false -Confirm:$false) }; if ($d.l) { Assert-LookupInTime; $null = Set-Location -LiteralPath ($d.n + '':\'' + $d.l) -PassThru:$false } }; if ($a.loc) { Assert-LookupInTime; $null = Set-Location -LiteralPath $a.loc -PassThru:$false }; Assert-LookupInTime; $v = @('
$chainPathLookupTail = '); [pscustomobject]@{ ok = $true; late = $false; value = $v; error = $null } } catch [TimeoutException] { [pscustomobject]@{ ok = $false; late = $true; value = @(); error = $_.Exception.Message } } catch { [pscustomobject]@{ ok = $false; late = $false; value = @(); error = ($_.Exception.Message -replace ''\s+'', '' '') } }'
function Test-ChainNativeDrive([object]$Drive) {
    # a native drive letter: a one-letter ASCII name whose root is that letter's own root (ordinal compares only: a culture-aware -eq reads 'Tem<U+00AD>p' as 'Temp')
    [string]$Drive.Name -cmatch '^[A-Za-z]\z' -and [string]::Equals([string]$Drive.Root, "$($Drive.Name):\", [StringComparison]::OrdinalIgnoreCase)
}
function ConvertTo-ChainLookupPath([string]$Path, [System.Collections.Generic.List[object]]$Drives = $null) {
    # the FileSystem path a caller's spelling names, made absolute against THIS session's locations (per drive). r2 adversary A1 (adversary-a1f24089.json): no provider path API
    # (one can auto-mount a drive letter the session does not hold yet and block on a dead volume): only the drives this session ALREADY holds (their root and per-drive
    # location, kept in memory) and string joins. A drive the session does not hold, a provider-qualified or another provider's path is handed to the bounded worker as given.
    # r2 A1 (r1 pass 3): only a NATIVE drive letter is rewritten (Test-ChainNativeDrive; the drive name matched ordinally, case-blind as PowerShell's drive names are). Any other
    # FileSystem PSDrive (Temp:, one of the caller's own) keeps its spelling, and its definition goes to the worker in -Drives, so its provider rules (a '..' past its root is
    # refused) still decide; a relative path on such a drive or on another provider's location keeps the caller's location ($a.loc, New-ChainLookupArgument).
    # r2 iteration 2 (adversary-4eb1a354.json A1): the drive is looked up BEFORE the fully-qualified shortcut, so 'Q:\x' on a caller's PSDrive named Q (no Q volume) still hands
    # its definition to the worker; only a UNC or other prefix-less fully qualified path skips it
    try {
        $m = [regex]::Match($Path, '^(?<d>[^\\/:]+):(?<r>(?!:).*)\z', [Text.RegularExpressions.RegexOptions]::Singleline)
        if (-not $m.Success -and ([IO.Path]::IsPathFullyQualified($Path) -or $Path -match '::')) { return $Path }
        $dr = $(if ($m.Success) { @($ExecutionContext.SessionState.Drive.GetAllForProvider('FileSystem') | Where-Object { [string]::Equals($_.Name, $m.Groups['d'].Value, [StringComparison]::OrdinalIgnoreCase) }) | Select-Object -First 1 }
            else { $ExecutionContext.SessionState.Drive.Current })
        if ($null -eq $dr) { return $Path }
        if ($dr.Provider.Name -cne 'FileSystem' -or -not (Test-ChainNativeDrive $dr)) {
            # (r3 iteration 1 A5: the drive's remembered location is replayed only for a drive-relative 'Q:x' spelling, the one path it decides; a rooted 'Q:\x' never needs
            # it, so a retired remembered folder never fails a valid rooted leaf. A relative path on the CURRENT drive keeps the caller's location through $a.loc.)
            if ($null -ne $Drives -and $dr.Provider.Name -ceq 'FileSystem') { $Drives.Add(@{ n = [string]$dr.Name; r = [string]$dr.Root; l = $(if ($m.Success -and $m.Groups['r'].Value -notmatch '^[\\/]') { [string]$dr.CurrentLocation } else { '' }) }) }
            return $Path
        }
        if ([IO.Path]::IsPathFullyQualified($Path)) { return $Path }
        # (r3, pass 5 A1: a home-relative '~\fx.json' keeps its PowerShell meaning, the provider's home, and is never joined to the location; the worker expands it)
        if (-not $m.Success -and $Path -match '^~(?:[\\/]|\z)') { return $Path }
        $rest = $(if ($m.Success) { $m.Groups['r'].Value } else { $Path })
        $base = $(if ($rest -match '^[\\/]') { $dr.Root } else { [IO.Path]::Join($dr.Root, $dr.CurrentLocation) })
        [IO.Path]::Join($base, $rest.TrimStart([char]'\', [char]'/'))
    } catch { $Path }
}
function New-ChainLookupArgument([string[]]$Paths) {
    # the lookup's argument: p = each path (ConvertTo-ChainLookupPath), drv = the non-native FileSystem drives they name, loc = the caller's location when a path stayed
    # relative to it (a relative path on a non-native drive or another provider's location), all read from memory
    $drv = [System.Collections.Generic.List[object]]::new()
    $p = @(foreach ($x in $Paths) { ConvertTo-ChainLookupPath $x $drv })
    $rel = @($p | Where-Object { -not [IO.Path]::IsPathFullyQualified([string]$_) -and [string]$_ -cnotmatch '^[^\\/:]+:' }).Count -gt 0
    # (r3 iteration 1 A4: home = the caller's FileSystem provider home, read from memory, which a '~' spelling names)
    $fsHome = try { [string]$ExecutionContext.SessionState.Provider.GetOne('FileSystem').Home } catch { '' }
    @{ p = $p; drv = @($drv); loc = $(if ($rel) { [string]$ExecutionContext.SessionState.Path.CurrentLocation.Path } else { '' }); home = $fsHome }
}
# r2 adversary A7: -TestPathLookupSite binds through ValidateSet's culture-aware, case-blind compare (U+00AD binds as ''), so it is mapped back to the set member it bound as
$pathLookupSite = @('', 'split', 'scripts', 'rundir', 'legspec') | Where-Object { [string]::Compare($TestPathLookupSite, $_, [StringComparison]::CurrentCultureIgnoreCase) -eq 0 } | Select-Object -First 1
function Invoke-ChainPathLookup([string]$Site, [string]$Body, [hashtable]$Argument) {
    if ($script:planDeadlineHit) { return [pscustomobject]@{ state = 'DEADLINE'; value = @(); error = $null; bound = 0.0 } }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    # (r2 A3, r1 pass 3: every input of the bound is passed, so no caller's $PSDefaultParameterValues can erase the 2 s reserve or widen the cap)
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $specReadCapSec -ReserveSec 2.0
    # (no room is no lookup, as Read-PlanSpec starts no read)
    if (-not ($bound -gt 0.0)) { $script:planDeadlineHit = $true; return [pscustomobject]@{ state = 'DEADLINE'; value = @(); error = $null; bound = $bound } }
    $endUtc = $deadline.AddSeconds(-2.0)
    $delayMs = $(if (-not $pathLookupSite -or $pathLookupSite -ceq $Site) { [int][Math]::Round($TestPathLookupDelaySec * 1000.0) } else { 0 })
    # r2 iteration 2 (adversary-4eb1a354.json): A2/A3 $cut is the helper's -CutState too (set AT the statement that observes an end, with what ended it); A8 the worker runs
    # under a copy of the caller's $PSDefaultParameterValues (as base's cmdlets did: a caller's New-Item:WhatIf default still holds)
    $cut = [hashtable]::Synchronized(@{ cut = $false; by = '' })
    $pdv = $(if ($null -ne $PSDefaultParameterValues -and $PSDefaultParameterValues.Count -gt 0) { $PSDefaultParameterValues.Clone() } else { $null })
    $a = @{ delayMs = $delayMs; endTicks = $endUtc.Ticks; clock = $clock; clockEndSec = $bound; cut = $cut; whatIf = [bool]$WhatIfPreference; confirm = $ConfirmPreference; pdv = $pdv } + $Argument
    # r2 adversary A6 / r2 A2 (r1 pass 3): the WAIT ends at the EARLIER of the monotonic end (-Clock/-EndSec, the bound from this one sample) and the UTC end (-EndUtc), so a
    # deadline crossing while the worker sleeps or blocks on a share ends the wait there, not at the 120 s cap. Whichever end the waiter gives up on, it sets the shared $cut
    # below before it decides, and the worker reads $cut before every step: the two can no longer see different ends.
    $q = & (Get-Module VenueChain) { param($t, $a, $s, $c, $n, $u, $k) Invoke-VenueBoundedRead -ScriptText $t -Argument $a -TimeoutSec $s -Clock $c -EndSec $n -EndIsBoundEnd -EndUtc $u -CutState $k } `
        ($chainPathLookupHead + $Body + $chainPathLookupTail) $a ([Math]::Max(1.0, $bound)) $clock $bound $endUtc $cut
    $r = @($q.value)
    $err = [string]$q.error
    # r3 iteration 1 (adversary-b972e1fb.json A1): ONE sample of each clock after the helper returned decides everything below (in time, which end was seen, TIMEOUT), so a
    # wall clock that recovers between two reads can no longer turn a UTC end seen here into 'end' and PATH_LOOKUP_TIMEOUT
    $sCut = [bool]$cut.cut; $sMono = $clock.Elapsed.TotalSeconds; $sUtcPast = ([DateTime]::UtcNow -ge $endUtc)
    if ($q.answered -and $r.Count -eq 1 -and $null -ne $r[0].PSObject.Properties['ok']) {
        # r2 adversary A5: an answer is acted on only while both ends still hold (and no side recorded a cut), checked here, after the helper returned it
        $inTime = (-not $sCut -and $sMono -lt $bound -and -not $sUtcPast)
        if ($r[0].ok -and $inTime) { return [pscustomobject]@{ state = 'OK'; value = @($r[0].value); error = $null; bound = $bound; clock = $clock; endUtc = $endUtc } }
        if (-not $r[0].ok -and -not $r[0].late -and $inTime) { return [pscustomobject]@{ state = 'FAILED'; value = @(); error = [string]$r[0].error; bound = $bound; clock = $clock; endUtc = $endUtc } }
        $err = $(if ($r[0].error) { [string]$r[0].error } else { 'the answer came after the lookup end' })
    }
    # r2 iteration 2 A14: no answer, while NO end was seen (by the helper or the worker) and both ends still hold, is the helper's own failure (the worker could not start):
    # FAILED with its error, never a deadline
    if (-not $q.answered -and -not $sCut -and $sMono -lt $bound -and -not $sUtcPast) { $cut.cut = $true; return [pscustomobject]@{ state = 'FAILED'; value = @(); error = "the lookup could not be run: $err"; bound = $bound; clock = $clock; endUtc = $endUtc } }
    # (an end seen only here, on an answer judged above; r3 pass 5 A3: under the cut's lock, as every writer of it, so it never overwrites a cause recorded first)
    [Threading.Monitor]::Enter($cut.SyncRoot)
    try { if (-not $cut.by) { $cut.by = $(if ($sUtcPast) { 'utc' } else { 'end' }) }; $cut.cut = $true } finally { [Threading.Monitor]::Exit($cut.SyncRoot) }   # (r2 A2: the worker starts no further path step)
    # r2 adversary A3 / r2 iteration 2 A3: TIMEOUT only when the cap WAS the bound and the end SEEN was the monotonic one ($cut.by, recorded where it was observed, never
    # re-sampled here); a UTC end seen first stays the deadline's. r3 (pass 5 A3): and the cap must really have run out on the lookup's own monotonic clock, which no wall
    # clock pulse can move: an 'end' recorded while the stopwatch is still under the bound is the deadline's too
    if ($bound -ge $specReadCapSec -and $cut.by -ceq 'end' -and $sMono -ge $bound) { return [pscustomobject]@{ state = 'TIMEOUT'; value = @(); error = $err; bound = $bound; clock = $clock; endUtc = $endUtc } }
    $script:planDeadlineHit = $true
    [pscustomobject]@{ state = 'DEADLINE'; value = @(); error = $err; bound = $bound }
}
function Confirm-ChainLookupInTime([object]$Lookup) {
    # r3 (r2 pass 5 A5): a lookup's answer (a path, a refusal, a failure, a cap timeout) decides something only while the deadline still holds WHERE it is used: a caller
    # descheduled between the lookup's return and its use finds the lookup the deadline's ($planDeadlineHit, the fall-through to exit 3). The monotonic end counts only when it
    # was the deadline's projection (a bound under the cap); a cap bound ends the wait, never the answer's use.
    if ($Lookup.state -ceq 'DEADLINE' -or $null -eq $Lookup.PSObject.Properties['endUtc']) { return $Lookup }
    if ([DateTime]::UtcNow -ge $Lookup.endUtc -or ($Lookup.bound -lt $specReadCapSec -and $Lookup.clock.Elapsed.TotalSeconds -ge $Lookup.bound)) {
        $script:planDeadlineHit = $true
        return [pscustomobject]@{ state = 'DEADLINE'; value = @(); error = 'the answer was used after the lookup end'; bound = $Lookup.bound }
    }
    $Lookup
}
function Stop-PathLookupTimeout([string]$What, [object]$Lookup) {
    Stop-Usage "PATH_LOOKUP_TIMEOUT $What could not be looked up within $([Math]::Round($Lookup.bound, 1)) s ($($Lookup.error)); no probe or claim is taken"
}

# `pwsh -File` passes an array argument as ONE string, so -LegSpec a.json,b.json and -GateLogPath x,y are split on commas (an entry that is itself an existing
# path is kept whole).
# VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1: only an entry with a comma is looked up (the lookup decided nothing for any other), through the bounded lookup. r1 adversary A5:
# one the deadline cut short was never decided, so it is reported as the caller spelled it (never as paths no list would name, and never dropped: a file named ',' would split
# into nothing) unless it has the shape of a list of files (r2: the expired-deadline plan of EFVLS r3 A9 keeps its two legs), and that plan runs nothing (exit 3)
# r2 A5 (r1 pass 3): an UNDECIDED entry is typed, never guessed silently: it is recorded in $undecidedEntries (parameter, entry, how the plan reports it), printed as
# `CHAIN_PLAN UNDECIDED_ENTRY` and carried in CHAIN_RESULT.undecidedEntries, so a literal file 'a.json,b.json' reported as two list legs is visibly a guess the deadline forced
# (the plan runs nothing either way). One that splits into nothing (',') is dropped when -LegSet names the legs (base's answer when no such file exists; that a file of that
# name exists, the only case base refused, is exactly what the deadline left unknown), so the plan ends DEADLINE (exit 3), never on a usage refusal it cannot prove.
$undecidedEntries = [System.Collections.Generic.List[object]]::new()
function Expand-PathList([string[]]$Items, [string]$Parameter = '-LegSpec') {
    foreach ($i in $Items) {
        if ([string]::IsNullOrWhiteSpace($i)) { continue }
        if ($i -notlike '*,*') { $i; continue }
        $q = Invoke-ChainPathLookup 'split' 'Assert-LookupInTime; Test-Path -LiteralPath $a.p[0]' (New-ChainLookupArgument @($i))
        $q = Confirm-ChainLookupInTime $q   # (r3 pass 5 A5: judged where it is used)
        if($q.state -ceq 'TIMEOUT') { Stop-PathLookupTimeout "'$i'" $q }
        if ($q.state -ceq 'FAILED') { throw $q.error }   # (r2 adversary A4: a lookup that threw keeps its failure, as base's Test-Path did; never a "missing" answer)
        $parts = @($i -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
        if ($q.state -ceq 'OK' -and [bool]@($q.value)[0]) { $i; continue }
        # (an undecided entry -- the deadline cut its lookup -- is split only when it has the shape of a pwsh -File list of files: two or more parts, each with the whole entry's
        # file extension, as 'a.json,b.json' does and 'C:\x\fx,comma.json' or ',' do not; otherwise it is kept whole. Either way that plan runs nothing.)
        if ($q.state -ceq 'DEADLINE') {
            $ext = [IO.Path]::GetExtension($i)
            $asList = -not ($parts.Count -lt 2 -or -not $ext -or @($parts | Where-Object { -not [string]::Equals([IO.Path]::GetExtension($_), $ext, [StringComparison]::OrdinalIgnoreCase) }).Count -gt 0)
            $dropped = ($parts.Count -eq 0 -and $Parameter -ceq '-LegSpec' -and [bool]$LegSet)
            $undecidedEntries.Add([ordered]@{ parameter = $Parameter; entry = $i; reportedAs = $(if ($dropped) { 'dropped' } elseif ($asList) { 'list' } else { 'whole' }); parts = @($parts) })
            if ($dropped) { continue }
            if (-not $asList) { $i; continue }
        }
        $parts
    }
}
$LegSpec = @(Expand-PathList $LegSpec '-LegSpec')
$GateLogPath = @(Expand-PathList $GateLogPath '-GateLogPath')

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

# r3 (r2 pass 5 A7): -QuietRateTable reads -GateLogPath, so a list the deadline left undecided (its comma lookup was cut, the parts only guessed) is never read: the typed
# QUIET_RATE_TABLE_NOT_RUN line and exit 3, the chain's own deadline outcome. Table and Status exit through Complete-VenueProcess, so an abandoned lookup worker never holds them.
if ($PSCmdlet.ParameterSetName -eq 'Table' -and $planDeadlineHit) {
    Write-Output ('QUIET_RATE_TABLE_NOT_RUN reason=DEADLINE undecidedEntries=' + (ConvertTo-Json -InputObject @($undecidedEntries) -Compress -Depth 4))   # (r3 iteration 1 A7: -InputObject keeps the array; -AsArray wrapped it twice)
    Complete-VenueProcess -ExitCode 3
    exit 3
}
if ($PSCmdlet.ParameterSetName -eq 'Table') {
    $now = $(if ($NowUtc) { [DateTimeOffset]::Parse($NowUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime } else { [DateTime]::UtcNow })
    $rt = Get-RateTable
    Write-Output "QUIET_RATE_SOURCES logs=$($rt.logs.Count)"
    Format-VenueQuietRateTable -Table $rt.table -Venue $Venue
    $w = Select-VenueQuietWindow -Table $rt.table -NowUtc $now -PreferRatePercent $PreferRatePercent -HorizonHours $WindowHorizonHours -MinProbes $MinWindowProbes
    Write-Output ('WINDOW_CHOICE=' + ($w | ConvertTo-Json -Compress))
    Complete-VenueProcess -ExitCode 0
    exit 0
}

if ($PSCmdlet.ParameterSetName -eq 'Status') {
    Format-VenueClaimStatus -Status (Get-VenueClaimStatus -Venue $Venue -ClaimDir $ClaimDir)
    Complete-VenueProcess -ExitCode 0
    exit 0
}

# ---------------------------------------------------------------- chain mode ----------------------------------------------------------------
# (r3, pass 5 A6: every join and split before the spec read is lexical, -Resolve:$false explicit, so a caller default Join-Path:Resolve or Split-Path:Resolve starts no provider
# lookup there, before the bounded check or after a deadline cut)
if (-not $QuietScript) { $QuietScript = Join-Path $here 'Wait-VenueQuiet.ps1' -Resolve:$false }
if (-not $LegScript) { $LegScript = Join-Path $here 'Invoke-VenueLeg.ps1' -Resolve:$false }
# (VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1: the script check and -RunDir's creation and resolution run on the bounded lookup; a lookup the deadline cut short leaves -RunDir as
# given, and the plan falls through to exit 3 writing no file there. r1 adversary A4: the FOLDER itself may exist by then, when the creation answered before the cut, exactly
# as base, which always created it before -DeadlineUtc was even read; the worker starts no creation or resolution once the end has passed)
# r2 A6 (r1 pass 3): the worker's last check (Assert-LookupInTime, which also reads the waiter's shared cut) sits immediately before New-Item; no user-mode check can close the
# instruction gap between that check and the call itself (no file system API takes a deadline), so a worker descheduled inside that gap can still create the folder after the
# end. That residual is base's own outcome (base created -RunDir unconditionally, before -DeadlineUtc was read), and the chain writes no file into it on the deadline route.
$sq = Invoke-ChainPathLookup 'scripts' 'for ($k = 0; $k -lt $a.p.Count; $k++) { Assert-LookupInTime; if (-not (Test-Path -LiteralPath $a.p[$k] -PathType Leaf)) { $k; break } }' (New-ChainLookupArgument @($QuietScript, $LegScript))
$sq = Confirm-ChainLookupInTime $sq   # (r3 pass 5 A5: judged where it is used)
if ($sq.state -ceq 'TIMEOUT') { Stop-PathLookupTimeout "the scripts '$QuietScript', '$LegScript'" $sq }
if ($sq.state -ceq 'FAILED') { throw $sq.error }
if ($sq.state -ceq 'OK' -and @($sq.value).Count -gt 0) { Stop-Usage "no script at '$(@($QuietScript, $LegScript)[[int]@($sq.value)[0]])'" }
if (($LegSpec.Count -gt 0) -eq [bool]$LegSet) { Stop-Usage 'name the legs with exactly one of -LegSpec <path>... or -LegSet <name>' }
$rq = Invoke-ChainPathLookup 'rundir' 'Assert-LookupInTime; New-Item -ItemType Directory -Force -Path $a.p[0] | Out-Null; Assert-LookupInTime; (Resolve-Path -LiteralPath $a.p[0]).Path' (New-ChainLookupArgument @($RunDir))
$rq = Confirm-ChainLookupInTime $rq   # (r3 pass 5 A5: judged where it is used)
if ($rq.state -ceq 'TIMEOUT') { Stop-PathLookupTimeout "-RunDir '$RunDir'" $rq }
if ($rq.state -ceq 'FAILED') { throw $rq.error }
if ($rq.state -ceq 'OK') { $RunDir = [string]@($rq.value)[0] }
# r2 A4 (r1 pass 3): a -RunDir the deadline left unresolved is joined as TEXT (no provider: Join-Path throws on a drive that does not exist, before CHAIN_RESULT); a resolved
# one keeps base's Join-Path
if (-not $ChainLog) { $ChainLog = $(if ($rq.state -ceq 'OK') { Join-Path $RunDir 'chain.log' -Resolve:$false } else { [IO.Path]::Join($RunDir, 'chain.log') }) }
$pwshExe = [Environment]::ProcessPath
# (r2 iteration 2 A5: an unresolved -RunDir names the purpose by text, never through a provider: 'NoSuchProvider::C:\run' made Split-Path throw before CHAIN_RESULT)
if (-not $Purpose) { $Purpose = "Invoke-VenueChain $(if ($rq.state -ceq 'OK') { Split-Path -Leaf $RunDir -Resolve:$false } else { [IO.Path]::GetFileName($RunDir.TrimEnd([char]'\', [char]'/')) })" }

function L([string]$Message) {
    $line = "$([DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')) $Message"
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r1 adversary A2): -ChainLog is written only once the identity guard proved it is no leg spec ($chainLogSafe); stdout always gets the line
    # r2 adversary A1 (r1 pass 3 A3): and every append goes through the identity-checked writer, so a -ChainLog name that became a link to a judged spec AFTER the guard is refused on
    # the handle the append would use (the spec is untouched; the log stops, stdout goes on). Any other write failure throws, as the append always did.
    if ($script:chainLogSafe) {
        $w = Write-VenueChainOutput -Path $script:chainLogFs -Text ($line + [Environment]::NewLine) -Append -SpecKeys $script:chainSpecKeys
        if ($w.state -ceq 'REFUSED') { $script:chainLogSafe = $false; Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT -ChainLog $($w.reason): the chain log is not written from here on" }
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

# ($specReadCapSec and $planDeadlineHit are set at the top, before the first path lookup: VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1)
function Read-PlanSpec([string]$Path) {
    # One bounded read of a planned spec (VenueLegSpecPreflight.psm1, the lease batch's read). state OK (bytes) | FAILED (error) | TIMEOUT (no answer within the cap while the deadline
    # was further off) | DEADLINE (the room before -DeadlineUtc, less 2 s, was the bound and it ran out)
    # r1 adversary A8: the read is also handed -DeadlineUtc itself (no read starts, and no answer is taken, at or after it), and a timeout is classified by the room left NOW: only a
    # read that used its whole cap while the deadline is still more than the reserve away is the typed SPEC_READ_TIMEOUT; any other is the deadline's (the fall-through).
    # r6 (adversary pass 8 A6): STICKY. Once the deadline has cut one planning read short, no later entry is read or judged (a wall clock stepped back would otherwise hand the next
    # read a fresh allowance and a usage refusal could pre-empt the recorded deadline): every later entry is the deadline's too, and the plan falls through to exit 3.
    if ($script:planDeadlineHit) { return [pscustomobject]@{ state = 'DEADLINE'; bytes = $null; error = $null; bound = 0.0; identity = '' } }
    $bound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec $specReadCapSec -ReserveSec 2.0   # (r2 A3 sibling: every input passed)
    $capBound = ($bound -ge $specReadCapSec)
    $planRead = Read-VenueLegSpecBytesWithin -Path $Path -BoundSec $bound -DelayMs ([int][Math]::Round($TestSpecReadDelaySec * 1000.0)) -NotAfterUtc $deadline
    if ($planRead.state -ceq 'TIMEOUT') {
        $roomNow = ($deadline - [DateTime]::UtcNow).TotalSeconds
        return [pscustomobject]@{ state = $(if ($capBound -and $roomNow -gt 2.0) { 'TIMEOUT' } else { 'DEADLINE' }); bytes = $null; error = $null; bound = $bound; identity = '' }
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
# (VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1 r2 adversary A2: once a path lookup hit the deadline, the set planner is not started: the plan is empty, and it ends DEADLINE below)
if ($LegSet -and -not $planDeadlineHit) {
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
        # VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1: the leaf tests and the resolution run on the bounded lookup (header of Invoke-ChainPathLookup); one the deadline cut short
        # leaves the entry as given, and Read-PlanSpec below (sticky) then starts no read: the plan falls through to exit 3 with CHAIN_RESULT
        # (r2 iteration 2 A6: the legs\ fallback is joined IN the worker, and only when the spec as given is no leaf, exactly when base evaluated it: a caller default such as
        # Join-Path:Resolve never throws for a spec base found directly, and nothing is joined once the deadline cut the plan)
        $lq = Invoke-ChainPathLookup 'legspec' 'Assert-LookupInTime; if (Test-Path -LiteralPath $a.p[0] -PathType Leaf) { Assert-LookupInTime; (Resolve-Path -LiteralPath $a.p[0]).Path } else { Assert-LookupInTime; $f = Join-Path $a.here ("legs\" + $a.ref); Assert-LookupInTime; if (Test-Path -LiteralPath $f -PathType Leaf) { Assert-LookupInTime; (Resolve-Path -LiteralPath $f).Path } }' ((New-ChainLookupArgument @($ref)) + @{ here = $here; ref = $ref })
        $lq = Confirm-ChainLookupInTime $lq   # (r3 pass 5 A5: judged where it is used)
        if ($lq.state -ceq 'TIMEOUT') { Stop-PathLookupTimeout "the leg spec '$ref'" $lq }
        if ($lq.state -ceq 'FAILED') { throw $lq.error }
        if ($lq.state -ceq 'OK' -and @($lq.value).Count -eq 0) { Stop-Usage "no leg spec at '$ref'" }
        $path = $(if ($lq.state -ceq 'OK') { [string]@($lq.value)[0] } else { $ref })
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

$chainLogSafe = $false
if (-not $planDeadlineHit) {
    $guardSpecs = [System.Collections.Generic.List[string]]::new()
    $guardSeen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($pe in $plan) { if ($guardSeen.Add([string]$pe.spec)) { $guardSpecs.Add([string]$pe.spec) } }
    $chainLogFs = Resolve-ChainOutputFsPath '-ChainLog' $ChainLog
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
    $gBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0 -ReserveSec 2.0   # (r2 A3 sibling: every input passed)
    $og = Get-VenueChainOutputRefusal -SpecPaths @($guardSpecs) -OutputFiles (@($chainLogFs) + $claimFiles) -OutputTopDirs $topDirs `
        -OutputTopPatterns $topPatterns -OutputDeepDirs (@((Join-Path $RunDir 'quiet')) + $ticketDirs) -BoundSec $gBound -NotAfterUtc $deadline `
        -JudgedKeys @($plan | ForEach-Object { [string]$_.specIdentity }) -JudgedPaths @($plan | ForEach-Object { [string]$_.spec })   # r4 pass 7 A4: compared in the pass
    if ($og.state -ceq 'TIMEOUT') {
        if ($gBound -lt 30.0 -or ($deadline - [DateTime]::UtcNow).TotalSeconds -le 2.0) { $planDeadlineHit = $true }   # the deadline's: the fall-through (exit 3), -ChainLog untouched
        else { Stop-Usage "SPEC_READ_TIMEOUT the leg specs cannot be told apart from the chain's outputs: $($og.reason); no probe or claim is taken" }
    } elseif ($og.state -cne 'OK') { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT $($og.reason); no probe or claim is taken on it" }
    else {
        # (r2 adversary pass 2 A4: the identities the census saw AND the identities whose bytes were judged, so a spec renamed aside and back is protected either way)
        $chainSpecKeys = [string[]]@(@($og.specKeys) + @($plan | ForEach-Object { [string]$_.specIdentity }) | Where-Object { $_ } | Sort-Object -Unique)
        $chainLogSafe = $true
    }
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

function Invoke-QuietProbe([string]$Name, [string]$Phase, [int]$MaxWaitSec, [string]$ProbeVenue = '', [int]$AdmissionWaitSec = 0) {
    # One Wait-VenueQuiet run. verdict: QUIET | COOLDOWN_UNMET | GATE_BUSY | GATE_UNREADABLE | HOST_MISMATCH | USAGE | VENUE_QUIET_UNKNOWN (not measured).
    # -ProbeVenue / -AdmissionWaitSec are used only by the supplementary (ultra-magnus) probe; the chain's own probes pass neither.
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
    $tx = Open-VenueChainOutput -Path $out -SpecKeys $script:chainSpecKeys
    if ($tx.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT $($tx.reason): the output was not written" }
    elseif ($tx.state -cne 'OPEN') { throw "'$out' could not be written: $($tx.reason)" }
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
    $r = Remove-VenueTicket -Ticket $script:ticket
    L "$Event leg=$LegName ticket=$($script:ticket.name) result=$r reason=$Why keeps=$($script:ticketKeeps)/$TicketKeepMax"
    $script:ticket = $null
    $script:ticketKeeps = 0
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
    $r = [ordered]@{ name = $Leg.name; spec = $Leg.spec; backend = $Leg.backend; venue = $suppVenue; role = 'supplementary'; trigger = $Trigger; status = $Status }
    foreach ($k in $Extra.Keys) { $r[$k] = $Extra[$k] }
    $suppResults.Add([pscustomobject]$r)
}

function Format-RemoteJobIds($Ids) { $v = @($Ids | ForEach-Object { if ($_) { $_ } else { 'UNUSABLE' } }); if ($v.Count -gt 0) { $v -join ',' } else { 'UNKNOWN' } }

function Write-SuppSkip([object]$Leg, [string]$Trigger, [string]$Reason, [string]$Detail, [bool]$Final) {
    Add-SuppResult $Leg $Trigger 'SKIPPED' @{ reason = $Reason; detail = $Detail }
    # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (r1 adversary A10): the offer's state is settled BEFORE the log line, and the line is best effort, so a -ChainLog that cannot be written
    # never adds a second (SUPPLEMENTARY_ERROR) row for the same offer nor escapes the wrapper
    $st = $suppState[$Leg.name]
    if ($Final) { $st.done = $true } else { $st.nextUtc = [DateTime]::UtcNow.AddSeconds($suppRetrySec) }
    $skipLine = "SUPPLEMENTARY_SKIPPED leg=$($Leg.name) trigger=$Trigger reason=$Reason venue=$suppVenue role=supplementary$(if ($Detail) { " detail=$Detail" })"
    try { L $skipLine } catch { Write-ChainDiag "$skipLine (chain log write failed: $($_.Exception.Message -replace '\s+', ' '))" }
}

function Invoke-SupplementaryCore([object]$Leg, [string]$Trigger) {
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
    $sBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0 -ReserveSec 2.0   # (r2 A3 sibling: every input passed)
    $sRead = Read-VenueLegSpecBytesWithin -Path ([string]$Leg.spec) -BoundSec $sBound -NotAfterUtc $deadline
    # (r1 adversary pass 3 A6: the bound that ran out names the timeout -- the full 30 s cap is SPEC_READ_TIMEOUT whatever room is left, a deadline-limited bound is DEADLINE_NEAR)
    if ($sRead.state -ceq 'TIMEOUT') {
        $remainSec = [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
        if ($sBound -lt 30.0) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec (the leg spec's re-read)" $false; return }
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
        $sq = Invoke-QuietProbe $Leg.name "um-suppl-$Trigger" 0 $suppVenue $suppProbeAdmissionSec
        L "SUPPLEMENTARY_PROBE leg=$($Leg.name) venue=$suppVenue exit=$($sq.code) verdict=$($sq.verdict) mean=$(Format-Mean $sq.mean)$(if ($sq.reason) { " reason=$($sq.reason)" })"
        if ($sq.verdict -cnotin @('QUIET', 'COOLDOWN_UNMET')) { Write-SuppSkip $Leg $Trigger 'UM_NOT_QUIET' "verdict=$($sq.verdict) mean=$(Format-Mean $sq.mean)$(if ($sq.reason) { " reason=$($sq.reason)" })" $false; return }
        $capSec = [Math]::Min($SupplementaryMaxSec, [int][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))
        if ($TestSupplementaryCapSec -gt 0) { $capSec = $TestSupplementaryCapSec }   # offline test seam only (header): production passes none
        if ($capSec -lt 60 -and $TestSupplementaryCapSec -eq 0) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$capSec after the probe" $false; return }
        $sOut = Join-Path $RunDir "leg-$($Leg.name)-ultra-magnus-supplementary.out.txt"
        $sArgs = @('-NoProfile', '-NonInteractive', '-File', $LegScript, '-Venue', $suppVenue, '-LegSpec', $Leg.spec, '-SourceCommit', $SourceCommit, '-BuildManifestSha256', $built.sha256)
        if ($Leg.backend) { $sArgs += @('-Backend', $Leg.backend) }
        $sArgs += @('-ExpectSpecSha256', [string]$Leg.specSha256)   # DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1: the supplementary child runs the planned bytes or nothing
        if ($SheetCopyDir) { $sArgs += @('-SheetCopyDir', $SheetCopyDir) }
        L "LEG $($Leg.name) SUPPLEMENTARY_RUN venue=$suppVenue role=supplementary trigger=$Trigger quietVerdict=$($sq.verdict) quietMean=$(Format-Mean $sq.mean) capSec=$capSec umManifestSha256=$($built.sha256) spec=$($Leg.spec) backend=$(if ($Leg.backend) { $Leg.backend } else { 'spec' })"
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
        try { Write-ChainFile $sOut ($sr.stdout + $(if ($sr.stderr) { "`n--- stderr ---`n$($sr.stderr)" } else { '' })) } catch { Write-ChainDiag "supplementary transcript write failed for $($Leg.name): $($_.Exception.Message -replace '\s+', ' ')" }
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
    } finally { L "SUPPLEMENTARY_CLAIM_RELEASED leg=$($Leg.name) venue=$suppVenue result=$(Release-VenueClaim -Venue $suppVenue -Nonce $req.claim.nonce -ClaimDir $ClaimDir)" }
}

function Invoke-Supplementary([object]$Leg, [string]$Trigger) {
    if (-not $suppEnabled) { return }
    try { Invoke-SupplementaryCore $Leg $Trigger }
    catch {
        if (-not $suppState.ContainsKey($Leg.name)) { $suppState[$Leg.name] = @{ done = $false; nextUtc = [DateTime]::MinValue } }
        Write-SuppSkip $Leg $Trigger 'SUPPLEMENTARY_ERROR' ($_.Exception.Message -replace '\s+', ' ') $true
    }
}

# VENUE-CHAIN-SCALAR-PATH-BOUNDED-RESOLVE-1 r2 adversary A2: a plan the deadline already ended reads nothing more before its typed end: no gate log is read for the rate table
# (no leg can wait for a window), and a plan the deadline left unread (the set planner was not started) still ends DEADLINE, exit 3, with CHAIN_RESULT
if ($planDeadlineHit -and $plan.Count -eq 0) { $stopReason = 'DEADLINE'; $exitCode = 3; L "CHAIN_PLAN NOT_READ DEADLINE reason=deadline-before-plan legSet=$LegSet" }
# (r2 A5: each entry the deadline left undecided, typed, before CHAIN_START; CHAIN_RESULT.undecidedEntries carries the same records)
foreach ($u in $undecidedEntries) { L "CHAIN_PLAN UNDECIDED_ENTRY parameter=$($u.parameter) reportedAs=$($u.reportedAs) parts=$(@($u.parts).Count) entry=$(ConvertTo-Json -Compress -InputObject ([string]$u.entry)) reason=deadline-cut-the-lookup" }   # (iteration 2 A13: JSON-quoted, one physical line)
$rateTable = $null
if ($PreferQuietWindows -and -not $planDeadlineHit) {
    $rt = Get-RateTable
    $rateTable = $rt.table
    L "QUIET_RATE_TABLE logs=$($rt.logs.Count) hours=$(@($rateTable).Count) (for -PreferQuietWindows)"
}
# (r2 A4: on the deadline route the claim path was never resolved before this line; one that cannot be named (-ClaimDir on a drive that does not exist) is printed as such,
# never thrown before CHAIN_RESULT. Every other route resolved it in the output guard first, so nothing changes there.)
# (r2 iteration 2 A5: on the deadline route it is not resolved at all -- no Join-Path, no git child for the default folder, nothing a stalled share could hold)
$chainStartClaim = $(if ($planDeadlineHit) { "NOT_RESOLVED(deadline)$(if ($ClaimDir) { " claimDir='$ClaimDir'" })" } else { Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir })
L "CHAIN_START venue=$Venue legs=$($plan.Count) runDir=$RunDir claim=$chainStartClaim deadline=$($deadline.ToString('o')) onUnknown=$OnUnknown threshold=$ThresholdPercent quietMaxWaitSec=$QuietMaxWaitSec preferQuietWindows=$([bool]$PreferQuietWindows) pid=$PID quietScript=$QuietScript legScript=$LegScript supplementary=$([bool]$suppEnabled) supplementaryHeldSec=$SupplementaryHeldSec supplementaryMaxSec=$SupplementaryMaxSec"

$legIndex = 0
foreach ($leg in $plan) {
    $legIndex++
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
        L "QUIET leg=$($leg.name) phase=pre-claim exit=$($pre.code) verdict=$($pre.verdict) mean=$(Format-Mean $pre.mean) waitedSec=$($pre.waitedSec)$(if ($pre.reason) { " reason=$($pre.reason)" }) (no claim held)"
        if ($pre.verdict -ceq 'USAGE') { $stopReason = 'USAGE'; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = 'USAGE'; reason = 'wait-venuequiet-usage' }; L "LEG $($leg.name) NOT_RUN USAGE reason=wait-venuequiet-usage"; break }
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
            $re = Invoke-QuietProbe $leg.name 'under-claim' 0
            if ($re.foreignFloor) { $legReFF = $true; $legReFFLine = $re.foreignFloorLine }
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
            Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-starting'
            if ($re.verdict -ceq 'USAGE') { $stopReason = 'USAGE'; $exitCode = 2; Add-Result $leg 'NOT_RUN' @{ verdict = 'USAGE'; reason = 'phase=under-claim' }; L "LEG $($leg.name) NOT_RUN USAGE phase=under-claim"; break }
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
            $lArgs = @('-NoProfile', '-NonInteractive', '-File', $LegScript, '-Venue', $Venue, '-LegSpec', $leg.spec, '-SourceCommit', $SourceCommit, '-BuildManifestSha256', $BuildManifestSha256)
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
            $legCaptured = @(& $pwshExe @lArgs 2>&1)
            $legCode = $LASTEXITCODE
            $legLines = @($legCaptured | ForEach-Object { [string]$_ })
            $legStdoutLines = @($legCaptured | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] } | ForEach-Object { [string]$_ })
            # (r2, adversary pass 1 A2: the operator's copy is written best-effort; a write failure never costs the refusal, exit 7, CHAIN_RESULT or the next leg)
            try { Write-ChainFile $out (($legLines | ForEach-Object { $_ + [Environment]::NewLine }) -join '') } catch { Write-ChainDiag "leg transcript write failed for $($leg.name): $($_.Exception.Message -replace '\s+', ' ')" }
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
            if (-not $released) { L "CLAIM_RELEASED leg=$($leg.name) result=$(Release-VenueClaim -Venue $Venue -Nonce $claim.nonce -ClaimDir $ClaimDir)" }
        }
        if (-not $ran) { break }
    }
    Close-LegTicket $leg.name 'TICKET_ENDED' 'leg-given-up'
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
if ($undecidedEntries.Count -gt 0) { $summary['undecidedEntries'] = @($undecidedEntries) }   # (r2 A5: present only when the deadline left an entry undecided)
$resultLine = 'CHAIN_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 6)
if ($chainLogSafe) {   # (r1 adversary A2: never into a -ChainLog the identity guard did not clear; r2 adversary A1: and only through the identity-checked writer)
    $w = Write-VenueChainOutput -Path $chainLogFs -Text ($resultLine + [Environment]::NewLine) -Append -SpecKeys $chainSpecKeys
    if ($w.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT -ChainLog $($w.reason): CHAIN_RESULT goes to stdout only" }
    elseif ($w.state -cne 'WRITTEN') { throw "the chain log '$ChainLog' could not be written: $($w.reason)" }
}
Write-Output $resultLine
Complete-VenueProcess -ExitCode $exitCode   # a share read abandoned at its timeout would otherwise keep this process alive until it ends
exit $exitCode
