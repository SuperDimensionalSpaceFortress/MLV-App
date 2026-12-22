# um-run.ps1
# RUN THIS ON THE VM. Submits a PowerShell script to the Ultra-Magnus file-drop
# agent over SMB, waits for the result, and returns it (exitCode/stdout/stderr).
# Requires the host agent to be running (install-ultra-magnus-agent.ps1).
#
# Usage:
#   $r = .\um-run.ps1 -ScriptPath .\some-host-job.ps1
#   $r.exitCode; $r.stdout
#   # or inline:
#   $r = .\um-run.ps1 -Command 'nvidia-smi; nvcc --version'
#   # a generated job that expects side-files next to it in inbox\ (e.g. <jobId>-source.zip):
#   $r = .\um-run.ps1 -ScriptPath .\out\<jobId>.job.ps1 -SideFile '.\out\<jobId>-source.zip' -JobId <jobId>
#
# SIDE-FILES. Generated jobs (tools/profiling/ultramagnus/playback-attr-3-cuda-dll-job.ps1,
# tools/profiling/bachelor/playback-attr-3-cuda-stage-job.ps1) read their inputs from inbox\ by
# name and verify them against hashes baked in at generation time. Placing those inputs is a
# write to the agent share, so it happens HERE, in this tracked submitter, never by hand
# (NA-7 refuses a hooked write to the share, and hiding the destination in a variable is not a
# workaround). The placement rules live in UmRunDrop.psm1 (tested with observing and faulty
# copiers): plain allowlisted names that normalise to themselves, per-submission unique temporary
# names, share-side hash verification before each rename, renames that never overwrite, and every
# side-file in place before the job is dropped. `pwsh -File` cannot pass arrays, so -SideFile also
# accepts a ';'-separated list.
#
# ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 11 (hub ruling): a client cutoff must never declare
# failure while the agent may still own the job -- rounds 6-10 tried to size a cutoff that
# provably outlasts the agent, but the deployed agent has a silent kill/drain/publish window (no
# heartbeat write between its own deadline and publishing a receipt) that no heartbeat threshold
# can prove past. So every outcome this script can report is now named and made truthful by
# construction instead:
#   - RECEIPT -- $resultFile appeared; returned, as always.
#   - RETRACTED -- the queue-wait ceiling was reached, the job was never claimed, and this client
#     successfully withdrew it from the inbox before the agent could ever see it: a clean refusal,
#     never a failure.
#   - UNRESOLVED -- this client stopped waiting while the agent may still own the job (claimed, no
#     receipt, no proof of death). Not a failure and not retryable on this evidence alone: the
#     agent may still publish $resultFile after this client has already given up.
# This script never synthesizes a FAILED verdict from its own timeout: the only way this function
# ever reports a failure is a receipt that itself says so (an ordinary exitCode != 0), which is
# already the caller's business, not this wait loop's.
#
# ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 12 (sol BLOCKER, item 3): the four outcomes above are
# meant to be EXHAUSTIVE, but an unexpected share I/O failure after the job was made visible (a
# heartbeat vanishing between Test-Path and Get-Item, a torn share-clock probe, ...) used to
# propagate raw, past every outcome this file's own header promises, for a caller to misclassify
# CLASS=UNKNOWN and treat as an ordinary, safely-retryable failure -- while the agent might still
# own the job. The entire wait loop below is now wrapped in ONE structural try/catch: anything that
# is not already this script's own well-formed RETRACTED:/UNRESOLVED: throw is remapped to
# UNRESOLVED (after one last recheck for a receipt that may have landed despite the error), never
# left to escape raw. This is the boundary, not a per-call patch on each individual share read.
#
# MLV-AGENT-HEAVY-SLOT-GATE-2: an agent with a heavy-slot admission gate HOLDS a job before launching
# it, and writes running\<id>.started.json with phase=admission-wait (childPid null) before it waits,
# then phase=launching (childPid null) just before it creates the child, then phase=launched together
# with the child's pid. Such a job is neither unclaimed (it is never RETRACTED: the agent owns it) nor
# claimed (the claimed clock starts only at phase=launched); this client waits for it under its own
# -MaxAdmissionWaitSec, logging the agent heartbeat's gate-wait state, and stops UNRESOLVED at that
# ceiling. Each poll reads the marker as exactly one of none | admission-wait | launching | launched |
# unknown; launching is handled exactly like admission-wait (claimed, not launched); unknown (present
# but unreadable) is cannot-tell and is never folded into none. A marker with no phase field (an agent
# older than GATE-2) reads as launched, so such an agent sees exactly the behaviour it always did.
#
# LEASE-REQUEST-CHILD-NOT-AFTER-1: -NotAfterUtc is forwarded to the claim as meta.json notAfterUtc (the agent's deadline for the job).
# LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1: -NotAfterBudgetSec / -NotAfterCapUtc are forwarded as its drop-relative form. r5 (Dot 180721e3): with that
# form the QUEUED and ADMISSION waits end at ABSOLUTE deadlines counted from the drop's sampledUtc (the clock read the visible notAfterUtc was derived
# from), so time spent after the job became visible and before this client starts waiting shortens the waits instead of pushing them past notAfterUtc.

[CmdletBinding(DefaultParameterSetName = 'Script')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Script')]
    [string]$ScriptPath,
    [Parameter(Mandatory, ParameterSetName = 'Command')]
    [string]$Command,
    [string]$AgentShare = "\\Ultra-Magnus\g\Temp\mlv-gpu-profile\agent",
    [int]$TimeoutSec = 1800,
    [int]$PollSeconds = 3,
    [int]$MaxHeartbeatAgeSec = 30,
    # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 2 (sol major 3): how long the client waits to see the
    # job CLAIMED (running\<id>.started.json, written by a compatible agent) before giving up on it
    # ever running at all. Jobs are processed sequentially, so a job ahead in the queue can delay a
    # claim by up to its own budget -- as much as 86400s, the same max any caller can request -- so
    # that is the default. Once claimed, patience is governed by -TimeoutSec + the grace below
    # instead, measured from the claim, not from submission.
    [int]$MaxQueueWaitSec = 86400,
    [string[]]$SideFile = @(),
    # ULTRA-MAGNUS-G-SOURCE-ZIP-RETENTION-1: before a submission that carries side files, keep only the newest this-many
    # <stem>-source.zip per subject in inbox\ (UmRunSideFileRetention.psm1: never a file this call, a live job or a lease
    # names; deletes nothing when a job or lease read fails). 0 turns retention off.
    [ValidateRange(0, 1000)][int]$SideFileKeepNewest = 3,
    # Keep a generator's own job id (so outbox\<JobId>.result.json and its artifacts line up).
    [string]$JobId = '',
    # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 10: once past claimedAt + -TimeoutSec, this client
    # keeps waiting as long as the agent may still own the job (proof of liveness, OR -- round 11 --
    # its own started marker still sitting in running\, proof it has not yet finished with this job
    # either way). This is the ABSOLUTE outer ceiling on top of that: even a job the agent may still
    # own is only trusted for this much longer than its own requested budget before this client
    # stops regardless (UNRESOLVED, never FAILED -- see this file's own header). Default mirrors
    # -MaxQueueWaitSec's own reasoning (a bound sized to outlast a lot of legitimate extra work, not
    # a guessed round number).
    [int]$MaxClaimedWaitSec = 86400,
    # MLV-AGENT-HEAVY-SLOT-GATE-2: how long this client waits while the agent holds the job in its
    # heavy-slot admission gate (marker phase=admission-wait), measured from when this client first
    # sees that hold. Well above the gate's 600 s hot cap, and a bound on its uncapped slots-full and
    # unknown-feed waits.
    [int]$MaxAdmissionWaitSec = 7200,
    # LEASE-REQUEST-CHILD-NOT-AFTER-1: the agent's absolute deadline for this job (an ISO-8601 instant with a Z or +hh:mm
    # offset; see UmRunDrop.psm1). The Bachelor agent takes no lease for the job and does not start it after notAfterUtc, up to
    # its prelaunch window (its last check sits just before the child is created). A lease it requested before notAfterUtc that
    # turns active inside a light job the agent runs during that wait is not renewed after notAfterUtc (a renew already in flight
    # is collected or killed), but stays held, unrenewed, until that light job returns (heavy-slot.py marks it stale at 120 s).
    # Clock skew between this host and the agent, a frozen agent and another agent are out of scope. '' (the default) sends none, and
    # this script never derives one: callers that read the result by name after this client stops waiting (#633,
    # VenueChain) still want such a job run.
    [string]$NotAfterUtc = '',
    # LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1: the same notAfterUtc RELATIVE to the drop (see UmRunDrop.psm1): the drop writes
    # min(its own UtcNow, read immediately before the job's rename into view, + -NotAfterBudgetSec, -NotAfterCapUtc) (r3: after
    # every side-file and job copy, not before the claim). A submitter that sizes the bound from this client's waits passes them
    # here, so neither a slow start nor slow share placement leaves the bound short of the waits that follow visibility. r5: those
    # waits count from the drop's own sampledUtc ($waitAnchor below), not from when the drop returned, so neither does a slow return.
    # 0 / '' (the defaults) send none; passing either with -NotAfterUtc is UMRUN_NOT_AFTER_CONFLICT.
    [int]$NotAfterBudgetSec = 0,
    [string]$NotAfterCapUtc = '',
    # Test-only: invoked with no arguments the instant the queue deadline is judged reached and no
    # claim has been seen yet, immediately BEFORE the recheck that follows it -- lets a test land a
    # claim marker deterministically inside what is otherwise a sub-millisecond window between
    # this script's last (negative) marker check and its final diagnosis (round 7, sol blocker).
    # Production never passes this.
    [scriptblock]$TestHookAtQueueDeadline = $null,
    # Test-only: invoked with no arguments immediately after this client's own retraction rename
    # attempt (round 11, item 2), whether it succeeded or failed, BEFORE the marker recheck that
    # follows it -- lets a test land a claim marker deterministically inside the retraction race,
    # the same way -TestHookAtQueueDeadline already does for the marker-appears-first race.
    # Production never passes this.
    [scriptblock]$TestHookAfterRetractionRename = $null,
    # Test-only: invoked with the retracted job's own renamed-out temporary path, immediately after
    # that rename SUCCEEDS and BEFORE this client attempts to remove it (round 12, item 5) -- lets a
    # test lock that exact, GUID-named path (unknowable in advance to an external caller) so the
    # removal that follows can be made to fail deterministically, proving the failure is surfaced
    # rather than silently swallowed. Production never passes this.
    [scriptblock]$TestHookAfterRetractionJobRenamed = $null,
    # Test-only: invoked with no arguments immediately BEFORE the receipt recheck that guards the
    # absolute-outer-ceiling throw -- lets a test plant a receipt in that exact window to prove the
    # recheck is load-bearing (round 11, fable minor). Production never passes this.
    [scriptblock]$TestHookBeforeOuterCeilingReceiptRecheck = $null,
    # Test-only: same, for the receipt recheck that guards the liveness-lost throw. Production
    # never passes this.
    [scriptblock]$TestHookBeforeLivenessLostReceiptRecheck = $null,
    # Test-only: invoked with no arguments at the very top of every wait-loop iteration, before
    # even the ordinary receipt check -- lets a test inject an arbitrary, unanticipated exception
    # (round 12, item 3) to prove the structural catch around the whole loop converts it to
    # UNRESOLVED rather than letting it propagate raw or be misclassified CLASS=UNKNOWN by a
    # caller. Production never passes this.
    [scriptblock]$TestHookAtLoopTop = $null,
    # Test-only: invoked with no arguments TWICE at the QUEUE-DEADLINE claim site -- immediately
    # BEFORE the recheck sets $claimedAt and again immediately after it, before the `continue`
    # (UMRUN-SIBLING-1122-WAIT-LOCUS-1 r3). A test stamps its own clock in each call: the first
    # stamp (claim_lo) is never later than the true claim instant, the second (claim_hi) never
    # earlier, so the claim is bracketed and a scheduling pause on either side of $claimedAt cannot
    # make a correct client look early. Deliberately NOT handed $claimedAt itself: a client whose
    # claim is anchored wrongly must not be able to vouch for its own claim instant. Production never
    # passes this.
    [scriptblock]$TestHookAroundQueueDeadlineClaim = $null,
    # Test-only (MINI3-CUTOVER-STATE-GAPS-1): replaces the share-root read probe (ShareRootAccess.psm1), invoked with -AgentShare;
    # throwing means the root cannot be read. Production never passes this.
    [scriptblock]$TestShareRootProbe = $null
)

$ErrorActionPreference = "Stop"
# ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 2 (sol major 3): 0 is a sentinel INSIDE UmRunDrop.psm1
# ("write no metadata"; an internal contract used directly by tests), but forwarding it here from a
# public caller collided with the grace formula below -- a caller asking for "no budget" got a
# 5-SECOND client patience while a compatible agent quietly fell back to ITS OWN default (which can
# be 1800s or more). The public contract is therefore explicit: 0 has no defined per-job budget and
# is refused here, before it ever reaches the module.
if ($TimeoutSec -le 0) {
    throw "UMRUN_TIMEOUT_SEC_INVALID -TimeoutSec must be a positive integer (1..86400); 0 has no defined client patience"
}
Import-Module (Join-Path $PSScriptRoot 'UmRunDrop.psm1') -Force
# BACHELOR-THERMAL-GATE-WAIT-1 r14 (adversary r13 A1): the result's lease ids and tokens reach the caller as the raw strings the agent wrote (ConvertFrom-Json made a timestamp-shaped
# leaseId a DateTime, so the batch runner held '10/30/2026 10:00:00' for the lease its leg results name '2026-10-30T10:00:00Z' and uncounted valid work as LEASE_LOST)
Import-Module (Join-Path $PSScriptRoot 'dual-venue\VenueRawJson.psm1') -DisableNameChecking
Import-Module (Join-Path $PSScriptRoot 'ShareRootAccess.psm1') -Force -DisableNameChecking
$inbox   =Join-Path $AgentShare "inbox"
$outbox  = Join-Path $AgentShare "outbox"
$running = Join-Path $AgentShare "running"
$hb      = Join-Path $AgentShare "heartbeat.txt"

# MINI3-CUTOVER-STATE-GAPS-1: a share root this host cannot read (System error 5: no SMB credential stored for it) made Test-Path say $false
# and this script print a misleading 'No agent heartbeat'. The typed line comes first, before any heartbeat message. Only the root is probed,
# by name (never processed\ or outbox\); a readable root with no heartbeat still falls through to 'No agent heartbeat' below.
$rootAccess = Get-ShareRootAccess -Root $AgentShare -Probe $TestShareRootProbe
if ($rootAccess.State -ceq 'ACCESS_DENIED') { throw (Get-ShareAccessDeniedLine -Root $AgentShare) }

# Liveness gate: never submit into a dead agent (mirrors the bridge Monitor lesson).
if (-not (Test-Path $hb)) { throw "No agent heartbeat at $hb - run install-ultra-magnus-agent.ps1 on the host first." }
$age = [math]::Abs(((Get-Date).ToUniversalTime() - (Get-Item $hb).LastWriteTimeUtc).TotalSeconds)
if ($age -gt $MaxHeartbeatAgeSec) { Write-Warning ("agent heartbeat is {0:N0}s old - it may be down" -f $age) }

# Build the job script body.
if ($PSCmdlet.ParameterSetName -eq 'Command') {
    $tmpSrc = [System.IO.Path]::GetTempFileName() + ".ps1"
    Set-Content -Encoding ASCII $tmpSrc $Command
    $ScriptPath = $tmpSrc
}
if (-not (Test-Path $ScriptPath)) { throw "Script not found: $ScriptPath" }

# ULTRA-MAGNUS-G-SOURCE-ZIP-RETENTION-1: the agents never remove a side file, so each DLL-pair submission left its ~0.31 GB
# source zip in inbox\ for good (Ultra-Magnus G: full, 2026-12-22). Retention runs here, before this call places its own
# side files, so the space is back before the copy. It never fails the submission: a failed pass prints its line and the
# drop goes ahead exactly as before.
$sideFileList = @($SideFile | ForEach-Object { $_ -split ';' } | Where-Object { $_ })
if ($SideFileKeepNewest -gt 0 -and $sideFileList.Count -gt 0) {
    # Only a submission the drop's own fast pre-checks will accept runs it (adversary e3b86d3e A6): a JobId whose result, job
    # or claim already exists, or a side file that is missing, is refused by the drop and must leave the inbox as it was.
    $retentionSkip = ''
    if ($JobId -and (Test-Path -LiteralPath (Join-Path $outbox "$JobId.result.json"))) { $retentionSkip = "outbox already holds $JobId.result.json" }
    elseif ($JobId -and (Test-Path -LiteralPath (Join-Path $inbox "$JobId.job.ps1"))) { $retentionSkip = "inbox already holds $JobId.job.ps1" }
    elseif ($JobId -and (Test-Path -LiteralPath (Join-Path $inbox "$JobId.meta.json"))) { $retentionSkip = "inbox already holds $JobId.meta.json" }
    else { foreach ($s in $sideFileList) { if (-not (Test-Path -LiteralPath $s -PathType Leaf)) { $retentionSkip = "side file missing: $s"; break } } }
    if ($retentionSkip) {
        Write-Host "UMRUN_SIDEFILE_RETENTION state=SKIPPED reason=$retentionSkip"
    } else {
        try {
            Import-Module (Join-Path $PSScriptRoot 'UmRunSideFileRetention.psm1') -Force -DisableNameChecking
            # A2: the job this call drops, and its text side files, may name an archive already in the inbox.
            $protectText = @([string](Get-Content -LiteralPath $ScriptPath -Raw -ErrorAction Stop))
            foreach ($s in $sideFileList) {
                $si = Get-Item -LiteralPath $s -Force
                if (@('.json', '.txt', '.csv', '.ps1') -contains $si.Extension.ToLowerInvariant()) {
                    if ($si.Length -gt 64MB) { throw "side file $s is too large to rule out" }
                    $protectText += [string](Get-Content -LiteralPath $s -Raw -ErrorAction Stop)
                }
            }
            # A8: the pass runs on its own runspace under a wall deadline; past it the pass is told to stop (it restores what it
            # retired and renames or deletes nothing more) and this call goes on to its drop without waiting.
            $retentionCancel = [hashtable]::Synchronized(@{ cancel = $false })
            $retentionPs = [powershell]::Create()
            [void]$retentionPs.AddScript({
                    param($ModulePath, $Share, $Keep, $Incoming, $Job, $Text, $Cancel)
                    Import-Module $ModulePath -Force -DisableNameChecking
                    Invoke-UmRunSideFileRetention -AgentShare $Share -KeepNewest $Keep -IncomingName $Incoming -ProtectJobId $Job -ProtectText $Text -MaxSeconds 30 -Cancel $Cancel
                }.ToString()).AddArgument((Join-Path $PSScriptRoot 'UmRunSideFileRetention.psm1')).AddArgument($AgentShare).AddArgument($SideFileKeepNewest).AddArgument(
                @($sideFileList | ForEach-Object { [IO.Path]::GetFileName($_) })).AddArgument($JobId).AddArgument($protectText).AddArgument($retentionCancel)
            $retentionAr = $retentionPs.BeginInvoke()
            if ($retentionAr.AsyncWaitHandle.WaitOne(40000)) {
                $retention = @($retentionPs.EndInvoke($retentionAr) | Where-Object { $null -ne $_ -and $null -ne $_.PSObject.Properties['state'] }) | Select-Object -Last 1
                if ($null -eq $retention) { Write-Host "UMRUN_SIDEFILE_RETENTION state=FAIL_CLOSED reason=the pass returned no result" }
                elseif ($retention.state -ne 'NOTHING') { Write-Host (Format-UmRunSideFileRetentionLine -Result $retention) }
                $retentionPs.Dispose()
            } else {
                $retentionCancel['cancel'] = $true
                Write-Host "UMRUN_SIDEFILE_RETENTION state=TIMEOUT reason=the pass did not finish within 40 s; it was told to stop and this drop goes ahead"
            }
        } catch {
            Write-Host "UMRUN_SIDEFILE_RETENTION state=FAIL_CLOSED reason=$($_.Exception.Message)"
        }
    }
}

# (r5: the fallback wait anchor for the drop-relative form; the drop's own sampledUtc is never earlier than this)
$preDropAt = [DateTimeOffset]::Now
$dropLines = @(Invoke-UmRunDrop -Inbox $inbox -Outbox $outbox -ScriptPath $ScriptPath -JobId $JobId -SideFile $SideFile -JobTimeoutSec $TimeoutSec -NotAfterUtc $NotAfterUtc -NotAfterBudgetSec $NotAfterBudgetSec -NotAfterCapUtc $NotAfterCapUtc)
$jobId = $null
$nonce = $null
$notAfterSampledAt = $null
foreach ($line in $dropLines) {
    if ($line -like 'UMRUN_JOBID=*') { $jobId = $line.Substring('UMRUN_JOBID='.Length) }
    elseif ($line -like 'UMRUN_NONCE=*') { $nonce = $line.Substring('UMRUN_NONCE='.Length) }
    else {
        if ($line -match '^job not-after: \S+\.meta\.json notAfterUtc=\S+ sampledUtc=(\S+) budgetSec=') {
            $notAfterSampledAt = [DateTimeOffset]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::None)
        }
        Write-Host $line
    }
}
if (-not $jobId) { throw "UmRunDrop returned no job id" }
if (-not $nonce) { throw "UmRunDrop returned no claim nonce" }

$jobFile       = Join-Path $inbox "$jobId.job.ps1"
$resultFile    = Join-Path $outbox "$jobId.result.json"
$startedMarker = Join-Path $running "$jobId.started.json"

# ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 2 (fable/sol major 3): the agent's own deadline starts
# when it CLAIMS the job, not when this client submitted it, and jobs on a shared agent are
# processed sequentially -- a job ahead in the queue can delay the claim by up to its own budget.
# Anchoring the client's deadline to submission time (as before) makes it race and lose against a
# merely-queued job, then throw a message that affirmatively misdiagnoses a healthy, still-running
# job as a dead agent. So there are two phases, and the client always knows which one it is in:
#   - QUEUED: waiting to see running\<jobId>.started.json, a marker a compatible agent writes the
#     instant it claims the job (read here rather than guessed at). Ceiling: $MaxQueueWaitSec, then
#     RETRACTED (round 11).
#   - CLAIMED: once the marker appears, patience past the job's own -TimeoutSec no longer comes
#     from a constant -- the liveness wait below, ending in UNRESOLVED, never FAILED.
#
# ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 11 (sol MAJOR + fable MAJOR, item 5c): every deadline
# below is a [DateTimeOffset], compared only against other [DateTimeOffset]s. [DateTimeOffset]
# comparisons are defined on the absolute instant represented, regardless of the value's own
# offset -- unlike plain [DateTime], whose comparison operators compare raw ticks and silently
# ignore Kind, so a Local-kind "now" and a Utc-kind "now" for the very same instant compare as
# UNEQUAL by exactly the host's own UTC offset. That ambiguity is what let a hypothetical
# regression (building a deadline from the CLAIM MARKER's own agent-host timestamp instead of this
# client's own observation -- the exact round-7 bug class) escape detection on some host
# timezones and not others (round 10/11 sol+fable minor). Using [DateTimeOffset] throughout removes
# the ambiguity at its source rather than trying to out-guess it in a test.
$submittedAt    = [DateTimeOffset]::Now
# LEASE-NOT-AFTER-SUBMITTER-DEADLINE-TIMING-1 r5 (Dot 180721e3 on r4): with -NotAfterBudgetSec the drop wrote notAfterUtc = min(sampledUtc + budget,
# cap), and everything after its rename (its own cleanup and return, the lines above) is time the agent can already see the job. Counting the waits
# from $submittedAt put that time on top of them: sample 05:00, budget 7560, a 300 s stall after visibility -> queue 120 + admission 7200 from 05:05
# ran to 07:07, past 07:06. So the waits count from $waitAnchor, the drop's sampledUtc ($preDropAt, earlier still, if the drop reported none): the
# queue wait ends at $waitAnchor + MaxQueueWaitSec, and an admission wait ends at the earlier of its own start + MaxAdmissionWaitSec and
# $waitAnchor + MaxQueueWaitSec + MaxAdmissionWaitSec ($admissionCeiling). A deadline already passed when the wait starts ends it on the first poll,
# through its existing outcome (the queue's recheck and RETRACTED, the admission's UNRESOLVED). So whenever the job became visible, both waits end
# by sampledUtc + queue + admission, which a budget sized from those waits keeps before notAfterUtc; each deadline is checked once per poll.
# Without -NotAfterBudgetSec nothing changes: the waits count from $submittedAt, as before.
$waitAnchor = $submittedAt
$admissionCeiling = $null
if ($NotAfterBudgetSec -ne 0) {
    $waitAnchor = $(if ($null -ne $notAfterSampledAt) { $notAfterSampledAt } else { $preDropAt })
    $admissionCeiling = $waitAnchor.AddSeconds([double]$MaxQueueWaitSec + [double]$MaxAdmissionWaitSec)
}
$queueDeadline  = $waitAnchor.AddSeconds($MaxQueueWaitSec)
$claimedAt      = $null
$budgetDeadline = $null
# MLV-AGENT-HEAVY-SLOT-GATE-2: set when this client first sees the agent holding the job in its
# admission gate (see this file's header); the claimed clock above still starts only at launch.
$admissionAt    = $null
$admissionLogKey = $null
$admissionLogAt = [DateTimeOffset]::MinValue

function Get-UmRunResultIfPresent {
    param([string]$Path)
    if (Test-Path -LiteralPath $Path) {
        Start-Sleep -Milliseconds 400   # let the atomic rename settle
        return ConvertFrom-VenueJsonRawIdentity -Text (Get-Content -LiteralPath $Path -Raw)
    }
    return $null
}

function Get-UmRunClaimState {
    # MLV-AGENT-HEAVY-SLOT-GATE-2: one read of running\<id>.started.json, as exactly one of
    #   none           - no marker: unclaimed
    #   admission-wait - the agent holds the job in its admission gate; no child has been launched
    #   launching      - the agent is about to create the child (agent r2b); not launched yet, so it is
    #                    handled exactly like admission-wait and never starts the claimed clock
    #   launched       - phase=launched, NO phase field (an agent older than GATE-2), or a child pid
    #   unknown        - present but unreadable, unparseable or an unrecognised phase: CANNOT-TELL,
    #                    never folded into none (a marker exists, so the job is never retracted on it)
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return 'none' }
    try {
        $marker = Get-Content -LiteralPath $Path -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
    } catch {
        return 'unknown'
    }
    if ($marker -isnot [System.Management.Automation.PSCustomObject]) { return 'unknown' }
    $phase = $marker.PSObject.Properties['phase']
    if ($null -eq $phase -or $phase.Value -eq 'launched') { return 'launched' }
    if ($phase.Value -eq 'admission-wait' -or $phase.Value -eq 'launching') {
        if ($null -ne $marker.childPid) { return 'launched' }
        return $phase.Value
    }
    return 'unknown'
}

function Get-UmRunGateWaitState {
    # The gate's own reason, from the agent heartbeat ("gate-wait job=<id> state=<s> waited=<n>s").
    # A heartbeat that cannot be read, or carries no gate-wait tag for this job, is state=? -- never clear.
    param([string]$HeartbeatPath, [string]$JobId)
    $state = '?'
    $agentWaited = '?'
    try {
        $line = Get-Content -LiteralPath $HeartbeatPath -Raw -ErrorAction Stop
        if ($line -match ('(?:^|\s)gate-wait job=' + [regex]::Escape($JobId) + ' state=(\S*) waited=(\d+)s')) {
            if ($Matches[1]) { $state = $Matches[1] }
            $agentWaited = "$($Matches[2])s"
        }
    } catch { }
    return [pscustomobject]@{ State = $state; AgentWaited = $agentWaited }
}

try {
while ($true) {
    if ($TestHookAtLoopTop) { & $TestHookAtLoopTop }
    $r = Get-UmRunResultIfPresent -Path $resultFile
    if ($null -ne $r) { return $r }

    if ($null -eq $claimedAt) {
        $claimState = Get-UmRunClaimState -Path $startedMarker
        if ($claimState -eq 'launched') {
            $claimedAt      = [DateTimeOffset]::Now
            $budgetDeadline = $claimedAt.AddSeconds($TimeoutSec)
        } elseif ($claimState -in @('admission-wait', 'launching') -and $null -eq $admissionAt) {
            $admissionAt = [DateTimeOffset]::Now
        }
    }

    if ($null -ne $claimedAt) {
        # CLAIMED phase. THE THREE OUTCOMES from here: (1) a receipt appears -- returned above on
        # the next iteration; (2) UNRESOLVED because liveness is lost AND this job's own started
        # marker is also gone; (3) UNRESOLVED because the absolute outer ceiling is reached. Neither
        # (2) nor (3) is ever reported as a failure -- see this file's own header.
        if ([DateTimeOffset]::Now -ge $budgetDeadline) {
            $outerCeiling = $claimedAt.AddSeconds($TimeoutSec + $MaxClaimedWaitSec)
            if ([DateTimeOffset]::Now -ge $outerCeiling) {
                if ($TestHookBeforeOuterCeilingReceiptRecheck) { & $TestHookBeforeOuterCeilingReceiptRecheck }
                $r = Get-UmRunResultIfPresent -Path $resultFile
                if ($null -ne $r) { return $r }
                throw "UNRESOLVED: $jobId was claimed by the agent and has kept proving liveness past its own budget (${TimeoutSec}s) for the full -MaxClaimedWaitSec (${MaxClaimedWaitSec}s) -- this client is stopping at its absolute outer ceiling, not failing: the agent may still own $jobId and its receipt may still land at $resultFile after this; not retryable on this evidence alone"
            }
            $liveness = Get-UmRunAgentLiveness -HeartbeatPath $hb -Inbox $inbox -JobId $jobId -MaxHeartbeatAgeSec $MaxHeartbeatAgeSec
            if (-not $liveness.Fresh) {
                if (Test-Path -LiteralPath $startedMarker) {
                    # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 11 (item 3): the deployed agent
                    # writes NO heartbeat between its own deadline and publishing a receipt
                    # (Stop-ProcessTree, stream drain, and Publish-JobResult are all silent) -- a
                    # window that can outlast a stale or job-mismatched heartbeat on its own.
                    # running\<jobId>.started.json is proof the agent still owns this job
                    # regardless: the ONLY code path that ever removes it (Complete-StartedMarker,
                    # in both the deployed agent and the tracked double) runs strictly AFTER a
                    # receipt is durably published to $resultFile -- so the marker's mere presence
                    # is still "may still own the job", never lost liveness. This never overrides
                    # the absolute outer ceiling above; it only means THIS particular cutoff does
                    # not fire THIS particular poll.
                } else {
                    if ($TestHookBeforeLivenessLostReceiptRecheck) { & $TestHookBeforeLivenessLostReceiptRecheck }
                    $r = Get-UmRunResultIfPresent -Path $resultFile
                    if ($null -ne $r) { return $r }
                    if ($liveness.JobMismatch) {
                        throw "UNRESOLVED: $jobId was claimed by the agent, but heartbeat.txt now names a DIFFERENT job ($($liveness.OtherJobId)) and its own started marker is gone too -- the agent has moved on without a receipt for $jobId that this client can see; this client is stopping, not failing: $resultFile may still land later if this is a stale read; not retryable on this evidence alone"
                    }
                    if ($null -eq $liveness.HeartbeatUtc) {
                        throw "UNRESOLVED: $jobId was claimed by the agent, but $hb no longer exists and its own started marker is gone too -- this client is stopping, not failing: the agent may still own $jobId and its receipt may still land at $resultFile after this; not retryable on this evidence alone"
                    }
                    throw "UNRESOLVED: $jobId was claimed by the agent, but it stopped proving liveness: $hb was last written at $($liveness.HeartbeatUtc.ToString('o')) (the share's own clock), now $([int]$liveness.AgeSec)s old -- past the -MaxHeartbeatAgeSec $MaxHeartbeatAgeSec s freshness threshold, and its own started marker is gone too -- this client is stopping, not failing: the agent may still own $jobId and its receipt may still land at $resultFile after this; not retryable on this evidence alone"
                }
            }
        }
    } elseif ($null -ne $admissionAt) {
        # ADMISSION phase (MLV-AGENT-HEAVY-SLOT-GATE-2): held by the agent's gate, not launched. Per
        # poll: admitted (launched -> CLAIMED above, next iteration), still waiting (admission-wait or launching),
        # or cannot-tell (unknown / none: no transition, this phase's own ceiling still applies).
        $now = [DateTimeOffset]::Now
        $gate = Get-UmRunGateWaitState -HeartbeatPath $hb -JobId $jobId
        $logKey = "$($gate.State)|$claimState"
        if ($logKey -ne $admissionLogKey -or ($now - $admissionLogAt).TotalSeconds -ge 60) {
            Write-Host "UMRUN_ADMISSION_WAIT job=$jobId state=$($gate.State) agentWaited=$($gate.AgentWaited) marker=$claimState clientWaited=$([int]($now - $admissionAt).TotalSeconds)s ceiling=${MaxAdmissionWaitSec}s"
            $admissionLogKey = $logKey
            $admissionLogAt = $now
        }
        $admissionDeadline = $admissionAt.AddSeconds($MaxAdmissionWaitSec)
        if ($null -ne $admissionCeiling -and $admissionCeiling -lt $admissionDeadline) { $admissionDeadline = $admissionCeiling }
        if ($now -ge $admissionDeadline) {
            $r = Get-UmRunResultIfPresent -Path $resultFile
            if ($null -ne $r) { return $r }
            $ceilingClaim = Get-UmRunClaimState -Path $startedMarker
            if ($ceilingClaim -eq 'launched') {
                $claimedAt      = [DateTimeOffset]::Now
                $budgetDeadline = $claimedAt.AddSeconds($TimeoutSec)
                continue
            }
            throw "UNRESOLVED: $jobId was held unlaunched in the agent's heavy-slot admission gate ($startedMarker last read as $ceilingClaim, never launched; last gate state=$($gate.State)) for the full -MaxAdmissionWaitSec (${MaxAdmissionWaitSec}s$(if ($admissionDeadline -eq $admissionCeiling) { ", capped at the drop's sampledUtc + queue + admission, $($admissionCeiling.UtcDateTime.ToString('o'))" })) -- this client is stopping, not failing, and did not withdraw it: the agent still holds $jobId and may launch it and publish $resultFile after this; not retryable on this evidence alone"
        }
    } else {
        # QUEUED phase.
        if ([DateTimeOffset]::Now -ge $queueDeadline) {
            # round 7 (sol blocker): the comment above has always promised a receipt-OR-claim
            # recheck, but a plain break was the only path out of the loop and it never rechecked
            # the claim marker -- so a claim landing after the Test-Path above found nothing, but
            # before this recheck completes, was still reported as "never claimed" for a job the
            # agent had, in fact, just started. One more look at the marker right here: if it has
            # now appeared, switch onto the CLAIMED phase (one more loop iteration) instead of
            # ending the loop.
            if ($TestHookAtQueueDeadline) { & $TestHookAtQueueDeadline }
            $deadlineClaim = Get-UmRunClaimState -Path $startedMarker
            if ($deadlineClaim -eq 'launched') {
                if ($TestHookAroundQueueDeadlineClaim) { & $TestHookAroundQueueDeadlineClaim }
                $claimedAt      = [DateTimeOffset]::Now
                $budgetDeadline = $claimedAt.AddSeconds($TimeoutSec)
                if ($TestHookAroundQueueDeadlineClaim) { & $TestHookAroundQueueDeadlineClaim }
                continue
            }
            if ($deadlineClaim -ne 'none') {
                # MLV-AGENT-HEAVY-SLOT-GATE-2: held in the agent's admission gate, or a marker that
                # cannot be read this instant -- either way the agent has claimed it, so it is never
                # retracted; wait under -MaxAdmissionWaitSec, re-reading the marker every poll.
                $admissionAt = [DateTimeOffset]::Now
                continue
            }

            # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 11 (sol BLOCKER, item 2): the queue ceiling
            # used to just end the loop here, leaving the job sitting in the inbox for the agent to
            # claim and execute LATER -- after this client had already reported failure to ITS OWN
            # caller, a receipt or side effect the caller never saw coming. Instead, RETRACT:
            # atomically rename the job file itself out of the inbox. A compatible agent never
            # renames or moves a job file except at completion (Move-JobArtifacts / the tracked
            # double's own final Move-Item), long after claiming it -- so if this rename succeeds
            # AND the marker still never appears, the job really was never claimed, and this run
            # never happened from the agent's point of view. If the rename fails, or the marker
            # appears anyway (the agent won the race in the instant between this client's last
            # negative check and its own rename), this client cannot prove retraction -- so it
            # never asserts one, and falls through to the claimed wait instead.
            $retractedTmp = Join-Path $inbox "$jobId.$([guid]::NewGuid().ToString('N')).retracted.tmp"
            $renamed = $false
            $jobTempCleanupNote = ''
            try {
                Move-Item -LiteralPath $jobFile -Destination $retractedTmp -ErrorAction Stop   # no -Force
                $renamed = $true
            } catch {
                $renamed = $false
            }
            if ($renamed) {
                # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 12 (sol MAJOR, item 5): a failure to
                # remove this client's OWN renamed-out temporary copy used to be silently swallowed
                # (SilentlyContinue) -- surfaced below the same way the module's own rollback
                # already surfaces an equivalent cleanup failure ("may outlive this refused
                # submission"). -TestHookAfterRetractionJobRenamed hands a test the exact,
                # GUID-named path (unknowable to an external caller in advance) so it can be locked
                # deterministically to prove this.
                if ($TestHookAfterRetractionJobRenamed) { & $TestHookAfterRetractionJobRenamed $retractedTmp }
                try {
                    Remove-Item -LiteralPath $retractedTmp -Force -ErrorAction Stop
                } catch {
                    $jobTempCleanupNote = " -- additionally, the withdrawn job's own renamed-out temporary copy could not be removed and may outlive this refused submission"
                }
            }
            if ($TestHookAfterRetractionRename) { & $TestHookAfterRetractionRename }
            $stillClaimed = Test-Path -LiteralPath $startedMarker
            if ($renamed -and -not $stillClaimed) {
                # Genuinely never claimed (as of this recheck): clean up this submission's own claim
                # metadata, by nonce -- never a blind delete (the same invariant UmRunDrop.psm1's own
                # rollback now enforces on its post-claim failure path). round 12 (sol MAJOR + fable
                # MINOR, item 5): a failed nonce read or a failed delete used to be silently
                # swallowed (an empty catch, then SilentlyContinue) -- both are now surfaced, exactly
                # mirroring the module rollback's own read-then-delete shape and its own comment on
                # the narrow window a failed read still leaves open.
                $metaCleanupNote = ''
                $metaFinal = Join-Path $inbox "$jobId.meta.json"
                if (Test-Path -LiteralPath $metaFinal) {
                    $ownsClaim = $true
                    $readSucceeded = $false
                    try {
                        # VENUE-UMRUN-MOVE-ACCESS-DENIED-1 adversary pass 5 A1: the read keeps the CALLER's error preference and defaults (as before this card; the module
                        # rollback does the same), so a claim that cannot be read is never read as ours under a Continue default; only the root array is not enumerated.
                        # r8 adversary A1: the raw text is kept so a claim stating its nonce twice (the parser keeps the last) is never read as ours; judged BEFORE the parse, because
                        # in object mode ConvertFrom-Json throws on two keys that differ only in case and that throw must not read as "no proof either way" and delete the claim
                        $currentText = Get-Content -LiteralPath $metaFinal -Raw -Encoding ascii
                        if (-not (Test-UmRunClaimNonceUnambiguous -Text $currentText)) {
                            $readSucceeded = $true
                            $ownsClaim = $false
                        } else {
                            $currentMeta = $null
                            if ($null -ne $currentText) { $currentMeta = $currentText | ConvertFrom-Json -NoEnumerate }
                            $readSucceeded = $true
                            $ownsClaim = ($null -ne $currentMeta) -and (Test-UmRunClaimIsOwn -Claim $currentMeta -Nonce $nonce)
                        }
                    } catch {
                        $readSucceeded = $false
                    }
                    if ($readSucceeded -and -not $ownsClaim) {
                        # Not this submission's own claim (an operator manually cleared it and
                        # resubmitted the same JobId) -- left untouched, never a blind delete.
                    } else {
                        try {
                            Remove-Item -LiteralPath $metaFinal -Force -ErrorAction Stop
                        } catch {
                            $metaCleanupNote = " -- additionally, inbox\$jobId.meta.json could not be removed during retraction and may outlive this refused submission"
                        }
                    }
                }
                $queuedElapsedSec = [int]([DateTimeOffset]::Now - $waitAnchor).TotalSeconds
                # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 12 (sol BLOCKER / fable MINOR, item 1):
                # this client's own rename proves the job's CONTENT can never execute now (its
                # bytes are gone from the path any agent would open by name), but it does NOT prove
                # the agent never saw this JobId at all -- a compatible agent lists its inbox once
                # per poll and processes that snapshot sequentially (verified directly against both
                # the tracked and deployed agents), so a claim marker for this id, landing from a
                # snapshot taken before this rename, can still appear afterward, and the agent can
                # still publish an honest launch-failure receipt for it. Disclosed here rather than
                # asserting a stronger "nothing was submitted" than this client can actually prove.
                throw "RETRACTED: $jobId reached its queue wait ceiling (-MaxQueueWaitSec ${MaxQueueWaitSec}s, ${queuedElapsedSec}s elapsed) with no $startedMarker marker ever appearing as of this client's own recheck, so this client withdrew it from the inbox before it could prove a claim -- the job's own script content can never execute now (its bytes are already withdrawn), but the agent's own per-poll inbox listing can be stale: a late claim marker and an honest launch-failure receipt for $jobId can still appear afterward, which does not contradict this message; not a failure, retry with a new -JobId if desired${jobTempCleanupNote}${metaCleanupNote}"
            }
            # Either the rename failed (something else already has this path -- almost certainly
            # the agent, mid-claim), or it succeeded but the marker appeared anyway (the agent
            # claimed it in the very same instant; this client's own rename may now make the
            # agent's own launch fail, but that becomes the agent's own honestly-reported receipt,
            # never this client's assertion). Either way: never declare retraction or failure while
            # the job might already be running -- switch to the claimed wait (or, GATE-2, to the
            # admission wait when the late marker says the agent is holding it in its gate).
            if ((Get-UmRunClaimState -Path $startedMarker) -in @('admission-wait', 'launching')) {
                $admissionAt = [DateTimeOffset]::Now
                continue
            }
            $claimedAt      = [DateTimeOffset]::Now
            $budgetDeadline = $claimedAt.AddSeconds($TimeoutSec)
            continue
        }
    }
    Start-Sleep -Seconds $PollSeconds
}
} catch {
    $loopErrorMessage = [string]$_.Exception.Message
    if ($loopErrorMessage -match '^(RETRACTED|UNRESOLVED):') {
        # Already one of this script's own well-formed, exhaustive outcomes -- pass through
        # unchanged, never re-wrapped.
        throw
    }
    # ATTR3-FOOTAGE-STAGE-SUBMIT-RETRY-1 round 12 (sol BLOCKER, item 3): an unanticipated share I/O
    # failure after the job was made visible (see this file's own header) -- one last look for a
    # receipt that may have landed despite it (itself guarded: a torn read while checking must not
    # crash this fallback), then UNRESOLVED, never left to escape raw or be misclassified
    # CLASS=UNKNOWN by a caller while the agent may still own the job.
    try {
        $r = Get-UmRunResultIfPresent -Path $resultFile
    } catch {
        $r = $null
    }
    if ($null -ne $r) { return $r }
    throw "UNRESOLVED: $jobId -- this client hit an unexpected error while waiting for its outcome ($($_.Exception.GetType().Name)) and is stopping, not failing: the agent may still own $jobId and its receipt may still land at $resultFile after this; not retryable on this evidence alone"
}
