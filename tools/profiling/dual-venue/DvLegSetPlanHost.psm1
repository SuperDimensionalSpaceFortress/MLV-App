# VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r2: the HOST of the leg-set planner's worker runspace (Get-DvLegSetPlan in DualVenueRunner.psm1 drives it under its gate).
# It lives apart from DualVenueRunner.psm1 because that module is a SPLICE SOURCE: tools/repo_hygiene/attr3_publish_write_scan.ps1 cannot prove the binding of any body
# spliced out of a file that names an engine type ([runspacefactory], [powershell]) or a session root ($ExecutionContext) anywhere (r1 fast-suites batch on 139ffb0f8:
# SplicedBodyScanOnRealSourcesTests). Nothing here reads a leg set or a spec: the worker does, behind the gate.
# r3 (adversary 57dd17e4 A1): DualVenueRunner.psm1 imports this module only from Get-DvLegSetPlan, behind its gate (Import-DvLegSetPlanHost), never at its own load.
# r8 (adversary 40cfccfe A1): a planner caller builds this module in memory from ONE bounded read of this file (VenueLegSpecPreflight.psm1's
# Import-VenueLegSetPlanHostWithin) and names the file the bytes came from as -HostFile. A module imported from the file itself is its own $PSCommandPath, whatever
# argument reached it (a caller's $PSDefaultParameterValues['Import-Module:ArgumentList'] never renames it: adversary 111b87c7 A9's row); -HostFile counts only in memory.
param([string]$HostFile = '')

$script:LegSetPlanHostFile = $(if ($PSCommandPath) { [string]$PSCommandPath } else { [string]$HostFile })
$script:LegSetPlanAbandonedWorkers = 0

# The worker: a FRESH runspace (no profile, no caller function can stand in for a planner command: adversary dde0f984 A6) imports the planner module by its own path and plans
# there. ($ModulePath is DualVenueRunner.psm1's own $PSCommandPath, fixed at that module's load: r1 fix 2, adversary dfb7ac4f A7.)
$script:LegSetPlanWorkerScript = @'
param([string]$ModulePath, [hashtable]$A)
$ErrorActionPreference = 'Stop'
# (the module load is a file system step too: none starts once the gate closed. r1 fix 2, adversary dfb7ac4f A1: BOTH ends are asked (the cap too), and a close seen here is
# LATCHED on the shared gate with the reason seen, exactly as Test-DvLegSetPlanGate does, which this fresh runspace cannot call before the module is loaded.
# r4 (adversary 55a889bf A2, A3): the latch is the gate's ConcurrentStack (a push is one compare-exchange that publishes; the reason is the FIRST one pushed, the bottom), so
# this check waits on no other thread; and the look is Get-DvLegSetPlanGateLook's: the wall, then the stopwatch, then the wall again when the stopwatch saw the cap)
$g = $A.Gate
$latch = $g['closed']
if ($latch.IsEmpty) {
    $wall = [DateTime]::UtcNow.Ticks; $steady = ([double]$g['sw'].Elapsed.TotalMilliseconds + [double]$g['swOffsetMs']); $capSeen = ($steady -ge [double]$g['capMs'])
    # (r5, adversary f4231a8c A3 and cd134686 A2: the wall is re-read after the stopwatch, then the stopwatch after the wall, and each end is judged on its last read; the
    # wall read is at most $wallGap old, so an end within that gap counts as seen)
    $wallGap = 0.0
    # (r6, adversary 83e30456 A2: the (wall, stopwatch) pair is retaken while its bracket is wider than 0.5 ms, as Get-DvLegSetPlanGateLook does, so a pause before the
    # wall re-read never counts the end as seen with room left)
    # (r7, adversary 663fdb9b A3, A4 sibling: retaken while wider than 0.5 ms and the cap is not seen, never a count; a pair that read the end ends the retakes, so an end
    # actually read stays seen, exactly as Get-DvLegSetPlanGateLook does)
    if ($g['endTicks'] -gt 0 -and $wall -lt $g['endTicks']) {
        do {
            $wall = [DateTime]::UtcNow.Ticks; $steadyLast = ([double]$g['sw'].Elapsed.TotalMilliseconds + [double]$g['swOffsetMs']); $wallGap = [Math]::Max(0.0, $steadyLast - $steady); $steady = $steadyLast; $capSeen = ($steady -ge [double]$g['capMs'])
            if ($wall -ge $g['endTicks']) { break }
        } while ($wallGap -gt 0.5 -and -not $capSeen)
    }
    $endSeen = ($g['endTicks'] -gt 0 -and ($wall -ge $g['endTicks'] -or (($g['endTicks'] - $wall) / 10000.0) -le $wallGap))
    # (r6, adversary f4231a8c A4: both seen -> judged on BOTH bounds of the entry bracket [endMsAtEntry, + entryGapMs], narrowed by up to 4 fresh samples while the cap lies
    # inside it, exactly as Get-DvLegSetPlanGateBothSeenWhy does; a sample that misses the interval (a stepped wall) or a cap still inside after 4 is the tie: DEADLINE)
    $why = ''
    if ($endSeen -and $capSeen) {
        $cap = [double]$g['capMs']; $lo = [double]$g['endMsAtEntry']; $hi = $lo + [Math]::Max(0.0, [double]$g['entryGapMs'])
        for ($try = 0; -not $why; $try++) {
            if ($cap -lt $lo) { $why = 'TIMEOUT'; break }
            if ($cap -ge $hi -or $try -eq 4) { $why = 'DEADLINE'; break }
            $before = ([double]$g['sw'].Elapsed.TotalMilliseconds + [double]$g['swOffsetMs']); $w = [DateTime]::UtcNow.Ticks; $after = ([double]$g['sw'].Elapsed.TotalMilliseconds + [double]$g['swOffsetMs'])
            $room = ($g['endTicks'] - $w) / 10000.0
            if ($before + $room -gt $hi -or $after + $room -lt $lo) { $why = 'DEADLINE'; break }
            $lo = [Math]::Max($lo, $before + $room); $hi = [Math]::Min($hi, $after + $room)
        }
    } elseif ($endSeen) { $why = 'DEADLINE' } elseif ($capSeen) { $why = 'TIMEOUT' }
    if ($why) { $latch.Push($why) }
}
$latched = $latch.ToArray()
if ($latched.Length -gt 0) { return [pscustomobject]@{ plan = $null; error = 'DVE_LEGSET_READ_' + $(if ([string]$latched[$latched.Length - 1] -ceq 'TIMEOUT') { 'TIMEOUT' } else { 'DEADLINE' }) + ' the leg-set planner module was not loaded: the gate had closed' } }
try { $m = Import-Module -Name $ModulePath -PassThru -Force -DisableNameChecking }
catch { return [pscustomobject]@{ plan = $null; error = "DVE_LEGSET_UNREADABLE the leg-set planner module '$ModulePath' could not be loaded ($($_.Exception.Message -replace '\s+', ' '))" } }
# r2 (adversary dc761279 A8): a module that loads but lacks the entry (a file replaced under its path) is a typed answer too, never a raw error across the runspace boundary
try { & $m { param($a) Invoke-DvLegSetPlanWorker @a } $A }
catch { [pscustomobject]@{ plan = $null; error = "DVE_LEGSET_UNREADABLE the leg-set planner module '$ModulePath' could not plan ($($_.Exception.Message -replace '\s+', ' '))" } }
'@

function Resolve-DvLegSetPlanHostPath {
    # the path as a file system path WITHOUT touching the file system, and the provider it names (adversary dde0f984 A10, dfb7ac4f A8). Throws on an unresolvable drive.
    param([Parameter(Mandatory)][string]$Path)
    $provider = $null; $drive = $null
    $fs = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path, [ref]$provider, [ref]$drive)
    [pscustomobject]@{ path = [string]$fs; provider = $(if ($null -ne $provider) { [string]$provider.Name } else { '' }) }
}

function New-DvLegSetPlanHostWorker {
    <#
    .SYNOPSIS
    r2 (adversary dc761279 A3): creates the worker runspace and starts opening it ASYNCHRONOUSLY. Open() ran the provider startup (a profile directory probe, say) on the caller,
    before any bound; the caller now waits for the open under its gate (Get-DvLegSetPlanHostWorkerState), and starts the worker only once it is Opened.
    #>
    param([Parameter(Mandatory)][string]$ModulePath, [Parameter(Mandatory)][hashtable]$Arguments)
    $rs = [runspacefactory]::CreateRunspace()
    $rs.OpenAsync()
    [pscustomobject]@{ rs = $rs; ps = $null; async = $null; modulePath = $ModulePath; arguments = $Arguments }
}

function Get-DvLegSetPlanHostWorkerState {
    # the worker runspace's state: BeforeOpen | Opening | Opened | Broken | ...
    param([Parameter(Mandatory)]$Worker)
    [string]$Worker.rs.RunspaceStateInfo.State
}

function Start-DvLegSetPlanHostWorker {
    # starts the planner on the OPENED worker runspace; the caller waits on .async under its gate
    param([Parameter(Mandatory)]$Worker)
    $ps = [powershell]::Create()
    $ps.Runspace = $Worker.rs
    [void]$ps.AddScript($script:LegSetPlanWorkerScript).AddArgument($Worker.modulePath).AddArgument($Worker.arguments)
    $Worker.ps = $ps
    $Worker.async = $ps.BeginInvoke()
}

function Stop-DvLegSetPlanHostWorker {
    <#
    .SYNOPSIS
    The gate closed with the worker still busy (a stalled step) or still opening: ABANDON it, as Invoke-VenueBoundedRead abandons a read. BeginStop only asks it to stop, and it is
    never Dispose()d (Dispose waits for a running pipeline or an opening runspace). r2 (adversary dc761279 A2): the abandonment is COUNTED, in this module and in every loaded
    VenueChain module's VenueAbandonedReads, so Complete-VenueProcess (the chain's and the batch's exit) and the single-leg wrapper (Get-DvLegSetPlanAbandonedCount) end the process
    at once instead of letting the host wait for the stuck thread at exit.
    #>
    param([Parameter(Mandatory)]$Worker)
    $script:LegSetPlanAbandonedWorkers++
    foreach ($vc in @(Get-Module -All -Name VenueChain)) { try { & $vc { $script:VenueAbandonedReads++ } } catch { } }
    if ($null -ne $Worker.ps) { try { [void]$Worker.ps.BeginStop($null, $null) } catch { } }
}

function Complete-DvLegSetPlanHostWorker {
    # r2 (adversary dc761279 A8): the answer of a worker that FINISHED: its output, or the one typed error line when EndInvoke threw; the worker is disposed either way
    param([Parameter(Mandatory)]$Worker)
    $out = @(); $err = $null
    try { $out = @($Worker.ps.EndInvoke($Worker.async)) }
    catch { $err = "the planner worker failed ($($_.Exception.Message -replace '\s+', ' '))" }
    finally { try { $Worker.ps.Dispose() } catch { }; try { $Worker.rs.Dispose() } catch { } }
    [pscustomobject]@{ out = $out; error = $err }
}

function Get-DvLegSetPlanHostAbandonedCount {
    # how many planner workers this process abandoned (each one a live thread the host would wait for at exit)
    $script:LegSetPlanAbandonedWorkers
}

function Get-DvLegSetPlanHostPath {
    # r7 fix 4: this host's own file and the commands it exports, so the runner (whose splice source may name neither the module table nor the session) checks that the
    # host it calls is the one from its own folder and has every command it calls
    # (r8: the file this module's bytes came from: its own path, or the one its bounded in-memory loader read)
    [pscustomobject]@{ path = [string]$script:LegSetPlanHostFile; exports =@($ExecutionContext.SessionState.Module.ExportedFunctions.Keys) }
}

# VENUE-LEGSET-PLANNER-BOUNDED-READ-1 r11 (adversary 7ca9d1da A3): no Export-ModuleMember. This module's top level runs NO command, only the param block, the three
# script-variable assignments above and the function definitions, because the bounded loader (VenueLegSpecPreflight.psm1's Import-VenueLegSetPlanHostWithin) refuses
# to build a host whose top level may run anything (Get-VenueLegSetPlanHostTopLevelRefusal): construction runs on the caller's thread, beyond any look of the gate, and
# even a module-qualified Export-ModuleMember resolves through a caller's global alias of that name. With no export list a module exports every function it defines
# and nothing else, which is exactly the eight commands the planner calls (Resolve-, New-, Get-...WorkerState, Start-, Stop-, Complete-, Get-...AbandonedCount and
# Get-DvLegSetPlanHostPath), so every function added here is exported.
