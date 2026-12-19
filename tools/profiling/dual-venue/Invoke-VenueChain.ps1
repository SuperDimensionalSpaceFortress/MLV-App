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
#      UM_SHARE_UNREACHABLE, UM_SHARE_UNKNOWN, UM_REMOTE_JOB_UNRESOLVED, BUILD_NOT_STAGED, NOT_CENSUSED, SUPPLEMENTARY_ERROR) and the chain goes on. A run writes `LEG <n> SUPPLEMENTARY_RUN` then SUPPLEMENTARY_RAN | SUPPLEMENTARY_FAILED |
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
# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r8 (adversary pass 16 A2 on cf9a7d16): dot-sourced, this script's scope IS its caller's, so the $PSDefaultParameterValues reset below
# cleared the caller's own table, and under a caller's ReadOnly table it was a terminating variable-write error before the mode's typed result (as were the preference
# assignments next). A dot-sourced run is refused here, before the script BODY assigns any variable, as Invoke-VenueStageChain.ps1 refuses one (no cmdlet, so no caller default
# reaches it). Run in process with `&`, the script's scope is its own: an AllScope (or AllScope and ReadOnly) caller table is shadowed there and the caller's table is untouched
# (PowerShell 7.6.11, test_venue_chain_runner.py r8 p16 A2 controls).
# r9 (adversary pass 19 A2, the boundary this check cannot move): PowerShell's parameter binder runs BEFORE the first statement of the body, and dot-sourced it writes the
# bound parameters and their defaults (-Venue, -Repeats 1, ...) into the caller's scope; a ReadOnly caller variable of a parameter's name fails inside that binding, so no
# typed refusal can print for it. No in-script check can come earlier than the binder. The supported calls are `&` and `pwsh -File` (Invoke-VenueStageChain.ps1 documents
# the same limit); the guard only keeps the body (the defaults-table reset, the preferences) off the caller's scope.
if ([string]::Equals([string]$MyInvocation.InvocationName, '.', [StringComparison]::Ordinal)) {
    [Console]::Error.WriteLine("CHAIN_USAGE DOT_SOURCED Invoke-VenueChain.ps1 was dot-sourced, so its variables would be its caller's (the caller's `$PSDefaultParameterValues would be cleared); run it with & or pwsh -File; no probe or claim is taken")
    exit 2
}
$ErrorActionPreference = 'Stop'
# DV-PLANNED-SPEC-HASH-BIND-CHAIN-BATCH-1 r2 (adversary A3): a caller's $PSNativeCommandUseErrorActionPreference = $true is inherited by `& script`, and with Stop it turns a
# leg's or quiet probe's documented non-zero exit (a spec refusal, exit 6) into a terminating error before the typed result and the next leg. The raw launches below read
# $LASTEXITCODE themselves, as Invoke-VenueLeg's matrix walk does.
$PSNativeCommandUseErrorActionPreference = $false
# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r3 (adversary pass 5 A3 on 91cbc8d2): `& Invoke-VenueChain.ps1` also inherits its caller's $PSDefaultParameterValues, and a caller's
# 'Select-Object:Skip' = 1 emptied every `... | Select-Object -First 1` here (-Backend cpu was BAD_BACKEND; a quiet probe's verdict line read as none). This script's cmdlets
# take no caller default: an empty table in the script scope shadows the caller's.
# r3 (adversary pass 7 A2 on 3ed29590): the table also binds THIS script's parameters before its body runs ('Invoke-VenueChain.ps1:NoSupplementary' = $true), which no
# reset can undo. A caller default that names one of its parameters is refused before anything runs (plain loops: no cmdlet reads the table here).
# r3 (adversary pass 8 A1-A3 on 4b65f4f9): the parameter part is a WILDCARD ('*:NoSupp*'), the command part may be an ALIAS of this script ('VC:NoSupplementary'), and
# a script-block default can set Disabled while it binds, so the refusal reads neither the command part nor Disabled: an entry whose parameter pattern matches any
# parameter of this script, or an alias of one, is refused (fail closed). PowerShell's common parameters (-ErrorAction, -Verbose, ...) are not this script's to refuse.
# r5 (adversary pass 9 A1 on f9f3ea3a): a script-block default runs WHILE the binder applies it, so it can empty the table it came from
# ('Invoke-VenueChain.ps1:NoSupplementary' = { Clear-Variable -Name PSDefaultParameterValues -Scope Global; $true }) and the scan below then reads nothing although
# -NoSupplementary is bound. The binder's OWN record of what it bound from defaults (BoundDefaultParameters of the parameter binder of THIS script's command processor,
# proved by its Command being $PSCmdlet; names resolved from aliases) is read first, before any command runs: a name in it that is not a common parameter is refused, and a
# record that cannot be read is refused too (fail closed: an unread record is never "no default").
$dBound = $null
try {
    $dBf = [Reflection.BindingFlags]'Instance,NonPublic,Public'
    $dCtx = [System.Management.Automation.EngineIntrinsics].GetField('_context', $dBf).GetValue($ExecutionContext)
    $dProc = $dCtx.GetType().GetProperty('CurrentCommandProcessor', $dBf).GetValue($dCtx)
    if ([object]::ReferenceEquals($dProc.GetType().GetProperty('Command', $dBf).GetValue($dProc), $PSCmdlet)) {
        $dCtl = $dProc.GetType().GetProperty('CmdletParameterBinderController', $dBf).GetValue($dProc)
        $dRaw = $dCtl.GetType().GetProperty('BoundDefaultParameters', $dBf).GetValue($dCtl)
        if ($null -ne $dRaw) { $dBound = [string[]]@($dRaw) }
    }
} catch { $dBound = $null }
if ($null -eq $dBound) {
    [Console]::Error.WriteLine("CHAIN_USAGE CALLER_DEFAULT_UNVERIFIABLE the binder's record of the parameters bound from `$PSDefaultParameterValues could not be read on PowerShell $($PSVersionTable.PSVersion), so a caller default cannot be ruled out; no probe or claim is taken")
    exit 2
}
$dBoundCommon = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($cp in @([System.Management.Automation.Cmdlet]::CommonParameters) + @([System.Management.Automation.Cmdlet]::OptionalCommonParameters)) { [void]$dBoundCommon.Add([string]$cp) }
foreach ($dName in $dBound) {
    if (-not $dBoundCommon.Contains($dName)) {
        [Console]::Error.WriteLine("CHAIN_USAGE CALLER_DEFAULT a caller's `$PSDefaultParameterValues entry bound this script's -$dName (the binder's own record; the entry may have removed itself); pass it explicitly and remove the entry; no probe or claim is taken")
        exit 2
    }
}
# r5 (adversary pass 10 A1 on c3436b27): a permitted common parameter's default may REMOVE the table while it binds ({ Remove-Variable -Name PSDefaultParameterValues
# -Scope Global; $false }), and under a caller's Set-StrictMode a reference to the removed variable throws before the mode body. The table is read through the session
# state API (no cmdlet, no variable reference), so a removed table is no table.
$dTable = $ExecutionContext.SessionState.PSVariable.GetValue('PSDefaultParameterValues')
if ($null -ne $dTable) {
    $dCommon = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($cp in @([System.Management.Automation.Cmdlet]::CommonParameters) + @([System.Management.Automation.Cmdlet]::OptionalCommonParameters)) { [void]$dCommon.Add([string]$cp) }
    $dOwn = [System.Collections.Generic.List[string]]::new()
    foreach ($pm in @($MyInvocation.MyCommand.Parameters.Values)) {
        if ($dCommon.Contains([string]$pm.Name)) { continue }
        $dOwn.Add([string]$pm.Name)
        foreach ($pa in @($pm.Aliases)) { $dOwn.Add([string]$pa) }
    }
    # r4 (self-review of 8d97a666): PowerShell's key parser strips quotes (' " and the typographic ones) and the whitespace inside them from both parts, and a quoted
    # command part may itself hold ':' ("'Invoke-VenueChain.ps[1:]':NoSupplementary" binds), so "*:'NoSupplementary'" and "*:' NS'" bound while a split at the first ':'
    # kept the quotes and matched nothing. The parameter part is the text after SOME ':' of the key: every such remainder, trimmed of whitespace and of every quote kind
    # at both ends, is a candidate, and one that matches (or is not a valid wildcard pattern) refuses. A superset of PowerShell's reading, so it fails closed.
    # r7 (adversary pass 14 A1 on aa2f71e2): that superset also read candidates PowerShell never reads: "'Invoke-VenueChain.ps[1:[]':Verbose" (the binder sets only the
    # common -Verbose) gave "[]':Verbose", an invalid wildcard counted as a match, so a valid caller default was refused. A key PowerShell's own key parser reads
    # (System.Management.Automation.DefaultParameterDictionary.CheckKeyIsValid, the function the binder and the table use, on the key and on the key trimmed, as the
    # binder trims it) has exactly the parameter part that parser returns. Only a key it cannot read, or a host without it, falls back to the superset, which fails closed.
    $dTrim = [char[]]@([char]0x27, [char]0x22, [char]0x2018, [char]0x2019, [char]0x201A, [char]0x201B, [char]0x201C, [char]0x201D, [char]0x201E)
    $dParse = $null
    try { $dParse = [System.Management.Automation.DefaultParameterDictionary].GetMethod('CheckKeyIsValid', [Reflection.BindingFlags]'Static,NonPublic') } catch { $dParse = $null }
    foreach ($dk in @($dTable.Keys)) {
        $dKey = [string]$dk
        $dCands = [System.Collections.Generic.List[string]]::new()
        if ($null -ne $dParse) {
            foreach ($dForm in @($dKey, $dKey.Trim())) {
                $dArgs = [object[]]@($dForm, $null, $null)
                $dOk = $false
                try { $dOk = [bool]$dParse.Invoke($null, $dArgs) } catch { $dOk = $false }
                if ($dOk -and $null -ne $dArgs[2]) { $dCands.Add([string]$dArgs[2]) }
            }
        }
        if ($dCands.Count -eq 0) {
            for ($dAt = $dKey.IndexOf([char]':'); $dAt -ge 0; $dAt = $dKey.IndexOf([char]':', $dAt + 1)) {
                $dParam = $dKey.Substring($dAt + 1)
                $dPrev = $null
                while ($dPrev -cne $dParam) { $dPrev = $dParam; $dParam = $dParam.Trim().Trim($dTrim) }
                $dCands.Add($dParam)
            }
        }
        foreach ($dParam in $dCands) {
            if ($dParam.Length -eq 0) { continue }
            foreach ($pn in $dOwn) {
                $dHit = $true
                try { $dHit = ($pn -like $dParam) } catch { $dHit = $true }
                if ($dHit) {
                    [Console]::Error.WriteLine("CHAIN_USAGE CALLER_DEFAULT the caller's `$PSDefaultParameterValues entry '$dk' can set this script's -$pn; pass it explicitly and remove the entry; no probe or claim is taken")
                    exit 2
                }
            }
        }
    }
}
$PSDefaultParameterValues = @{}
$here = $PSScriptRoot
# (r12 adversary pass 25 A2 on e05110b3: the module whose helper is proved below is imported from the SAME path the proof combines, never through Join-Path by name: a
# caller's alias of it loaded a mirror, the proof refused it and every eligible offer read VENUE_HELPER_MISSING. r12 pass 26 A3 on 7979cc29: nor through Import-Module by
# name, which a caller's alias answered the same way; it is a CmdletInfo object invoked as an object)
$vcImportModule = [System.Management.Automation.CmdletInfo]::new('Import-Module', [Microsoft.PowerShell.Commands.ImportModuleCommand])
& $vcImportModule ([IO.Path]::Combine($here, 'VenueChain.psm1')) -Force -DisableNameChecking
# r14 (adversary pass 29 A1 on 2dc020a0): the parser the plan's legId and the output census read each planned text with, a cmdlet OBJECT (no command lookup, so no caller's
# alias of ConvertFrom-Json answers the census while the proved offer helper and the child read the bytes themselves). Its type lives in an assembly pwsh loads lazily,
# so the assembly is loaded by its name first (VenueChain.psm1 r12).
$vcConvertFromJson = [System.Management.Automation.CmdletInfo]::new('ConvertFrom-Json', [System.Reflection.Assembly]::Load('Microsoft.PowerShell.Commands.Utility').GetType('Microsoft.PowerShell.Commands.ConvertFromJsonCommand', $true))
# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r9 (adversary pass 19 A1 on 487a4515): the offer helper is the function object of THIS import (the loaded VenueChain module whose file is
# the one just imported), read from that module's own function drive (functions only, never an alias), and every offer decision calls that object: a caller's global alias
# of the name outranks every function in command lookup, so by name it answered the census and the launch separately (eligible, ineligible, eligible). $null when no such
# function was brought (a sibling from another revision): each decision then throws VENUE_HELPER_MISSING, which the census reads as "never offered" (r10 pass 21 A2) and
# the run-time offer as one typed SUPPLEMENTARY_ERROR skip. (The fixtures derive a runner's sibling modules from the import line above, venue_fixture_modules.py, which reads its [IO.Path]::Combine form too.)
$suppSkipCommand = $null
$suppRoomCommand = $null
# (r12 adversary pass 24 A1/A2 on 5ac93861: the path is [IO.Path]::Combine and Get-Module is a CmdletInfo object invoked as an object, never a command name a caller can
# alias: a qualified name such as 'Microsoft.PowerShell.Core\Get-Module' is aliasable too)
$vcPath = [IO.Path]::Combine($here, 'VenueChain.psm1')
$vcLoaded = & ([System.Management.Automation.CmdletInfo]::new('Get-Module', [Microsoft.PowerShell.Commands.GetModuleCommand])) -Name VenueChain
foreach ($vcM in @($vcLoaded)) {
    if ($null -ne $vcM -and [string]::Equals([string]$vcM.Path, $vcPath, [StringComparison]::OrdinalIgnoreCase)) {
        # (pass 20 A2 on 7748bfd4: the module's function drive falls through to the GLOBAL scope when the module has no such function, so a caller's global function of the
        # name was captured from a sibling without the helper; only a function OF this module object is accepted)
        $vcFn = & $vcM { ${function:Get-VenueSupplementarySpecSkip} }
        if ($null -ne $vcFn -and [object]::ReferenceEquals($vcFn.Module, $vcM)) { $suppSkipCommand = $vcFn }
        # (r12 pass 26 A4: the offer's admission-floor rule, the same proved-object read)
        $vcFn = & $vcM { ${function:Test-VenueSupplementaryRoom} }
        if ($null -ne $vcFn -and [object]::ReferenceEquals($vcFn.Module, $vcM)) { $suppRoomCommand = $vcFn }
    }
}
# VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the leg-spec preflight shared with Invoke-VenueLeaseBatch.ps1 (bounded read, the leg's refusals, the output identity guard)
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking
# VENUE-LEASE-BATCH-TIMEDOUT-KILLCONFIRMED-1 r2: the bounded supplementary child's warm-up (Invoke-VenueBoundedProcess, below), as the lease batch runner does: the job type's background
# compile starts here and DualVenueRunner.psm1 is held, so the child starts suspended in its job and its lease-end kill is proved by the job, long before the first leg
[void](& (Get-Module VenueChain) { Initialize-VenueBoundedJobType })

function Stop-Usage([string]$Message) { [Console]::Error.WriteLine("CHAIN_USAGE $Message"); exit 2 }

# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A2 on a08e84db): ValidateSet admits -Backend CPU but keeps the caller's spelling, which every leg child then wrote into its receipt
# verbatim (subject.backend CPU), and the receipt validator compares backends ordinally (DualVenueRunner.psm1 LEG_SPEC_MISMATCH): a run that can never be valid evidence. The backend
# is the set's own spelling from here on (the comparison the leg's -notin and the lease batch's Test-LegUnpacedCpu use), so CPU plans, runs and records exactly as cpu does.
if ($Backend) {
    # r3 (adversary pass 5 A3 on 91cbc8d2): a plain foreach, never a pipeline: `& Invoke-VenueChain.ps1` inherits its caller's $PSDefaultParameterValues, and a caller's
    # 'Select-Object:Skip' = 1 made `... | Select-Object -First 1` return nothing, so -Backend cpu was refused as BAD_BACKEND
    $canonBackend = $null
    foreach ($cb in @('cuda', 'cpu')) { if ($cb -eq $Backend) { $canonBackend = $cb; break } }
    if ($null -eq $canonBackend) { Stop-Usage "BAD_BACKEND -Backend '$Backend' is not one of cuda, cpu; no probe or claim is taken" }
    $Backend = [string]$canonBackend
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
# r14 (adversary pass 29 A1 sweep): the planned text the offer decision AND the census read is decoded by this script's function OBJECT, never by name (a caller's alias
# of Get-PlanSpecText outranks the function and answered both with text the child never reads)
$planSpecTextFn = ${function:Get-PlanSpecText}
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
        # VENUE-CHAIN-SUPP-BACKEND-CASE-1 r3 (adversary pass 7 A1 on 3ed29590): the set planner selects cells with a culture-aware match, so a cell keeps the SPEC's spelling
        # ("c" + U+00AD + "pu") under -Backend CPU and was offered, censused and launched under it. An explicit backend is the canonical one everywhere from here on.
        if ($Backend) { $e = [pscustomobject]@{ seq = $e.seq; legId = $e.legId; specPath = $e.specPath; specSha256 = $e.specSha256; backend = $Backend } }
        # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1 (EFVLS r3 A8, r1 A2, as the lease batch's -LegSet route): one bounded read of the entry's path; its bytes must be the ones the planner
        # judged (SPEC_CHANGED_AFTER_PREFLIGHT otherwise), and they must pass the leg's own refusals before any probe or claim. Their text is kept for the supplementary offer (A5).
        $eRead = Read-PlanSpec ([string]$e.specPath)
        if ($eRead.state -ceq 'TIMEOUT') { Stop-Usage "SPEC_READ_TIMEOUT '$($e.specPath)' cannot be run: the leg spec could not be read within $([Math]::Round($eRead.bound, 1)) s (planned_sha256=$($e.specSha256)); no probe or claim is taken on it" }
        if ($eRead.state -ceq 'FAILED') { Stop-Usage "LEG_SPEC_UNREADABLE '$($e.specPath)' could not be read after the leg-set planner judged it ($($eRead.error -replace '\s+', ' ')) (planned_sha256=$($e.specSha256))" }
        $eText = ''
        if ($eRead.state -ceq 'OK') {
            $eSha = Get-VenueLegSpecSha256 -Bytes ([byte[]]$eRead.bytes)
            if ($eSha -cne [string]$e.specSha256) { Stop-Usage "SPEC_CHANGED_AFTER_PREFLIGHT '$($e.specPath)' cannot be run: the leg spec read as sha256 $eSha after the leg-set planner judged sha256 $($e.specSha256) (planned_sha256=$($e.specSha256)); no probe or claim is taken on bytes the planner did not judge" }
            $eText = & $planSpecTextFn ([byte[]]$eRead.bytes)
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
        $specText = & $planSpecTextFn $specBytes
        $legId = try { [string]((& $vcConvertFromJson -InputObject $specText -NoEnumerate -ErrorAction Stop).legId) } catch { '' }   # (r14 pass 29 A1: the cmdlet object)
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

# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r7 (adversary pass 15 A2 on 0c3164f1): the census below judged eligibility outside Invoke-Supplementary's catch, so an offer helper that
# throws (VENUE_HELPER_MISSING: a sibling module from another revision) ended the chain before CHAIN_START, losing the Bachelor legs and the typed skip. The throw is now
# kept and re-thrown by the run-time offer inside the catch, where it is one typed SUPPLEMENTARY_ERROR skip and the Bachelor legs run (r9; r10 below: never a census output).
# r9 (adversary pass 19 A1 on 487a4515): each plan entry is judged ONCE, by the proved $suppSkipCommand, and the census ($suppPossible, the entry's venue alternation)
# and the run-time offer (Invoke-SupplementaryCore) all read that one decision, so the claim, the output census and the launch can never disagree about one entry. The
# decision is judged from the PLANNED bytes, so a second judgement could only differ by a helper that answers differently per call. A throw is kept and re-thrown by the
# offer (a typed SUPPLEMENTARY_ERROR skip there).
# r10 (adversary pass 21 A2 on 26c4724b): since r9 the run-time offer never judges a stored error again: it re-throws it, one FINAL SUPPLEMENTARY_ERROR skip, before
# any ultra-magnus read, claim or probe. r7's "may be offered" therefore listed ultra-magnus outputs no run could write, and a judged spec at ultra-magnus's claim path
# ended the chain LEG_SPEC_IS_CHAIN_OUTPUT before CHAIN_START. A stored error is now ineligible for the census, exactly as the launch treats it.
# (pass 20 A1 on 7748bfd4): the decisions are computed HERE, once, inline, for every plan entry, and every consumer reads the table: a script function that served the
# decision was itself called by name, and a caller's global alias of THAT name split the census again. No function call and no pipeline cmdlet sits between the table and
# its readers ($suppDecision[<name>].eligible at the claim census and the venue alternation; .why / .err at the offer).
# r10 (adversary pass 22 A3 on ee3ab711): the table is computed only when an offer can be made: a Bachelor chain with supplementary legs enabled ($suppEnabled,
# set just below) whose plan the deadline did not cut short. Every entry was judged before, also each one the deadline left unread (its text '', the helper still importing the
# membership module per entry) and under -NoSupplementary, where base judged none. No reader is reached without it: $suppAnyEligible walks the table's own entries,
# the venue alternation reads an entry only under $suppPossible (true only with a judged eligible entry), the offer runs only under $suppEnabled (the same venue and
# -NoSupplementary rule), and the deadline guard ends a cut-short plan before the first leg's offer.
# $suppEnabled (header item 6: supplementary legs are offered only by a Bachelor chain without -NoSupplementary) is the ONE opt-out rule; it is set here, before the
# table, so the table and every offer site read the same value.
$suppEnabled = ($Venue -ceq 'bachelor') -and -not $NoSupplementary
$suppDecision = @{}
# r12 (adversary pass 26 A4 on 7979cc29): nor when the deadline already leaves less than the offer's admission floor (Invoke-SupplementaryCore: DEADLINE_NEAR under 60 s).
# Time only runs down, so no offer of this invocation can reach the ultra-magnus claim; the table stays empty and the census lists no ultra-magnus output, where a spec at
# ultra-magnus's claim path was refused LEG_SPEC_IS_CHAIN_OUTPUT. The floor is the module's one rule (Test-VenueSupplementaryRoom), read as the proved object above; a
# sibling without it judges as before (its decisions throw VENUE_HELPER_MISSING anyway).
# VENUE-CHAIN-SUPP-BACKEND-CASE-1 r16 (adversary pass 35 A3 on 28423e01): but a planning sample is no longer one of them. Since r14/r15 the census judges the floor at
# its own answer time (a refusal or a timeout under the floor there is retried without ultra-magnus's outputs, so no spec at an output no offer can reach is refused),
# and the planning sample only excluded entries before that: a clock stepped back after planning (59.9 s at planning, 61.7 s at the census answer) left an eligible
# entry unjudged, so its held offer with 61.4 s left was one final NOT_CENSUSED skip. Every entry is judged at planning; the census answer time alone decides the floor.
$suppJudge = ($suppEnabled -and -not $planDeadlineHit)
foreach ($sdE in $(if ($suppJudge) { $plan } else { @() })) {
    $sdD = @{ why = ''; err = $null; eligible = $true }
    try {
        if ($null -eq $suppSkipCommand) { throw "VENUE_HELPER_MISSING $vcPath exports no Get-VenueSupplementarySpecSkip of its own (a sibling from another revision?); no supplementary leg is offered" }
        # r13 (adversary pass 27 A2 on acaa53cd): a sibling without the admission-floor rule (base VenueChain.psm1 exports the spec helper but not this one) read as room, so
        # an entry was judged eligible under the floor and the census listed ultra-magnus's claim. Without the rule no entry is judged: the stored error is never offered.
        if ($null -eq $suppRoomCommand) { throw "VENUE_HELPER_MISSING $vcPath exports no Test-VenueSupplementaryRoom of its own (a sibling from another revision?); no supplementary leg is offered" }
        $sdD.why = [string](& $suppSkipCommand -SpecPath ([string]$sdE.spec) -Backend ([string]$sdE.backend) -SpecText ([string]$sdE.specText))
    } catch { $sdD.err = $_ }
    $sdD.eligible = ($null -eq $sdD.err -and -not $sdD.why)
    $suppDecision[[string]$sdE.name] = $sdD
}
$suppCensusNote = 'the output census listed no ultra-magnus output: no entry could be offered there when it ran'   # (r15 pass 32 A5: the census's own account, read by NOT_CENSUSED)
$suppPossible = $false   # (r13: read by every offer; set by the census below. r14: above $chainLogSafe, whose two lines are a mutation anchor of test_r3_adv_a1_...)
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
    $suppAnyEligible = $false
    $legAlts = [System.Collections.Generic.List[object]]::new()   # (r14 pass 29 A1/A2: each listed entry's ids, backend and decision; its venues are settled at the pass)
    foreach ($sdV in $suppDecision.Values) { if ($sdV.eligible) { $suppAnyEligible = $true } }   # (r10 pass 22 A3: the judged entries; an unjudged plan has none)
    # r13 (adversary pass 27 A3 on acaa53cd): the floor is judged again at the census ($suppPossible, sampled just before the identity pass below): the planning sample came
    # before the decision work, so a census that ran with 59 s left still listed ultra-magnus's claim off a 60 s answer. An eligible entry the census leaves out is never
    # launched (Invoke-SupplementaryCore: NOT_CENSUSED).
    # r1 adversary pass 3 A8: -SheetCopyDir is an output too: the look leg copies its contact sheet there with -Force as sheet-<legId>-<venue>-<backend>-<flavor>.png
    # r2 adversary pass 2 A1: each folder has its OWN names (a pattern never applies to another folder), and <RunDir>\chain.log is no output unless it IS -ChainLog (in -OutputFiles)
    # r2 adversary pass 2 A2: the sheet folder's names are the look sheet AND the visual strip (strip-<legId>-...png) of THIS plan's legs; a directory at such a name counts with
    # everything under it (the copy writes inside it)
    # (r16 pass 35 A1: the RunDir's names are built per pass below: $runNoUm, and $runWithUm with the eligible entries' own supplementary names)
    $topDirs = @($RunDir)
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
        # r14 (adversary pass 29 A1 on 2dc020a0): each entry's spec legId and backend are read from its planned text by the cmdlet OBJECT $vcConvertFromJson with -NoEnumerate
        # (Invoke-VenueLeg.ps1 reads the spec with -NoEnumerate and runs its first listed backend), never ConvertFrom-Json by name: a caller's alias answered the census with
        # backends ['cuda'] while the proved offer helper and the child read cpu, so the census listed sheet-<legId>-ultra-magnus-cuda-... and missed the cpu sheet the leg
        # force-copies. Nor does the census run a pipeline cmdlet by name (ForEach-Object, Where-Object, Sort-Object, Select-Object): every walk below is a foreach loop.
        $planLeaves = [System.Collections.Generic.SortedSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($pe in $plan) { [void]$planLeaves.Add([IO.Path]::GetFileName([string]$pe.spec)) }
        # r6 (adversary pass 8 A4): `<legId>-.+` let a LONGER id that starts with a planned one (m16-...-s1-teampart-t20 for m16-...-s1) match, refusing a plan whose sheets
        # never take that name. The leaf is now the leg's exact layout: sheet-<legId>-<venue>-<backend>-<flavor>.png and strip-<legId>-[pre-<n>-]<venue>-<backend>-<commit8>-<stamp>.png
        # (Invoke-VenueLeg.ps1), the venue being this chain's (or ultra-magnus when a supplementary leg is possible).
        # r8 (adversary pass 12 A1): the backend was `[^-]+`, so a -Backend cpu run refused a spec linked from sheet-<legId>-<venue>-cuda-...png, a name its leg never writes. Each plan
        # entry's ids (the plan's and the spec's own legId) now pair with THAT entry's backend as the leg resolves it (Invoke-VenueLeg.ps1: a blank -Backend is the spec's first listed
        # backend). An entry whose backend cannot be read keeps `[^-]+` (fail closed: a refusal, never a missed output).
        # VENUE-CHAIN-SUPP-BACKEND-CASE-1 r1 (adversary A1 on a08e84db): ultra-magnus is a venue of an entry's names only when THAT entry can be offered there (the same
        # Get-VenueSupplementarySpecSkip as $suppPossible); one eligible entry no longer lists ultra-magnus sheets and strips for every other entry, which never writes them.
        # (r14 pass 29 A2: the venue of each entry's names is settled below, once the floor is sampled at the pass; here each entry keeps its ids, backend and decision)
        foreach ($pe in $plan) {
            $j = try { & $vcConvertFromJson -InputObject ([string]$pe.specText) -NoEnumerate -ErrorAction Stop } catch { $null }
            $specLegId = $(if ($null -ne $j) { "$($j.legId)" } else { '' })
            if ($specLegId -match '[\\/:]' -or $specLegId -ceq '.' -or $specLegId -ceq '..') { Stop-Usage "LEG_SPEC_IS_CHAIN_OUTPUT the leg spec's legId '$specLegId' is not one plain file name, so its sheet or strip copy (sheet-<legId>-...png, strip-<legId>-...png) lands outside '$sheetFs' and cannot be told apart from a judged spec ($(@($planLeaves) -join ', ')); no probe or claim is taken" }
            $ids = [System.Collections.Generic.List[string]]::new()
            $idSeen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
            foreach ($id in @([string]$pe.legId, $specLegId)) { if ($id -and $idSeen.Add($id)) { $ids.Add([regex]::Escape($id)) } }
            $be = $(if (-not [string]::IsNullOrWhiteSpace([string]$pe.backend)) { [string]$pe.backend } elseif ($null -ne $j) { [string]@($j.backends)[0] } else { '' })
            $peD = $suppDecision[[string]$pe.name]
            if ($ids.Count -gt 0) { $legAlts.Add([pscustomobject]@{ ids = ($ids -join '|'); be = $(if ([string]::IsNullOrWhiteSpace($be)) { '[^-]+' } else { [regex]::Escape($be) }); eligible = ($null -ne $peD -and [bool]$peD.eligible) }) }
        }
    }
    # r14 (adversary pass 29 A2 on 2dc020a0, pass 28 A2 on 800dc433; pass 30 A1/A2 on 09e0cd2c): the floor is judged when the identity pass ANSWERS, never by a sample
    # before it. A sample before output path discovery and the pass (r13) listed ultra-magnus's claim with 60.05 s left and the pass, answering with 59.8 s, ended the chain
    # exit 2 on a spec there although every offer was DEADLINE_NEAR; a sample with a margin for the pass's bound (09e0cd2c) still let a caller pause slip past it (pass 30 A2)
    # and left an offer with 85 s at the answer NOT_CENSUSED (pass 30 A1). So: the pass lists every eligible entry's ultra-magnus outputs ($umListed), and then
    #   - it answers OK: an offer can be made iff the floor holds at the answer ($suppPossible = $roomAtAnswer);
    #   - it refuses (or fails) while the floor holds at the answer: an offer can still claim or write there, so the refusal stands;
    #   - it refuses, fails or times out with the floor gone at the answer: no offer can reach ultra-magnus, so the pass runs again WITHOUT the ultra-magnus outputs, and only that
    #     pass's answer is the chain's (no offer is made: $suppPossible stays false, every offer is DEADLINE_NEAR or NOT_CENSUSED).
    # (r13: the census reads the ONE opt-out rule, $suppEnabled (r10), never a second spelling of it: with NOT_CENSUSED gating every launch, a census that judged the
    # opt-out by its own expression was a second rule the offer sites now depend on, so test_mutation_opt_out_ignored_runs_ultra_magnus_anyway went RED on 800dc433)
    $umListed = ($suppEnabled -and $suppAnyEligible -and $null -ne $suppRoomCommand)
    $og = $null; $gBound = 0.0
    # r15 (adversary pass 32 A2 on 8033238f): a pass WITHOUT ultra-magnus's outputs (the retry under the floor, and the one pass of a chain that can make no offer) leaves
    # out the RunDir names only a supplementary offer writes (leg-<name>-ultra-magnus-supplementary.out.txt, quiet-<name>-um-suppl-<trigger>.out.txt): the wildcards kept
    # them, so a spec at such a name was refused by both passes (exit 2) although no offer could write there. It still lists every name the plan's own legs and probes
    # write (leg-<name>.out.txt, quiet-<name>-pre-claim|under-claim.out.txt), so a plan name of that shape stays an output.
    $ownRunNames = [System.Collections.Generic.List[string]]::new()
    foreach ($pe in $plan) { $pn = [regex]::Escape([string]$pe.name); $ownRunNames.Add('leg-' + $pn + '\.out\.txt'); $ownRunNames.Add('quiet-' + $pn + '-(?:pre-claim|under-claim)\.out\.txt') }
    $runBase = 'gate\.log|(?!(?:leg-.+-ultra-magnus-supplementary|quiet-.+-um-suppl-.+)\.out\.txt\z)(?:quiet-.+\.out\.txt|leg-.+\.out\.txt)' + $(if ($ownRunNames.Count -gt 0) { '|' + ($ownRunNames -join '|') } else { '' })
    $runNoUm = '^(' + $runBase + ')\z'
    # r16 (adversary pass 35 A1 on 28423e01): the pass WITH ultra-magnus's outputs kept the broad wildcards for every entry, so with one entry eligible a NOT-eligible
    # entry's supplementary-only transcript (leg-02-nosupp-cpu-ultra-magnus-supplementary.out.txt) was an output too and a spec linked there ended the chain exit 2 with
    # room left, although its offer is skipped before either name is written. That pass now lists the pass without ultra-magnus plus the exact supplementary names of
    # the ELIGIBLE entries only: the offer's transcript (Invoke-SupplementaryCore $sOut) and its probe's (Invoke-QuietProbe <name> um-suppl-<trigger>, trigger held or
    # after-leg), the same per-entry rule as the sheet and strip names.
    $umRunNames = [System.Collections.Generic.List[string]]::new()
    foreach ($pe in $plan) {
        $peD = $suppDecision[[string]$pe.name]
        if ($null -eq $peD -or -not [bool]$peD.eligible) { continue }
        $pn = [regex]::Escape([string]$pe.name)
        $umRunNames.Add('leg-' + $pn + '-ultra-magnus-supplementary\.out\.txt'); $umRunNames.Add('quiet-' + $pn + '-um-suppl-(?:held|after-leg)\.out\.txt')
    }
    $runWithUm = '^(' + $runBase + $(if ($umRunNames.Count -gt 0) { '|' + ($umRunNames -join '|') } else { '' }) + ')\z'
    foreach ($withUm in $(if ($umListed) { @($true, $false) } else { @($false) })) {
        $passFiles = @(@($chainLogFs) + $claimFiles + $(if ($withUm) { @(Get-VenueClaimPath -Venue 'ultra-magnus' -ClaimDir $ClaimDir) } else { @() }))
        $passDirs = @($topDirs); $passPatterns = @($(if ($withUm) { $runWithUm } else { $runNoUm }))
        if ($legAlts.Count -gt 0) {
            $sheetParts = [System.Collections.Generic.List[string]]::new(); $stripParts = [System.Collections.Generic.List[string]]::new()
            foreach ($la in $legAlts) {
                $venueAlt = [regex]::Escape([string]$Venue) + $(if ($withUm -and $la.eligible) { '|' + [regex]::Escape('ultra-magnus') } else { '' })
                $sheetParts.Add('(?:' + $la.ids + ')-(?:' + $venueAlt + ')-' + $la.be)
                $stripParts.Add('(?:' + $la.ids + ')-(?:pre-\d+-)?(?:' + $venueAlt + ')-' + $la.be)
            }
            $sheetAlt = $sheetParts -join '|'; $stripAlt = $stripParts -join '|'
            $passDirs += $sheetFs
            $passPatterns += $(if ($stripOnly) { '^strip-(?:' + $stripAlt + ')-[0-9a-f]{8}-\d{14}\.png\z' } else { '^(?:sheet-(?:' + $sheetAlt + ')-.+|strip-(?:' + $stripAlt + ')-[0-9a-f]{8}-\d{14})\.png\z' })
        }
        $gBound = Get-VenueLegSpecReadBoundSec -DeadlineUtc $deadline -CapSec 30.0
        $og = Get-VenueChainOutputRefusal -SpecPaths @($guardSpecs) -OutputFiles $passFiles -OutputTopDirs $passDirs `
            -OutputTopPatterns $passPatterns -OutputDeepDirs (@((Join-Path $RunDir 'quiet')) + $ticketDirs) -BoundSec $gBound -NotAfterUtc $deadline `
            -JudgedKeys @($plan | ForEach-Object { [string]$_.specIdentity }) -JudgedPaths @($plan | ForEach-Object { [string]$_.spec })   # r4 pass 7 A4: compared in the pass
        # r16 (adversary pass 36 A3 on 96066a55): the answer time is read through PSObject, never as a property: a census from a sibling preflight without one ({state,
        # reason, specKeys}) under a caller's Set-StrictMode -Version Latest threw PropertyNotFoundStrict before CHAIN_START. None is no room (no offer), as before.
        $ogAtP = $og.PSObject.Properties['answerUtc']; $ogAt = $(if ($null -ne $ogAtP -and $ogAtP.Value -is [DateTime]) { [DateTime]$ogAtP.Value } else { $null })
        if (-not $withUm) { break }
        # r16 (adversary pass 36 A1 on 96066a55): a TIMEOUT the chain deadline cut short (a deadline-limited bound, or an answer within 2 s of -DeadlineUtc) is the
        # deadline's, as on base: no retry, and the fall-through below ends planning (exit 3). A retry after a wall clock corrected back answered OK and let the Bachelor
        # probe start past the deadline.
        if ($og.state -ceq 'TIMEOUT' -and ($gBound -lt 30.0 -or ($null -ne $ogAt -and ($deadline - $ogAt).TotalSeconds -le 2.0))) { break }
        # r15 (adversary pass 32 A1 on 8033238f): the floor is judged at the pass's OWN answer time ($og.answerUtc, taken by the native pass when its wait returned), never
        # by a wall-clock sample after the call returned: a clock step back there read 60.8 s for an answer given with 59.8 s (the retry was suppressed, exit 2), and a
        # pause forward across the floor dropped a refusal returned while the floor held. An answer with no answer time is no room (fail closed: no offer is made).
        $roomAtAnswer = ($null -ne $suppRoomCommand -and $ogAt -is [DateTime] -and [bool](& $suppRoomCommand -DeadlineUtc $deadline -NowUtc $ogAt))
        $answerRoomSec = $(if ($ogAt -is [DateTime]) { [string][long][Math]::Floor(($deadline - $ogAt).TotalSeconds) } else { 'UNKNOWN' })
        if ($og.state -ceq 'OK') {
            $suppPossible = $roomAtAnswer
            if (-not $roomAtAnswer) { $suppCensusNote = "the output census listed ultra-magnus's outputs but answered OK under the admission floor (remainingSec=$answerRoomSec at its answer), so no offer is made" }
            break
        }
        # (with room an offer can still write there: a refusal stands. r14 pass 31 A1 on 33d18883: a TIMEOUT under the floor is retried like a refusal, since an
        # ultra-magnus output that never answered (its claim file's metadata stalled) is one no offer can reach. r15 (pass 34 A2 on 199609cb): a TIMEOUT is retried
        # WHATEVER the room: its answer time comes from two clocks (the monotonic cap, the wall-clock end) that no sample reads at one instant, so the floor is never
        # judged on it; the retry makes no offer ($suppPossible stays false), so no ultra-magnus output it left out is ever written.)
        if ($roomAtAnswer -and $og.state -cne 'TIMEOUT') { break }
        if ($roomAtAnswer) {
            $suppCensusNote = "the output census answered TIMEOUT with ultra-magnus's outputs listed and ran again without them, so no offer is made"
            Write-ChainDiag "SUPPLEMENTARY_CENSUS_TIMEOUT_RETRIED the output census answered TIMEOUT with ultra-magnus's outputs listed; no offer is made, so the census runs again without them"
        } else {
            $suppCensusNote = "the output census answered $($og.state) under the admission floor (remainingSec=$answerRoomSec at its answer) and ran again without ultra-magnus's outputs, so no offer is made"
            Write-ChainDiag "SUPPLEMENTARY_CENSUS_FLOOR_PASSED the output census answered $($og.state) with ultra-magnus's outputs listed and under the offer's 60 s floor; no offer can reach ultra-magnus, so the census runs again without them"
        }
    }
    if ($og.state -ceq 'TIMEOUT') {
        # (r16 pass 36 A1: judged at the pass's own answer time when it has one, never a clock read after the pass, which a correction back moved off the deadline)
        if ($gBound -lt 30.0 -or ($deadline - $(if ($null -ne $ogAt) { $ogAt } else { [DateTime]::UtcNow })).TotalSeconds -le 2.0) { $planDeadlineHit = $true }   # the deadline's: the fall-through (exit 3), -ChainLog untouched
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
# ($suppEnabled is set above, before the offer decision table: r10 pass 22 A3)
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
    # r9 (adversary pass 19 A1, pass 20 A1): the one decision the census read for this entry, from the table, never a second call
    $suppD = $suppDecision[[string]$Leg.name]
    # r13 (adversary pass 27 A1 on d37fe89a): an entry the admission floor left unjudged ($suppRoom false at planning, r12 pass 26 A4) is no SUPPLEMENTARY_ERROR: it goes
    # on to the stop and floor checks below as a judged entry does (DEADLINE_NEAR under the floor, as before r12). Only a judged plan missing an entry is a defect.
    # (r16 pass 35 A3: every entry of a judged plan is judged, whatever the planning clock read)
    if ($null -eq $suppD -and $suppJudge) { throw "SUPPLEMENTARY_DECISION_MISSING leg '$($Leg.name)' was not judged with the plan" }
    if ($null -ne $suppD) {
        if ($null -ne $suppD.err) { throw $suppD.err }
        $why = $suppD.why
        if ($why) { Write-SuppSkip $Leg $Trigger $why '' $true; return }
    }
    if ($null -ne $stopReason) { Write-SuppSkip $Leg $Trigger 'CHAIN_STOPPED' "stopReason=$stopReason" $true; return }
    $remainSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
    if ($remainSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec" $false; return }
    # r13 (adversary pass 27 A3/A4 on acaa53cd): an entry the census did not list on ultra-magnus (unjudged at planning, or judged when the census found the floor reached)
    # is never launched there: its claim and sheet names were not checked against the judged specs. Under the floor it is DEADLINE_NEAR (above); a wall clock that went BACK
    # since then cannot make it censused, so with room again it is one final NOT_CENSUSED skip, never DEADLINE_NEAR with room left nor a claim the census did not list.
    # (r15 pass 32 A5: the detail names what the census did, never one fixed reason: an entry unjudged at planning, or the census's own note)
    if ($null -eq $suppD -or -not $suppPossible) { Write-SuppSkip $Leg $Trigger 'NOT_CENSUSED' "remainingSec=$remainSec ($(if ($null -eq $suppD) { 'this leg was not judged at planning, so the output census listed no ultra-magnus output for it' } else { $suppCensusNote }))" $true; return }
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
        $remainSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
        if ($sBound -lt 30.0) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec (the leg spec's re-read)" $false; return }
        Write-SuppSkip $Leg $Trigger 'SPEC_READ_TIMEOUT' 'the leg spec did not answer a bounded 30 s re-read' $false; return
    }
    if ($sRead.state -cne 'OK') { Write-SuppSkip $Leg $Trigger 'SPEC_UNREADABLE' "$($sRead.error -replace '\s+', ' ')" $true; return }
    $sNowSha = Get-VenueLegSpecSha256 -Bytes ([byte[]]$sRead.bytes)
    if ($sNowSha -cne [string]$Leg.specSha256) { Write-SuppSkip $Leg $Trigger 'SPEC_CHANGED_AFTER_PLAN' "planned_sha256=$($Leg.specSha256) read_sha256=$sNowSha" $true; return }
    # (r1 adversary pass 3 A7: the re-read spent part of the room; the launch room is judged again, and the claim's lifetime below uses this fresh value, never the one before the read)
    $remainSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)
    if ($remainSec -lt 60) { Write-SuppSkip $Leg $Trigger 'DEADLINE_NEAR' "remainingSec=$remainSec (after the leg spec's re-read)" $false; return }
    $req = Request-VenueClaim -Venue $suppVenue -RunDir $RunDir -Purpose "$Purpose supplementary leg $($Leg.name)" -TtlSec ([Math]::Max([long]60, [Math]::Min([long]$SupplementaryMaxSec, $remainSec) + $suppProbeStaleSec)) -ClaimDir $ClaimDir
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
        $capSec = [Math]::Min([long]$SupplementaryMaxSec, [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))   # (r15 pass 33 A1: [long] both, so the [long] overload runs)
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

$rateTable = $null
if ($PreferQuietWindows) {
    $rt = Get-RateTable
    $rateTable = $rt.table
    L "QUIET_RATE_TABLE logs=$($rt.logs.Count) hours=$(@($rateTable).Count) (for -PreferQuietWindows)"
}
L "CHAIN_START venue=$Venue legs=$($plan.Count) runDir=$RunDir claim=$(Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir) deadline=$($deadline.ToString('o')) onUnknown=$OnUnknown threshold=$ThresholdPercent quietMaxWaitSec=$QuietMaxWaitSec preferQuietWindows=$([bool]$PreferQuietWindows) pid=$PID quietScript=$QuietScript legScript=$LegScript supplementary=$([bool]$suppEnabled) supplementaryHeldSec=$SupplementaryHeldSec supplementaryMaxSec=$SupplementaryMaxSec"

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
$resultLine = 'CHAIN_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 6)
if ($chainLogSafe) {   # (r1 adversary A2: never into a -ChainLog the identity guard did not clear; r2 adversary A1: and only through the identity-checked writer)
    $w = Write-VenueChainOutput -Path $chainLogFs -Text ($resultLine + [Environment]::NewLine) -Append -SpecKeys $chainSpecKeys
    if ($w.state -ceq 'REFUSED') { Write-ChainDiag "LEG_SPEC_IS_CHAIN_OUTPUT -ChainLog $($w.reason): CHAIN_RESULT goes to stdout only" }
    elseif ($w.state -cne 'WRITTEN') { throw "the chain log '$ChainLog' could not be written: $($w.reason)" }
}
Write-Output $resultLine
Complete-VenueProcess -ExitCode $exitCode   # a share read abandoned at its timeout would otherwise keep this process alive until it ends
exit $exitCode
