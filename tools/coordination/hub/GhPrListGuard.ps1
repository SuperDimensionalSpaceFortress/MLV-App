# GhPrListGuard.ps1 - GH-PR-LIST-GRAPHQL-EMPTY-FAILCLOSED-1 r1 (queued 2026-12-14T08:51:30Z). Dot-source it; it defines functions only (no param block, no side effect).
# MEASURED (2026-12-14 08:45Z..09:49Z): `gh pr list -R SuperDimensionalSpaceFortress/MLV-App` answered `[]` with exit 0 for --state open and --state all at every -L, and a GraphQL
# repository.pullRequests(states:OPEN){totalCount} answered 0, while REST repos/<repo>/pulls?state=open answered rows and `gh pr view 1091` resolved (GraphQL budget 4253/5000, not
# throttling). An empty list read that SUCCEEDED was trusted as "no open PR" by the reconciler (successor arm, owner-PR resolve, restart continuation), the card queue, the CoS scan,
# the draft scan and the merge-enqueue stacked gate.
# RULE: a PR list read that succeeded with ZERO rows is never "no PR" by itself. The caller passes it here BEFORE acting on it:
#   1. ONE bounded REST read `gh api repos/<repo>/pulls?state=<open|closed|all>&per_page=1` (merged -> closed).
#      - REST fails / unparsable                 -> UNKNOWN, line `GH_PR_LIST_UNVERIFIED source=<s> list=0 rest=failed state=<st> reason=<r>`
#      - REST empty                               -> EMPTY (the list really is empty)
#      - REST has a row, unfiltered list read     -> UNKNOWN, line `GH_PR_LIST_CONTRADICTION source=<s> list=0 rest=1 state=<st> repo=<repo>`
#   2. A FILTERED read (-Filtered: --head / --draft / --search) can be legitimately empty while the repo has PRs, so when REST has a row ONE more read asks the same list API
#      unfiltered (`gh pr list --state <st> --limit 1 --json number`): a row -> EMPTY (the list API sees PRs; the filter excluded them); zero rows -> UNKNOWN CONTRADICTION
#      (`... list=0 rest=1 probe=0 filtered=1 ...`); a failure -> UNKNOWN UNVERIFIED.
# The caller fails closed on UNKNOWN: it arms nothing, dispatches nothing, and reports the read as unknown (its own existing gh-failed path).
# Returns [pscustomobject]@{ Verdict = 'EMPTY'|'UNKNOWN'; Reason = 'rest-empty'|'filter-excluded'|'contradiction'|'rest-failed'|'probe-failed'; Line = '<typed line, empty for EMPTY>' }.
# The caller prints Line (the guard never writes to a stream, so a caller whose stdout is parsed decides where it goes).
# Runners: -Runner { param([string[]]$GhArgs, [int]$TimeoutSec) -> object with ok / out / err } is the caller's own bounded gh (its own test seam); -Fixture @{ rest = '<json>'|$null;
# probe = '<json>'|$null } answers from text ($null = a failed call) for a caller in fixture mode. With neither, Invoke-GhPrListGuardGh runs gh (ProcessStartInfo, bounded).
# TEST SEAM: Invoke-GhPrListGuardGh runs `pwsh -File $env:GH_PR_LIST_GUARD_FAKE_GH <args>` instead of gh ONLY when the file '.gh-pr-list-guard.sandbox' sits beside THIS file;
# the live hub-tools never holds it (a test harness copies hub-tools to its own scratch root and creates it there). ASCII only, PowerShell 7.
$script:GhPrListGuardHome = $PSScriptRoot
function Invoke-GhPrListGuardGh {
    param([string[]]$GhArgs, [int]$TimeoutSec = 15)
    $exe = 'gh'; $pre = @()
    $fake = [string]$env:GH_PR_LIST_GUARD_FAKE_GH
    $sentinel = Join-Path ([string]$script:GhPrListGuardHome) '.gh-pr-list-guard.sandbox'
    if ($fake -and [string]$script:GhPrListGuardHome -and [IO.File]::Exists($sentinel)) {
        $exe = if ([Environment]::ProcessPath -and [IO.Path]::GetFileNameWithoutExtension([Environment]::ProcessPath) -ieq 'pwsh') { [Environment]::ProcessPath } else { 'pwsh' }
        $pre = @('-NoProfile', '-NonInteractive', '-File', $fake)
    }
    try {
        $psi = [Diagnostics.ProcessStartInfo]::new($exe)
        foreach ($a in @($pre) + @($GhArgs)) { $psi.ArgumentList.Add([string]$a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
        # ONE time budget for the whole call: the start, the process wait and the drain of BOTH pipes. A process that gh started can keep a pipe open after gh has exited,
        # so .Result is read only from a task that is complete (KEY-WATCHER-WAITS-FOR-A-READER-IN-ITS-TREE-1 r4).
        $limit = [Math]::Max(1, $TimeoutSec)
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $p = [Diagnostics.Process]::Start($psi)
        $o = $p.StandardOutput.ReadToEndAsync(); $e = $p.StandardError.ReadToEndAsync()
        if (-not $p.WaitForExit([int][Math]::Max(0, $limit * 1000 - $clock.ElapsedMilliseconds))) { try { $p.Kill($true) } catch {}; return [pscustomobject]@{ ok = $false; out = ''; err = "timeout after ${limit}s" } }
        [void][Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($o, $e), [int][Math]::Max(0, $limit * 1000 - $clock.ElapsedMilliseconds))
        $open = @(if (-not $o.IsCompleted) { 'stdout' }; if (-not $e.IsCompleted) { 'stderr' })
        if ($open.Count) { try { $p.Kill($true) } catch {}; return [pscustomobject]@{ ok = $false; out = ''; err = "timeout after ${limit}s: $($open -join ' and ') pipe still open after the process exited" } }
        return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = [string]$o.Result; err = $(if ($p.ExitCode -eq 0) { [string]$e.Result } else { "exit=$($p.ExitCode) $([string]$e.Result)" }) }
    } catch { return [pscustomobject]@{ ok = $false; out = ''; err = "exception: $($_.Exception.Message)" } }
}
# Rows in a JSON array answer: >= 0, or -1 when the answer is not a JSON array (unparsable = unknown, never zero).
function Get-GhPrListGuardRowCount([string]$Text) {
    if ($null -eq $Text) { return -1 }
    $t = $Text.Trim()
    if (-not $t.StartsWith('[')) { return -1 }
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse($t)
        try { if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { return -1 }; return [int]$doc.RootElement.GetArrayLength() } finally { $doc.Dispose() }
    } catch { return -1 }
}
function Get-GhPrListGuardShort([string]$s) { $x = (([string]$s) -replace '\s+', ' ').Trim(); if ($x.Length -gt 160) { $x = $x.Substring(0, 160) }; if (-not $x) { $x = 'no-reason' }; return ($x -replace ' ', '_') }
# One call, through the fixture, the caller's runner or the guard's own gh. Returns @{ ok; out; err }.
function Invoke-GhPrListGuardRead([string]$Key, [string[]]$GhArgs, [scriptblock]$Runner, $Fixture, [int]$TimeoutSec) {
    if ($null -ne $Fixture) {
        if ($Fixture -is [hashtable] -and $Fixture.ContainsKey($Key) -and $null -ne $Fixture[$Key]) { return [pscustomobject]@{ ok = $true; out = [string]$Fixture[$Key]; err = '' } }
        return [pscustomobject]@{ ok = $false; out = ''; err = "fixture $Key failed" }
    }
    $r = $null
    try { $r = if ($Runner) { & $Runner $GhArgs $TimeoutSec } else { Invoke-GhPrListGuardGh -GhArgs $GhArgs -TimeoutSec $TimeoutSec } } catch { return [pscustomobject]@{ ok = $false; out = ''; err = "runner threw: $($_.Exception.Message)" } }
    $r = @($r) | Where-Object { $null -ne $_ -and $_.PSObject.Properties['ok'] } | Select-Object -Last 1
    if ($null -eq $r) { return [pscustomobject]@{ ok = $false; out = ''; err = 'runner returned no result' } }
    return [pscustomobject]@{ ok = [bool]$r.ok; out = [string]$r.out; err = [string]$r.err }
}
function Resolve-GhPrListEmpty {
    param([Parameter(Mandatory)][string]$Repo, [string]$State = 'open', [Parameter(Mandatory)][string]$Source, [switch]$Filtered,
          [scriptblock]$Runner = $null, $Fixture = $null, [int]$TimeoutSec = 15)
    $st = ([string]$State).ToLowerInvariant(); if ($st -notin 'open', 'closed', 'merged', 'all') { $st = 'all' }
    $restState = if ($st -eq 'merged') { 'closed' } else { $st }
    $src = (([string]$Source) -replace '[^A-Za-z0-9._-]', '-')
    # The query rides as -f fields of a GET (gh puts them in the query string): no '&' in any argument, so a .cmd gh shim cannot split the call (measured live 2026-12-14T10:00Z).
    $rest = Invoke-GhPrListGuardRead 'rest' @('api', '-X', 'GET', "repos/$Repo/pulls", '-f', "state=$restState", '-f', 'per_page=1') $Runner $Fixture $TimeoutSec
    $n = if ($rest.ok) { Get-GhPrListGuardRowCount $rest.out } else { -1 }
    if ($n -lt 0) {
        $why = if ($rest.ok) { 'rest-unparsable' } else { $rest.err }
        return [pscustomobject]@{ Verdict = 'UNKNOWN'; Reason = 'rest-failed'; Line = "GH_PR_LIST_UNVERIFIED source=$src list=0 rest=failed state=$st reason=$(Get-GhPrListGuardShort $why)" }
    }
    if ($n -eq 0) { return [pscustomobject]@{ Verdict = 'EMPTY'; Reason = 'rest-empty'; Line = '' } }
    if (-not $Filtered) { return [pscustomobject]@{ Verdict = 'UNKNOWN'; Reason = 'contradiction'; Line = "GH_PR_LIST_CONTRADICTION source=$src list=0 rest=1 state=$st repo=$Repo" } }
    $probe = Invoke-GhPrListGuardRead 'probe' @('pr', 'list', '--repo', $Repo, '--state', $st, '--limit', '1', '--json', 'number') $Runner $Fixture $TimeoutSec
    $m = if ($probe.ok) { Get-GhPrListGuardRowCount $probe.out } else { -1 }
    if ($m -lt 0) {
        $why = if ($probe.ok) { 'probe-unparsable' } else { $probe.err }
        return [pscustomobject]@{ Verdict = 'UNKNOWN'; Reason = 'probe-failed'; Line = "GH_PR_LIST_UNVERIFIED source=$src list=0 rest=1 probe=failed filtered=1 state=$st reason=$(Get-GhPrListGuardShort $why)" }
    }
    if ($m -eq 0) { return [pscustomobject]@{ Verdict = 'UNKNOWN'; Reason = 'contradiction'; Line = "GH_PR_LIST_CONTRADICTION source=$src list=0 rest=1 probe=0 filtered=1 state=$st repo=$Repo" } }
    return [pscustomobject]@{ Verdict = 'EMPTY'; Reason = 'filter-excluded'; Line = '' }
}
# A fixture-mode caller's answers: an object { rest: <array>|"FAIL", probe: <array>|"FAIL" } (a missing key is a failed call). $null in -> $null out (no fixture answers).
function ConvertTo-GhPrListGuardFixture($Obj) {
    if ($null -eq $Obj) { return $null }
    $h = @{}
    foreach ($k in 'rest', 'probe') {
        $p = $Obj.PSObject.Properties[$k]
        if ($null -eq $p -or ($p.Value -is [string] -and [string]$p.Value -ceq 'FAIL')) { $h[$k] = $null; continue }
        $h[$k] = ConvertTo-Json -InputObject @($p.Value) -Depth 6 -Compress
    }
    return $h
}
# The same, read from a JSON file; $null when the file is absent (a fixture without guard answers keeps its old meaning).
function Read-GhPrListGuardFixture([string]$Path) {
    if (-not $Path -or -not [IO.File]::Exists($Path)) { return $null }
    return (ConvertTo-GhPrListGuardFixture ([IO.File]::ReadAllText($Path) | ConvertFrom-Json))
}
