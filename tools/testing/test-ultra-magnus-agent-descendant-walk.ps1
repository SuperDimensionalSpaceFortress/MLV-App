[CmdletBinding()]
param(
    [string]$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path,
    # Overrides the agent under test (a RED run points this at a base agent).
    [string]$AgentScript = '',
    # Runs only the named cases (empty = all), so each can be run alone for its RED.
    [string[]]$Only = @(),
    [int]$Seed = 20261226,
    [int]$Tables = 400
)

# ULTRA-MAGNUS-AGENT-WALK-CREATION-ORDER-1: the venue agent's process-tree walk (tools/profiling/bachelor/ultra-magnus-agent.ps1) may
# only return, and so only stop, processes that its own root started. The agent's REAL functions are lifted from its AST. The synthetic
# cases replace Get-CimInstance with a process table and Stop-Process with a recorder, so they stop nothing. The live case starts its own
# parent, child and grandchild and its Stop-Process refuses every pid that it did not start.
#   reused-pid     - an older process whose dead parent had the root's (or a child's) pid is not a child
#   ring           - links that form a ring end (equal stamps and stale stamps); its own query budget and time limit
#   equal-stamp    - a child stamped like its parent is a child
#   missing-stamp  - a row, or a root, with no creation time: not stopped, and the refused row is logged by name
#   parent-gone    - a root that has ended is walked with its known start; with none nothing is taken
#   row-identity   - the identity used for the kill is the listed row's, not a later read of the pid
#   ticks          - the -OnEach tick runs before every query; one listing per walked process, one more read of a descendant with rows under it
#   owner-pid      - the quiet lease's owner check refuses a stranger and a child that has gone, and accepts the wrapper's child
#   sub-ms         - creation order holds below a millisecond
#   passed-pid     - what is listed under a pid that passed to another process during the walk is not taken
#   odd-input      - a blank parent start refuses; a caller's empty visited set still excludes the root
#   reused-mid-walk - a later descendant that took over an ended one's number during the walk is stopped, with its children
#   query-bound    - at most 1 + 2 * D queries for D processes returned; exact counts at n, 2n and 4n for a star, a chain, a ring and a reused number
#   moving-table   - generated tables that change before every query (fixed seed): no running real child is lost, and the query bound holds
#   slow-log       - a slow log append never holds up a due renew (swept) or a stop; the refusals are written after them
# equal-stamp, the first part of reused-mid-walk and live also pass on the base: they guard the side where real children must still be stopped.
#   callers       - every walk call in the agent passes the parent's start
#   property       - generated process tables (fixed seed) against the true tree each was made from
#   live           - real processes: child and grandchild are found and stopped, also after their parent ended
# Prints one JSON object; exit 1 when any case fails.

$ErrorActionPreference = 'Stop'
$agentScript = if ($AgentScript) { $AgentScript } else { Join-Path $RepoRoot 'tools\profiling\bachelor\ultra-magnus-agent.ps1' }
function Assert-True([bool]$Condition, [string]$Message) { if (-not $Condition) { throw "FAIL: $Message" } }

$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($agentScript, [ref]$tokens, [ref]$parseErrors)
Assert-True ($parseErrors.Count -eq 0) "agent parses ($($parseErrors.Count) errors)"
foreach ($name in @('Get-ProcessIdentity', 'Test-EpochMillisClose', 'Test-ProcessIdentityMatch', 'Get-DescendantProcessIdentities',
        'Stop-ProcessTree', 'Stop-VerifiedProcessIdentities', 'Test-QuietLeaseOwnerPid')) {
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name }, $true)
    Assert-True ($null -ne $fn) "agent defines $name"
    . ([scriptblock]::Create($fn.Extent.Text))
}
# Lifted when present, so an agent before it still reaches every case.
$writeFn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Write-DescendantRefusals' }, $true)
if ($null -ne $writeFn) { . ([scriptblock]::Create($writeFn.Extent.Text)) }
$script:Log =[System.Collections.Generic.List[string]]::new()
function Add-AgentLogLine([string]$Message) { $script:Log.Add($Message) }
# A base agent's walk takes no parent start; it is then called without one, so each case fails on behaviour there.
$script:HasParentStart = (Get-Command Get-DescendantProcessIdentities).Parameters.ContainsKey('ParentStartUtc')
function Invoke-Walk([int]$ParentPid, $StartUtc, [scriptblock]$OnEach = $null) {
    $a = @{ ParentProcessId = $ParentPid }
    if ($script:HasParentStart) { $a.ParentStartUtc = $StartUtc }
    if ($null -ne $OnEach) { $a.OnEach = $OnEach }
    Get-DescendantProcessIdentities @a
}

# ------------------------------------------------------------------ the synthetic process table
$script:Epoch = [datetime]::new(2026, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)
function Get-Stamp([int]$Tick) { return $script:Epoch.AddMilliseconds(16 * $Tick) }
function Get-Ms($Stamp) { if ($null -eq $Stamp) { return $null } return [DateTimeOffset]::new($Stamp).ToUnixTimeMilliseconds() }
function New-Row([int]$Id, [int]$Parent, $Tick, [string]$Name = 'x.exe') {
    $made = if ($null -eq $Tick) { $null } else { Get-Stamp ([int]$Tick) }
    return [pscustomobject]@{ ProcessId = $Id; ParentProcessId = $Parent; CreationDate = $made; ExecutablePath = "C:\fake\$Name"; CommandLine = "$Name $Id"; Name = $Name }
}
# What the queries answer from here on. A case that changes the table while a walk runs calls this from $script:BeforeAnswer.
function Set-Rows([object[]]$Rows) {
    $script:ById = @{}; $script:ByParent = @{}
    foreach ($r in $Rows) {
        $script:ById[[int]$r.ProcessId] = $r
        $k = [int]$r.ParentProcessId
        if (-not $script:ByParent.ContainsKey($k)) { $script:ByParent[$k] = [System.Collections.Generic.List[object]]::new() }
        $script:ByParent[$k].Add($r)
    }
}
# -Later: the rows a ProcessId= read answers when they differ from the listing (the pid passed to another process in between).
function Set-Table([object[]]$Rows, [object[]]$Later = @()) {
    Set-Rows $Rows
    foreach ($r in $Later) { $script:ById[[int]$r.ProcessId] = $r }
    $script:BeforeAnswer = $null   # { param($Filter) ... }: runs before each query is answered
    $script:Queries = [System.Collections.Generic.List[string]]::new()
    $script:Stopped = [System.Collections.Generic.List[int]]::new()
    $script:GonePids = @()
    $script:FailPids = @()
    $script:QueryBudget = 4 * $Rows.Count + 8
    $script:QueryClock = [Diagnostics.Stopwatch]::StartNew()
    $script:Log.Clear()
    Reset-Refusals
}
function Reset-Refusals { $script:DescendantRefusalsSeen = $null; $script:DescendantRefusalsPending = $null; $script:DescendantRefusalsLogged = $null }   # the last: before r2
# What the walks refused: written to the log, or waiting to be.
function Get-Refusals { return @(@($script:Log) + @($script:DescendantRefusalsPending) | Where-Object { $_ }) }
$script:FakeCim = {
    [CmdletBinding()]
    param([Parameter(Position = 0)][string]$ClassName, [string]$Filter)
    $script:Queries.Add($Filter)
    if ($script:Queries.Count -gt $script:QueryBudget) { throw "walk did not end: more than $($script:QueryBudget) queries" }
    if ($script:QueryClock.Elapsed.TotalSeconds -gt 20) { throw 'walk did not end: over 20 s' }
    if ($null -ne $script:BeforeAnswer) { $null = & $script:BeforeAnswer $Filter }
    if ($Filter -cmatch '^ParentProcessId=(\d+)$') { $k = [int]$Matches[1]; if ($script:ByParent.ContainsKey($k)) { return $script:ByParent[$k].ToArray() } return }
    if ($Filter -cmatch '^ProcessId=(\d+)$') { $k = [int]$Matches[1]; if ($script:FailPids -contains $k) { throw 'CIM timeout (test)' }; if ($script:ById.ContainsKey($k) -and $script:GonePids -notcontains $k) { return $script:ById[$k] } return }
    throw "unexpected filter [$Filter]"
}
$script:FakeStop = {
    [CmdletBinding()]
    param([int]$Id, [switch]$Force)
    $script:Stopped.Add($Id)
}
function Get-StoppedText { return (@($script:Stopped | Sort-Object) -join ',') }

$cases = [ordered]@{}

$cases['reused-pid'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # 100 is the root (tick 10). 200 is older: its dead parent had pid 100. 101 is the root's child; 300 is older than 101 and names pid 101.
    Set-Table @((New-Row 100 4 10 'root.exe'), (New-Row 101 100 11 'child.exe'), (New-Row 200 100 5 'stranger.exe'), (New-Row 201 200 6 'strangerkid.exe'), (New-Row 300 101 3 'older.exe'))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,101') "only the root and its child are stopped (got $(Get-StoppedText))"
    Assert-True (@($script:Log | Where-Object { $_ -match 'pid=200 name=stranger\.exe .*reason=created-before-parent' }).Count -eq 1) "the refused stranger is logged by name once: $($script:Log -join ' | ')"
    Assert-True (@($script:Log | Where-Object { $_ -match 'pid=300 name=older\.exe ' }).Count -eq 1) "the refused process under a child is logged by name: $($script:Log -join ' | ')"
    # The same refusal on the next walk (the job monitor walks every slice) is not logged again.
    $null = @(Invoke-Walk 100 (Get-Stamp 10))
    Assert-True (@(Get-Refusals | Where-Object { $_ -match 'pid=200 ' }).Count -eq 1) "a refusal is logged once, not once per walk"
}

$cases['ring'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # A stale link back to the root: the root's dead parent had pid 102, which the grandchild holds now.
    Set-Table @((New-Row 100 102 10), (New-Row 101 100 11), (New-Row 102 101 12))
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101,102') "a stale ring ends with the two real descendants (got $($got -join ','))"
    # Equal stamps: the creation rule admits every link, only the visited set ends the walk.
    Set-Table @((New-Row 100 102 10), (New-Row 101 100 10), (New-Row 102 101 10))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,101,102') "an equal-stamp ring ends, each pid once (got $(Get-StoppedText))"
    Set-Table @((New-Row 100 100 10), (New-Row 101 100 10))
    $self = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId })
    Assert-True (($self -join ',') -ceq '101') "a row that names itself as parent is not walked again (got $($self -join ','))"
}

$cases['equal-stamp'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 10), (New-Row 102 101 10))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,101,102') "children stamped like their parent are stopped (got $(Get-StoppedText))"
}

$cases['missing-stamp'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 $null 'unstamped.exe'), (New-Row 102 101 12), (New-Row 103 100 11))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,103') "a row with no creation time, and what hangs under it, is not stopped (got $(Get-StoppedText))"
    Assert-True (@($script:Log | Where-Object { $_ -match 'pid=101 name=unstamped\.exe .*reason=no-creation-time' }).Count -eq 1) "it is logged by name: $($script:Log -join ' | ')"
    Set-Table @((New-Row 100 4 $null), (New-Row 101 100 11 'kid.exe'))
    $null = Stop-ProcessTree -RootProcessId 100
    Assert-True ((Get-StoppedText) -ceq '100') "with no creation time for the root only the root is stopped (got $(Get-StoppedText))"
    Assert-True (@($script:Log | Where-Object { $_ -match 'pid=101 name=kid\.exe .*reason=parent-start-unknown' }).Count -eq 1) "the listed process is logged by name: $($script:Log -join ' | ')"
}

$cases['parent-gone'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # pid 100 has no row (the root ended).
    Set-Table @((New-Row 101 100 11), (New-Row 102 101 12), (New-Row 200 100 5 'stranger.exe'))
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101,102') "an ended root's children are found by its known start, an older process is not (got $($got -join ','))"
    Set-Table @((New-Row 101 100 11 'kid.exe'))
    $none = @(Invoke-Walk 100 $null)
    Assert-True ($none.Count -eq 0) "an ended root with no known start takes nothing (got $($none.Count))"
    Assert-True (@(Get-Refusals | Where-Object { $_ -match 'pid=101 name=kid\.exe .*reason=parent-start-unknown' }).Count -eq 1) "and names what it left: $(@(Get-Refusals) -join ' | ')"
}

$cases['row-identity'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # The listing shows the root's child at pid 101; by any later read pid 101 belongs to a newer process.
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11 'child.exe')) -Later @((New-Row 101 4 900 'newcomer.exe'))
    $walked = @(Invoke-Walk 100 (Get-Stamp 10))
    Assert-True ($walked.Count -eq 1 -and $walked[0].startEpochMs -eq (Get-Ms (Get-Stamp 11)) -and $walked[0].imagePath -ceq 'C:\fake\child.exe') "the identity is the listed row's: $($walked | ConvertTo-Json -Compress)"
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100') "the newer holder of the pid is not stopped (got $(Get-StoppedText))"
}

$cases['ticks'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 102 101 12), (New-Row 103 100 13), (New-Row 200 100 5))
    $seen = [System.Collections.Generic.List[int]]::new()
    $got = @(Invoke-Walk 100 (Get-Stamp 10) { $seen.Add($script:Queries.Count) })
    Assert-True ($got.Count -eq 3) "three descendants (got $($got.Count))"
    # One listing per walked pid, and one more read only of a descendant that had something listed under it (pid 101): never more than
    # the two queries per descendant the walk made before.
    Assert-True (($script:Queries -join ';') -ceq 'ParentProcessId=100;ParentProcessId=101;ProcessId=101;ParentProcessId=102;ParentProcessId=103') "the walk's queries: $($script:Queries -join ';')"
    Assert-True (($seen -join ',') -ceq '0,1,2,3,4') "the tick runs before each query (queries already made at each tick: $($seen -join ','))"
}

$cases['sub-ms'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # Root at .000900, an older row under its pid at .000100 and a child at .000950: one millisecond holds all three.
    $rows = @((New-Row 100 4 10 'root.exe'), (New-Row 101 100 10 'child.exe'), (New-Row 200 100 10 'stranger.exe'))
    $rows[0].CreationDate = (Get-Stamp 10).AddTicks(9000); $rows[1].CreationDate = (Get-Stamp 10).AddTicks(9500); $rows[2].CreationDate = (Get-Stamp 10).AddTicks(1000)
    Set-Table $rows
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,101') "a row older than its parent by microseconds is not stopped (got $(Get-StoppedText))"
}

$cases['passed-pid'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # 101 was the root's child when listed; by the time its own children are listed the pid is a newer process, and 200 is that one's child.
    $rows = @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 200 101 13 'foreign.exe'))
    Set-Table $rows -Later @((New-Row 101 4 12 'newcomer.exe'))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100') "nothing listed under the passed pid is stopped (got $(Get-StoppedText))"
    # A pid that is merely gone at that read keeps what was listed under it.
    Set-Table $rows
    $script:GonePids = @(101)
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101,200') "an exited child's own child is still taken (got $($got -join ','))"
    # The read that cannot say who holds 101 (it fails, or the row has no creation time) takes nothing listed under 101.
    Set-Table $rows
    $script:FailPids = @(101)
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101') "a failed second read takes nothing under the pid (got $($got -join ','))"
    Set-Table $rows -Later @((New-Row 101 4 $null 'unstamped.exe'))
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101') "a second read with no creation time takes nothing under the pid (got $($got -join ','))"
    # The newer holder started in the same millisecond as the child it replaced.
    $close = @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 200 101 11 'foreign.exe'))
    $close[1].CreationDate = (Get-Stamp 11).AddTicks(1000); $close[2].CreationDate = (Get-Stamp 11).AddTicks(11000)
    $newer = New-Row 101 4 11 'newcomer.exe'; $newer.CreationDate = (Get-Stamp 11).AddTicks(9000)
    Set-Table $close -Later @($newer)
    $got = @(Invoke-Walk 100 (Get-Stamp 10) | ForEach-Object { $_.processId } | Sort-Object)
    Assert-True (($got -join ',') -ceq '101') "a holder newer by microseconds is another process (got $($got -join ','))"
    # A real child of 101, created before the newer holder existed, is still taken, with what hangs under it.
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 102 101 12 'real.exe'), (New-Row 103 102 20), (New-Row 200 101 16 'foreign.exe')) -Later @((New-Row 101 4 15 'newcomer.exe'))
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ((Get-StoppedText) -ceq '100,102,103') "children older than the newer holder are stopped, its own is not (got $(Get-StoppedText))"
}

$cases['odd-input'] = {
    Set-Item function:Get-CimInstance $script:FakeCim
    Set-Table @((New-Row 101 100 5 'stranger.exe'))
    Assert-True (@(Invoke-Walk 100 ' ').Count -eq 0) "a blank parent start is unknown, not zero"
    Set-Table @((New-Row 100 100 10), (New-Row 101 100 10))
    $a = @{ ParentProcessId = 100; ParentStartUtc = (Get-Stamp 10).ToString('o') }
    $a.Visited = if ((Get-Command Get-DescendantProcessIdentities).Parameters['Visited'].ParameterType -eq [hashtable]) { @{} } else { [System.Collections.Generic.HashSet[int]]::new() }
    $got = @(Get-DescendantProcessIdentities @a | ForEach-Object { $_.processId })
    Assert-True (($got -join ',') -ceq '101') "the root is not its own descendant with a caller's empty visited set; a start given as text is read (got $($got -join ','))"
}

$cases['owner-pid'] = {
    Set-Item function:Get-CimInstance $script:FakeCim
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 200 100 5 'stranger.exe'))
    $lease = [pscustomobject]@{ pid = 100; identity = [pscustomobject]@{ startUtc = (Get-Stamp 10).ToString('o'); startEpochMs = (Get-Ms (Get-Stamp 10)) }; proc = $null }
    Assert-True ((Test-QuietLeaseOwnerPid -Lease $lease -OwnerPid 101).ok) "the wrapper's child is the lease owner"
    Assert-True (-not (Test-QuietLeaseOwnerPid -Lease $lease -OwnerPid 200).ok) "an older process that names the wrapper's pid is not"
    $script:GonePids = @(101)
    Assert-True (-not (Test-QuietLeaseOwnerPid -Lease $lease -OwnerPid 101).ok) "a child that was listed and has gone is not a live owner"
    $script:GonePids = @()
    # The pid's newer holder, started in the same millisecond, is not the listed child.
    $listed = New-Row 101 100 11; $listed.CreationDate = (Get-Stamp 11).AddTicks(1000)
    $newer = New-Row 101 4 11; $newer.CreationDate = (Get-Stamp 11).AddTicks(9000)
    Set-Table @((New-Row 100 4 10), $listed) -Later @($newer)
    Assert-True (-not (Test-QuietLeaseOwnerPid -Lease $lease -OwnerPid 101).ok) "a newer holder of the pid, microseconds apart, is not the owner"
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 200 100 5 'stranger.exe'))
    # The identity read failed at launch: the held Process object still knows the start.
    $held = [pscustomobject]@{ pid = 100; identity = [pscustomobject]@{ startUtc = $null; startEpochMs = $null }; proc = [pscustomobject]@{ StartTime = (Get-Stamp 10) } }
    Assert-True ((Test-QuietLeaseOwnerPid -Lease $held -OwnerPid 101).ok) "the wrapper's child is accepted by the held Process's start"
    Assert-True (-not (Test-QuietLeaseOwnerPid -Lease $held -OwnerPid 200).ok) "and the stranger is still refused"
    # The number passed from one descendant to a later one during the walk: both are listed, and the live one is the owner.
    Set-Table @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 102 100 12), (New-Row 201 101 13 'old.exe'))
    $script:BeforeAnswer = { param($Filter) if ($Filter -ceq 'ParentProcessId=102') { Set-Rows @((New-Row 100 4 10), (New-Row 101 100 11), (New-Row 102 100 12), (New-Row 201 102 16 'new.exe')) } }
    Assert-True ((Test-QuietLeaseOwnerPid -Lease $lease -OwnerPid 201).ok) "the later descendant that took the number over is the owner"
}

$cases['reused-mid-walk'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    $base = @((New-Row 100 4 0 'root.exe'), (New-Row 101 100 1 'a.exe'), (New-Row 102 100 2 'b.exe'))
    # Pass 3 A1: 101 lists 201 (old), which ends; then 102 lists a new 201.
    Set-Table @($base + (New-Row 201 101 3 'old.exe'))
    $script:BeforeAnswer = { param($Filter) if ($Filter -ceq 'ParentProcessId=102') { Set-Rows @($base + (New-Row 201 102 6 'new.exe')) } }
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 0))
    Assert-True ((Get-StoppedText) -ceq '100,101,102,201') "the later child that took the number over is stopped (got $(Get-StoppedText))"
    # Its own child too, and a late child of the older holder that only this second listing shows; a stranger older than both holders is not.
    Set-Table @($base + (New-Row 201 101 3 'old.exe'))
    $script:BeforeAnswer = { param($Filter) if ($Filter -ceq 'ParentProcessId=102') {
            Set-Rows @($base + (New-Row 201 102 6 'new.exe') + (New-Row 301 201 7 'newkid.exe') + (New-Row 302 201 5 'latekid.exe') + (New-Row 303 201 -4 'stranger.exe')) } }
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 0))
    Assert-True ((Get-StoppedText) -ceq '100,101,102,201,301,302') "the later holder's child and the older holder's late child are stopped, a stranger is not (got $(Get-StoppedText))"
    # A ring through the reused number: each (pid, stamp) is walked once, so it ends.
    Set-Table @($base + (New-Row 201 101 3 'old.exe'))
    $script:BeforeAnswer = { param($Filter) if ($Filter -ceq 'ParentProcessId=102') { Set-Rows @((New-Row 100 4 0), (New-Row 101 201 6), (New-Row 102 100 2), (New-Row 201 102 6), (New-Row 202 101 6)) } }
    $script:QueryBudget = 60
    $null = @(Invoke-Walk 100 (Get-Stamp 0))
    $lists = @($script:Queries | Where-Object { $_ -like 'ParentProcessId=*' } | Group-Object | ForEach-Object { "$($_.Name)x$($_.Count)" } | Sort-Object)
    Assert-True (($lists -join ';') -ceq 'ParentProcessId=100x1;ParentProcessId=101x2;ParentProcessId=102x1;ParentProcessId=201x2;ParentProcessId=202x1') "one listing per process, two for a number two processes had: $($lists -join ';')"
}

$cases['query-bound'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    # At most 1 + 2 * D queries, D = different processes returned. Exact counts at n, 2n and 4n for each shape.
    foreach ($n in 8, 16, 32) {
        $shapes = [ordered]@{
            star  = @{ rows = @((New-Row 100 4 0)) + @(1..$n | ForEach-Object { New-Row (1000 + $_) 100 $_ }); found = $n; queries = 1 + $n }
            chain = @{ rows = @((New-Row 100 4 0)) + @(1..$n | ForEach-Object { New-Row (1000 + $_) $(if ($_ -eq 1) { 100 } else { 999 + $_ }) $_ }); found = $n; queries = 2 * $n }
            ring  = @{ rows = @((New-Row 100 (1000 + $n) 0)) + @(1..$n | ForEach-Object { New-Row (1000 + $_) $(if ($_ -eq 1) { 100 } else { 999 + $_ }) 0 }); found = $n; queries = 2 * $n }
            # n children, and under each of them the number 5000 is a different process.
            reuse = @{ rows = @((New-Row 100 4 0)) + @(1..$n | ForEach-Object { New-Row (1000 + $_) 100 $_ }); found = 2 * $n; queries = 1 + 3 * $n }
        }
        foreach ($shape in $shapes.Keys) {
            $s = $shapes[$shape]
            Set-Table $s.rows
            $script:QueryBudget = 8 * $n + 8
            if ($shape -ceq 'reuse') {
                $script:BeforeAnswer = { param($Filter) if ($Filter -cmatch '^ParentProcessId=(1\d\d\d)$') { Set-Rows @($s.rows + (New-Row 5000 ([int]$Matches[1]) (100 + [int]$Matches[1]))) } }
            }
            $got = @(Invoke-Walk 100 (Get-Stamp 0))
            $different = @($got | ForEach-Object { "$($_.processId)/$($_.startUtc)" } | Sort-Object -Unique).Count
            Assert-True ($got.Count -eq $s.found -and $different -eq $got.Count) "$shape n=${n}: each process is returned once (got $($got.Count), different $different, want $($s.found))"
            Assert-True ($script:Queries.Count -eq $s.queries -and $script:Queries.Count -le 1 + 2 * $different) "$shape n=${n}: queries=$($script:Queries.Count) want $($s.queries), bound $(1 + 2 * $different)"
        }
    }
}

$cases['moving-table'] = {
    # The property under change: a process table that moves before EVERY query (starts, ends, numbers given out again), against the true links.
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    $rng = [System.Random]::new($Seed + 1)
    $seen = @{ twice = 0; returned = 0 }
    for ($t = 0; $t -lt $Tables; $t++) {
        $script:Alive = [System.Collections.Generic.Dictionary[int, object]]::new()
        $script:Tick = 1
        $script:Listed = [System.Collections.Generic.HashSet[object]]::new()   # nodes shown under their number's listing
        $root = [pscustomobject]@{ Id = 100; ParentId = 4; Tick = 1; Parent = $null }
        $script:Alive[100] = $root
        $move = {
            $keys = @($script:Alive.Keys | Sort-Object)
            if ($script:Alive.Count -lt 3 -or ($rng.NextDouble() -lt 0.55 -and $script:Alive.Count -lt 10)) {
                $free = @(100..110 | Where-Object { -not $script:Alive.ContainsKey($_) })
                $id = [int]$free[$rng.Next($free.Count)]
                $script:Tick++
                $parent = $script:Alive[$keys[$rng.Next($keys.Count)]]
                $script:Alive[$id] = [pscustomobject]@{ Id = $id; ParentId = $parent.Id; Tick = $script:Tick; Parent = $parent }
            }
            else {
                $victim = [int]$keys[$rng.Next($keys.Count)]
                if ($victim -ne 100) { [void]$script:Alive.Remove($victim); $script:Tick++ }   # the root stays: its caller holds it
            }
        }
        for ($i = 0; $i -lt 25; $i++) { & $move }
        Set-Table @($script:Alive.Values | ForEach-Object { New-Row $_.Id $_.ParentId $_.Tick })
        $script:QueryBudget = 400
        $script:Moves = 0
        $script:BeforeAnswer = {
            param($Filter)
            if ($script:Moves -lt 60) { $script:Moves++; & $move; Set-Rows @($script:Alive.Values | ForEach-Object { New-Row $_.Id $_.ParentId $_.Tick }) }
            if ($Filter -cmatch '^ParentProcessId=(\d+)$') { $p = [int]$Matches[1]; foreach ($n in $script:Alive.Values) { if ($n.ParentId -eq $p) { [void]$script:Listed.Add($n) } } }
        }
        $got = @(Invoke-Walk 100 (Get-Stamp 1))
        $keysGot = @($got | ForEach-Object { "$($_.processId)/$($_.startEpochMs)" })
        $set = [System.Collections.Generic.HashSet[string]]::new([string[]]$keysGot)
        $isGot = { param($n) [object]::ReferenceEquals($n, $root) -or $set.Contains("$($n.Id)/$(Get-Ms (Get-Stamp $n.Tick))") }
        $where = "table $t seed $Seed got [$($keysGot -join ' ')] queries [$($script:Queries -join ';')]"
        Assert-True ($set.Count -eq $got.Count) "each process is returned once: $where"
        Assert-True ($script:Queries.Count -le 1 + 2 * $got.Count) "at most 1 + 2 * $($got.Count) queries, made $($script:Queries.Count): $where"
        # Nothing real is lost: a process still running at the end, shown in a listing, whose true parent was taken, is taken.
        foreach ($n in $script:Alive.Values) {
            if ($null -eq $n.Parent -or -not $script:Listed.Contains($n) -or -not (& $isGot $n.Parent)) { continue }
            Assert-True (& $isGot $n) "a running child $($n.Id)@$($n.Tick) of a taken $($n.Parent.Id)@$($n.Parent.Tick) is taken: $where"
        }
        $seen.returned += $got.Count
        if (@($got | Group-Object processId | Where-Object { $_.Count -gt 1 }).Count -gt 0) { $seen.twice++ }
    }
    Assert-True ($seen.twice -gt 20 -and $seen.returned -gt $Tables) "the tables hold numbers that two descendants had in one walk: $($seen | ConvertTo-Json -Compress)"
}

$cases['slow-log'] = {
    # Pass 3 A4: a refused row's log line must not hold up a due renew. A model of the job monitor on a fake clock: walk (tick before each
    # query), tick, 5 s wait. The renew may start late by one query or one wait, never by the log. Swept: when the renew comes due, the log
    # append's cost and the query's cost.
    $script:Clock = 0.0
    $script:LogCost = 0.0
    $script:OpCost = 0.0
    Set-Item function:Get-CimInstance { [CmdletBinding()] param([Parameter(Position = 0)][string]$ClassName, [string]$Filter) $script:Clock += $script:OpCost; & $script:FakeCim $ClassName -Filter $Filter }
    Set-Item function:Add-AgentLogLine { param([string]$Message) $script:Clock += $script:LogCost; $script:Log.Add($Message) }
    Set-Item function:Stop-Process $script:FakeStop
    $rows = @((New-Row 100 4 10), (New-Row 200 100 5 'stranger.exe'), (New-Row 101 100 11), (New-Row 102 101 12), (New-Row 201 101 4 'stranger2.exe'))
    $points = 0
    $late = [System.Collections.Generic.List[string]]::new()
    foreach ($op in 0.01, 1.0, 9.0) {
        foreach ($cost in 0.0, 1.0, 40.0, 100.0, 200.0) {
            $slice = 5 * $op + 5
            for ($k = 0; $k -le 24; $k++) {
                $due = 29.0 + ($k / 12.0) * $slice   # from before the first query to past the second slice
                Set-Table $rows
                $script:Clock = 29.0; $script:LogCost = $cost; $script:OpCost = $op; $script:RenewedAt = $null
                $tick = { if ($null -eq $script:RenewedAt -and $script:Clock -ge $due) { $script:RenewedAt = $script:Clock } }
                for ($s = 0; $s -lt 40 -and $null -eq $script:RenewedAt; $s++) {
                    $null = @(Invoke-Walk 100 (Get-Stamp 10) $tick)
                    & $tick
                    $script:Clock += 5
                }
                $points++
                $wait = if ($null -eq $script:RenewedAt) { [double]::PositiveInfinity } else { $script:RenewedAt - $due }
                if ($wait -gt [Math]::Max($op, 5.0) + 0.001) { $late.Add("op=$op log=$cost due=$([Math]::Round($due, 2)) late=$([Math]::Round($wait, 1))") }
            }
        }
    }
    Assert-True ($late.Count -eq 0) "$($late.Count) of $points points start the renew late; first: $(@($late | Select-Object -First 3) -join ' | ')"
    # The lines are not lost, and a stop does not wait for them: they are written after it.
    Set-Table $rows
    $script:StoppedAtLog = -1
    Set-Item function:Add-AgentLogLine { param([string]$Message) if ($script:StoppedAtLog -lt 0) { $script:StoppedAtLog = $script:Stopped.Count }; $script:Log.Add($Message) }
    $null = Stop-ProcessTree -RootProcessId 100 -RootStartEpochMs (Get-Ms (Get-Stamp 10))
    Assert-True ($script:StoppedAtLog -eq 3 -and @($script:Log | Where-Object { $_ -match 'pid=(200|201) .*seenUtc=' }).Count -eq 2) "both refusals are written, after the three stops (stops before the first line: $($script:StoppedAtLog)): $($script:Log -join ' | ')"
    # In the agent: the job writes them once it has ended, and its monitor loop never does.
    $job = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Invoke-QueuedJob' }, $true)
    $isWrite = { param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Write-DescendantRefusals' }
    $loops = @($job.FindAll({ param($n) $n -is [System.Management.Automation.Language.WhileStatementAst] }, $true))
    $finals = @($job.FindAll({ param($n) $n -is [System.Management.Automation.Language.TryStatementAst] -and $null -ne $n.Finally }, $true) | ForEach-Object { $_.Finally })
    Assert-True (@($loops | Where-Object { @($_.FindAll($isWrite, $true)).Count -gt 0 }).Count -eq 0) "no loop of Invoke-QueuedJob writes the refusals"
    Assert-True (@($finals | Where-Object { @($_.FindAll($isWrite, $true)).Count -gt 0 }).Count -eq 1) "Invoke-QueuedJob writes the refusals in the finally that ends the job"
}

$cases['callers'] = {
    $calls = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Get-DescendantProcessIdentities' }, $true))
    Assert-True ($calls.Count -ge 5) "the walk's call sites are found (got $($calls.Count))"
    $bare = @($calls | Where-Object { @($_.CommandElements | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] -and $_.ParameterName -eq 'ParentStartUtc' }).Count -ne 1 })
    Assert-True ($bare.Count -eq 0) "every walk call passes -ParentStartUtc; without: $(@($bare | ForEach-Object { "line $($_.Extent.StartLineNumber)" }) -join ', ')"
}

$cases['property'] = {
    Set-Item function:Get-CimInstance $script:FakeCim; Set-Item function:Stop-Process $script:FakeStop
    $rng = [System.Random]::new($Seed)
    $seenHazard = @{ stale = 0; equal = 0; blank = 0; gone = 0; deep = 0 }
    for ($t = 0; $t -lt $Tables; $t++) {
        # A small pid pool, so pids are reused. A node knows its TRUE parent; the table keeps only the parent's number.
        $pool = 100..113
        $alive = [System.Collections.Generic.Dictionary[int, object]]::new()
        $tick = 1
        $alive[100] = [pscustomobject]@{ Id = 100; ParentId = 4; Tick = $tick; Parent = $null; Alive = $true }
        for ($step = 0; $step -lt 60; $step++) {
            $keys = @($alive.Keys | Sort-Object)
            if (($rng.NextDouble() -lt 0.55 -and $alive.Count -lt $pool.Count) -or $alive.Count -lt 2) {
                $parent = $alive[$keys[$rng.Next($keys.Count)]]
                $free = @($pool | Where-Object { -not $alive.ContainsKey($_) })
                $id = [int]$free[$rng.Next($free.Count)]
                $tick += $rng.Next(0, 2)      # 0: stamped like the process before it
                $alive[$id] = [pscustomobject]@{ Id = $id; ParentId = $parent.Id; Tick = $tick; Parent = $parent; Alive = $true }
            }
            else {
                $victim = [int]$keys[$rng.Next($keys.Count)]
                $alive[$victim].Alive = $false
                [void]$alive.Remove($victim)
                $tick += 1                    # a pid is given out again only at a later tick
            }
        }
        $keys = @($alive.Keys | Sort-Object)
        # Prefer a root with something listed under its number.
        $withKids = @($keys | Where-Object { $k = $_; @($alive.Values | Where-Object { $_.ParentId -eq $k }).Count -gt 0 })
        $rootId = if ($withKids.Count -gt 0) { [int]$withKids[$rng.Next($withKids.Count)] } else { [int]$keys[0] }
        $root = $alive[$rootId]
        $blank = [System.Collections.Generic.HashSet[int]]::new()
        if ($rng.NextDouble() -lt 0.4) { foreach ($k in $keys) { if ($k -ne $rootId -and $rng.NextDouble() -lt 0.2) { [void]$blank.Add($k) } } }
        $gone = $rng.NextDouble() -lt 0.25    # the root ended; the agent's handle keeps its pid from being given out
        $rows = @(foreach ($k in $keys) { if ($gone -and $k -eq $rootId) { continue }; $n = $alive[$k]; New-Row $n.Id $n.ParentId $(if ($blank.Contains($k)) { $null } else { $n.Tick }) })

        # Oracle, from the true tree alone: every link up to the root is a live process with a stamp.
        $want = [System.Collections.Generic.List[int]]::new()
        foreach ($k in $keys) {
            if ($k -eq $rootId) { continue }
            $n = $alive[$k]; $depth = 0
            while ($null -ne $n -and -not [object]::ReferenceEquals($n, $root)) {
                if (-not $n.Alive -or $blank.Contains($n.Id)) { $n = $null; break }
                $n = $n.Parent; $depth++
            }
            if ($null -ne $n) { $want.Add($k); if ($depth -gt 1) { $seenHazard.deep++ }; if ($alive[$k].Tick -eq $alive[$k].Parent.Tick) { $seenHazard.equal++ } }
        }
        foreach ($k in $keys) { $n = $alive[$k]; if ($null -ne $n.Parent -and $alive.ContainsKey($n.ParentId) -and -not [object]::ReferenceEquals($alive[$n.ParentId], $n.Parent)) { $seenHazard.stale++ } }
        $seenHazard.blank += $blank.Count; if ($gone) { $seenHazard.gone++ }

        Set-Table $rows
        $rootMs = Get-Ms (Get-Stamp $root.Tick)
        $listing = "table $t seed $Seed root $rootId gone=$gone rows " + (@($rows | ForEach-Object { "$($_.ProcessId)<$($_.ParentProcessId)@$(if ($null -eq $_.CreationDate) { 'none' } else { Get-Ms $_.CreationDate })" }) -join ' ')
        if ($gone) {
            $got = @(Invoke-Walk $rootId (Get-Stamp $root.Tick) | ForEach-Object { [int]$_.processId })
        }
        else {
            $null = Stop-ProcessTree -RootProcessId $rootId -RootStartEpochMs $rootMs
            Assert-True ($script:Stopped.Contains($rootId)) "the root is stopped: $listing"
            $got = @($script:Stopped | Where-Object { $_ -ne $rootId })
        }
        $gotText = @($got | Sort-Object) -join ','
        $wantText = @($want | Sort-Object) -join ','
        Assert-True ($gotText -ceq $wantText) "got [$gotText] want [$wantText]: $listing"
        $listed = @($script:Queries | Where-Object { $_ -like 'ParentProcessId=*' })
        Assert-True ($listed.Count -eq $want.Count + 1 -and @($listed | Sort-Object -Unique).Count -eq $listed.Count) "one listing query per walked pid ($($listed -join ';')): $listing"
    }
    Assert-True ($seenHazard.stale -gt 50 -and $seenHazard.equal -gt 20 -and $seenHazard.blank -gt 50 -and $seenHazard.gone -gt 20 -and $seenHazard.deep -gt 50) "the tables hold the hazards: $($seenHazard | ConvertTo-Json -Compress)"
    $script:PropertyHazards = $seenHazard
}

$cases['live'] = {
    $pwshPath = (Get-Process -Id $PID).Path
    $dir = Join-Path ([IO.Path]::GetTempPath()) ("um-agent-walk-{0}-{1}" -f $PID, [guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    # Each level writes its pid, starts the next and sleeps a bounded time, so nothing outlives the test by much.
    $node = @'
param([string]$Dir, [string]$Level)
[IO.File]::WriteAllText((Join-Path $Dir "$Level.tmp"), "$PID $([Diagnostics.Process]::GetCurrentProcess().StartTime.ToUniversalTime().Ticks)")
Move-Item -LiteralPath (Join-Path $Dir "$Level.tmp") -Destination (Join-Path $Dir "$Level.pid")
$next = @{ parent = 'child'; child = 'grandchild' }[$Level]
if ($next) {
    $si = [Diagnostics.ProcessStartInfo]::new((Get-Process -Id $PID).Path)
    $si.UseShellExecute = $false
    foreach ($a in @('-NoProfile', '-NonInteractive', '-File', $PSCommandPath, '-Dir', $Dir, '-Level', $next)) { [void]$si.ArgumentList.Add($a) }
    [void][Diagnostics.Process]::Start($si)
}
Start-Sleep -Seconds 90
'@
    $nodePath = Join-Path $dir 'node.ps1'
    [IO.File]::WriteAllText($nodePath, $node, [Text.UTF8Encoding]::new($false))
    $own = [System.Collections.Generic.HashSet[int]]::new()
    $held = [System.Collections.Generic.List[System.Diagnostics.Process]]::new()
    $foreign = [System.Collections.Generic.List[string]]::new()
    # The guard: only a pid this case started is ever stopped, whatever the walk returns.
    function Stop-Process {
        [CmdletBinding()]
        param([int]$Id, [switch]$Force)
        if ($own.Contains($Id)) { Microsoft.PowerShell.Management\Stop-Process -Id $Id -Force -ErrorAction Stop; return }
        $foreign.Add("$((Microsoft.PowerShell.Management\Get-Process -Id $Id -ErrorAction SilentlyContinue).ProcessName):$Id")
        throw "test guard: pid $Id was not started by this test"
    }
    function Start-Trio([string]$Sub) {
        $d = Join-Path $dir $Sub
        New-Item -ItemType Directory -Force -Path $d | Out-Null
        $si = [Diagnostics.ProcessStartInfo]::new($pwshPath)
        $si.UseShellExecute = $false
        $si.CreateNoWindow = $true
        foreach ($a in @('-NoProfile', '-NonInteractive', '-File', $nodePath, '-Dir', $d, '-Level', 'parent')) { [void]$si.ArgumentList.Add($a) }
        $p = [Diagnostics.Process]::Start($si)
        $held.Add($p); [void]$own.Add($p.Id)
        $ids = @{ parent = $p.Id }
        $sw = [Diagnostics.Stopwatch]::StartNew()
        foreach ($level in @('child', 'grandchild')) {
            $file = Join-Path $d "$level.pid"
            while (-not (Test-Path -LiteralPath $file)) { Assert-True ($sw.Elapsed.TotalSeconds -lt 60) "the $level process started within 60 s"; Start-Sleep -Milliseconds 100 }
            $written = [IO.File]::ReadAllText($file) -split ' '
            $ids[$level] = [int]$written[0]
            $q = [Diagnostics.Process]::GetProcessById($ids[$level]); $null = $q.SafeHandle
            # The pid is claimed only when the handle's process is the one that wrote the file.
            Assert-True ($q.StartTime.ToUniversalTime().Ticks -eq [long]$written[1]) "pid $($q.Id) is still the $level process"
            $held.Add($q); [void]$own.Add($q.Id)
        }
        return [pscustomobject]@{ root = $p; child = $held[$held.Count - 2]; grandchild = $held[$held.Count - 1]; ids = $ids }
    }
    function Get-Unexpected($Walked, $Trio) {
        return @($Walked | Where-Object { $_.processId -ne $Trio.ids.child -and $_.processId -ne $Trio.ids.grandchild -and [IO.Path]::GetFileName([string]$_.imagePath) -ne 'conhost.exe' } | ForEach-Object { "$($_.processId):$($_.imagePath)" })
    }
    try {
        Reset-Refusals
        # 1. A live parent: the whole tree is found and stopped, as a cancel or a timeout does it.
        $a = Start-Trio 'a'
        $identity = Get-ProcessIdentity -ProcessId $a.root.Id
        $walked = @(Invoke-Walk $a.root.Id $identity.startUtc)
        $pids = @($walked | ForEach-Object { $_.processId })
        Assert-True ($pids -contains $a.ids.child -and $pids -contains $a.ids.grandchild) "child $($a.ids.child) and grandchild $($a.ids.grandchild) are found (got $($pids -join ',')); log: $(@(Get-Refusals) -join ' | ')"
        Assert-True (@(Get-Unexpected $walked $a).Count -eq 0) "nothing else is taken: $(@(Get-Unexpected $walked $a) -join ', ')"
        $null = Stop-ProcessTree -RootProcessId $a.root.Id -RootStartEpochMs $identity.startEpochMs
        foreach ($p in @($a.root, $a.child, $a.grandchild)) { Assert-True ($p.WaitForExit(15000)) "pid $($p.Id) of the live tree is stopped" }
        # 2. A parent that has ended: its start comes from the held Process object, as the job monitor reads it.
        $b = Start-Trio 'b'
        $b.root.Kill(); Assert-True ($b.root.WaitForExit(15000)) "the second parent ended"
        $left = @(Invoke-Walk $b.root.Id $b.root.StartTime.ToUniversalTime())
        $leftIds = @($left | ForEach-Object { $_.processId })
        Assert-True ($leftIds -contains $b.ids.child -and $leftIds -contains $b.ids.grandchild) "an ended parent's child and grandchild are found (got $($leftIds -join ',')); log: $(@(Get-Refusals) -join ' | ')"
        Assert-True (@(Get-Unexpected $left $b).Count -eq 0) "nothing else is taken: $(@(Get-Unexpected $left $b) -join ', ')"
        $null = Stop-VerifiedProcessIdentities -Identities $left
        foreach ($p in @($b.child, $b.grandchild)) { Assert-True ($p.WaitForExit(15000)) "pid $($p.Id) left by the ended parent is stopped" }
        Assert-True (@($foreign | Where-Object { $_ -notlike 'conhost:*' }).Count -eq 0) "no stop was asked for a process this test did not start: $($foreign -join ', ')"
    }
    finally {
        foreach ($p in $held) { try { if (-not $p.HasExited) { $p.Kill() } } catch { }; try { $p.Dispose() } catch { } }
        Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$unknown = @($Only | Where-Object { -not $cases.Contains($_) })
Assert-True ($unknown.Count -eq 0) "unknown case name(s): $($unknown -join ', ')"
$results = [ordered]@{}
$failed = 0
foreach ($name in @($cases.Keys)) {
    if ($Only.Count -gt 0 -and $Only -notcontains $name) { continue }
    [Console]::Error.WriteLine("SUITE-PROGRESS descendant-walk case=$name")
    try { $null = & $cases[$name]; $results[$name] = 'PASS' }
    catch { $failed++; $results[$name] = [string]$_.Exception.Message }
}
[ordered]@{ status = $(if ($failed -eq 0) { 'PASS' } else { 'FAIL' }); failed = $failed; seed = $Seed; tables = $Tables; cases = $results } | ConvertTo-Json -Depth 4
exit $(if ($failed -eq 0) { 0 } else { 1 })
