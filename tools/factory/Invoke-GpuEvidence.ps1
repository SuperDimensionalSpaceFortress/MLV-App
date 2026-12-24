# Local MLV-HubAutopilot action. Enqueue work through its public helpers.
# A worker owns execution and venue admission. This scanner never launches a candidate.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Repo,
    [string]$StateDir,
    [string]$Base,
    [string]$Head,
    [switch]$Watch,
    [switch]$Dispatch,
    [switch]$Preview
)
$ErrorActionPreference = 'Stop'
$Repo = (Resolve-Path -LiteralPath $Repo).Path
$live = Join-Path $Repo '.claude-state\gpu-evidence'
if ($Preview) {
    if ([string]::IsNullOrWhiteSpace($StateDir)) { throw 'Preview needs a private StateDir' }
    # Resolve junctions and existing parent aliases before creating anything.
    $StateDir = $PSCmdlet.GetUnresolvedProviderPathFromPSPath($StateDir)
    $check = 'import pathlib,sys; a,b=(pathlib.Path(p).resolve() for p in sys.argv[1:]); sys.exit(int(a == b or a in b.parents or b in a.parents))'
    & py -3 -I -B -c $check $StateDir $live
    if ($LASTEXITCODE) { throw 'Preview needs a private StateDir separate from live evidence' }
}
if (!$StateDir) { $StateDir = $live }
$hub = Join-Path $Repo '.claude-state\hub-autopilot'
function Register-ProofWorker($Item, $Request) {
    $id = $Item.card.ToLowerInvariant()
    $pending = Join-Path $hub 'pending-actions.json'
    $dispatcher = Join-Path $hub 'dispatch-perf-lane.ps1'
    $runs = Join-Path $Repo '.claude-state\fleet-runs'
    $stamp = (Get-Item -LiteralPath $Request).CreationTimeUtc.ToString('yyyyMMddTHHmmZ')
    $work = Join-Path $runs "lane-$($Item.card)-r1-$stamp"
    $prompt = Join-Path $work 'producer-prompt.md'
    $argsText = '-Card {0} -RunDir "{1}" -TimeoutSec 12600 -Profile measured-objective' -f $Item.card, $work
    if ($Item.role -ceq 'BENCH') {
        $dispatcher = Join-Path $PSScriptRoot 'Invoke-GpuBenchDispatch.ps1'
        $hash = (Get-FileHash -LiteralPath $Request -Algorithm SHA256).Hash.ToLowerInvariant()
        $argsText += ' -Repo "{0}" -StateDir "{1}" -Request "{2}" -RequestSha256 {3}' -f $Repo, $StateDir, $Request, $hash
    }
    $allPending = @([IO.File]::ReadAllText($pending) | ConvertFrom-Json)
    if (@($allPending | Where-Object { $null -ne $_.id -and $_.id -isnot [string] }).Count -gt 0) {
        throw "Cannot reconcile worker $id"
    }
    $existing = @($allPending | Where-Object { $_.id -is [string] -and $_.id -eq $id })
    if ($existing.Count -eq 0) {
        $body = @"
Hardware evidence assignment for $($Item.card). Scope is limited to the requested revision and host.
Read the operating instructions in $PSScriptRoot\gpu-evidence.md and the exact request at $Request.
Role $($Item.role). Work from $($Item.plan.source) on $($Item.plan.host). Acquire standard venue
admission. Preserve owner media, use verified private clip views, and respect simultaneous claims.
For BENCH immediately before booking, repeat the --admit-bench check in gpu-evidence.md.
If the check fails stop and report the changed history. Never start the hardware job in that case.
Build the exact requested commit in a separate private checkout if the dispatch worktree differs.
Do not merge into the measurement tree. Verify the source stamp before any hardware measurement.
Use the --bind command in gpu-evidence.md with independent compiler and DLL-pair receipts.
If the preview pin is missing, still run all requested mesh and export checks. Record partial
after those checks, with the missing preview reference. Never promote candidate display hashes.
The Ultra-Magnus worker coordinates the shared CUDA build. Bachelor reuses its verified artifacts.
Use the tracked fixture only for this regression. A separate performance study requires its own scope.
Record actual backend and binary identities. Write result.json last. Never mark missing coverage as a pass.
For RECONCILE establish prior termination before any replay. For REVIEW adjudicate the three failures
before further execution. For REPAIR preserve failing input, add regression, route repair and independent
retest via the hub. No deployments, approval bypass, publication or golden changes are authorized here.
"@
        if (!(Test-Path -LiteralPath $work)) { [void][IO.Directory]::CreateDirectory($work) }
        if (Test-Path -LiteralPath $prompt) {
            if ([IO.File]::ReadAllText($prompt) -cne $body) { throw "Occupied worker directory $id" }
        } else { [IO.File]::WriteAllText($prompt, $body) }
        & pwsh -NoProfile -NonInteractive -File (Join-Path $runs 'hub-tools\Test-DispatchPreflight.ps1') -Root $Repo -Card $Item.card -RunDir $work -WorkDir $Repo -PromptFile $prompt -Lane opus -Dispatcher perf
        if ($LASTEXITCODE) { throw "Preflight refused $id" }
        $encoded = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($argsText))
        & pwsh -NoProfile -NonInteractive -File (Join-Path $hub 'Add-PendingAction.ps1') -Run $dispatcher -Id $id -RunArgsB64 $encoded -WhenSlotFree -Trigger not-dot
        if ($LASTEXITCODE) { throw "Unconfirmed worker scheduling $id" }
        $allPending = @([IO.File]::ReadAllText($pending) | ConvertFrom-Json)
    if (@($allPending | Where-Object { $null -ne $_.id -and $_.id -isnot [string] }).Count -gt 0) {
        throw "Cannot reconcile worker $id"
    }
    $existing = @($allPending | Where-Object { $_.id -is [string] -and $_.id -eq $id })
    }
    $validFired = {
        param($val)
        if ($val -is [datetime]) { return ($val.Kind -eq [DateTimeKind]::Utc) }
        if ($val -is [datetimeoffset]) { return ($val.Offset -eq [TimeSpan]::Zero) }
        if ($val -is [string] -and $val -cmatch '^\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?Z$') {
            [datetimeoffset]$parsed = [datetimeoffset]::MinValue
            return [datetimeoffset]::TryParse($val, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::RoundtripKind, [ref]$parsed)
        }
        return $false
    }
    $validOut = {
        param($val, $actionId)
        if ($val -isnot [string] -or $val.Trim() -eq '') { return $false }
        $leaf = [IO.Path]::GetFileName($val)
        return ($leaf -cmatch ('^action-' + [regex]::Escape($actionId) + '-\d{8}T\d{6}Z\.log$'))
    }
    $workLeaf = [IO.Path]::GetFileName($work).ToLowerInvariant()
    $escapedWorkLeaf = [regex]::Escape($workLeaf)
    $isAdmittedTerminal = ($existing.Count -eq 1 -and
        $existing[0].status -eq 'done' -and
        $null -eq $existing[0].pid -and
        $null -eq $existing[0].fired -and
        $existing[0].note -is [string] -and
        $existing[0].note -cmatch ('^ADMITTED-TERMINAL by the fire-time gate: its own dispatcher already got run dir ' + $escapedWorkLeaf + ' admitted \('))
    $isProvenDone = ($existing.Count -eq 1 -and
        $existing[0].status -eq 'done' -and
        ($existing[0].pid -is [int] -or $existing[0].pid -is [long]) -and $existing[0].pid -gt 0 -and
        (& $validFired $existing[0].fired) -and
        (& $validOut $existing[0].out $id))
    if ($existing.Count -ne 1 -or
        $existing[0].id -isnot [string] -or $existing[0].id -ne $id -or
        $existing[0].run -isnot [string] -or $existing[0].run -ne $dispatcher -or
        $existing[0].whenSlotFree -isnot [bool] -or !$existing[0].whenSlotFree -or
        $null -ne $existing[0].notBeforeUtc -or
        ($null -ne $existing[0].whenPrMerged -and -not (($existing[0].whenPrMerged -is [int] -or $existing[0].whenPrMerged -is [long]) -and $existing[0].whenPrMerged -eq 0)) -or
        ($null -ne $existing[0].whenLaneDone -and -not ($existing[0].whenLaneDone -is [string] -and $existing[0].whenLaneDone -eq '')) -or
        $null -ne $existing[0].whenFileMatch -or
        $existing[0].runArgs -isnot [string] -or $existing[0].runArgs -cne $argsText -or
        $existing[0].status -isnot [string] -or $existing[0].status -notin 'pending','fired','done' -or
        ($existing[0].status -eq 'fired' -and -not (($existing[0].pid -is [int] -or $existing[0].pid -is [long]) -and $existing[0].pid -gt 0)) -or
        ($existing[0].status -eq 'done' -and -not ($isProvenDone -or $isAdmittedTerminal))) {
        throw "Cannot reconcile worker $id"
    }
}
if ($Watch -and ($Head -or $Base)) { throw 'Watch follows the integrated ref only' }
[void][IO.Directory]::CreateDirectory($StateDir)
$StateDir = (Resolve-Path -LiteralPath $StateDir).Path
if ($Repo -match '[%"&|<>^]' -or $StateDir -match '[%"&|<>^]') { throw 'Unsupported scheduler path' }
if (Test-Path -LiteralPath (Join-Path $StateDir 'paused')) {
    Write-Output 'ACTION-OK GPU scanner paused'
    return
}
$lock = [IO.File]::Open((Join-Path $StateDir 'tick.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $cursor = Join-Path $StateDir 'last-master'
    $options = @('--repo', $Repo, '--state', $StateDir)
    if ($Watch) {
        # Keep inherited Git tracing and repository overrides out of this child only.
        $info = [Diagnostics.ProcessStartInfo]::new('git')
        $info.UseShellExecute = $false
        $info.CreateNoWindow = $true
        $info.RedirectStandardOutput = $true
        foreach ($name in @($info.Environment.Keys)) {
            if ($name -like 'GIT_*') { [void]$info.Environment.Remove($name) }
        }
        foreach ($name in 'GIT_TRACE2', 'GIT_TRACE2_EVENT', 'GIT_TRACE2_PERF') {
            $info.Environment[$name] = '0'
        }
        foreach ($arg in @('-C', $Repo, 'rev-parse', '--verify', 'refs/remotes/fork/master')) {
            $info.ArgumentList.Add($arg)
        }
        $git = [Diagnostics.Process]::Start($info)
        try {
            $output = $git.StandardOutput.ReadToEndAsync()
            if (!$git.WaitForExit(30000)) {
                $git.Kill($true)
                throw 'Timeout reading fork/master'
            }
            $Head = $output.GetAwaiter().GetResult().Trim()
            if ($git.ExitCode -or $Head -cnotmatch '^[0-9a-f]{40}$') { throw 'Cannot read fork/master' }
        } finally { $git.Dispose() }
        # First activation starts from the observed head. Never create a historical backlog.
        $Base = if (Test-Path -LiteralPath $cursor) { [IO.File]::ReadAllText($cursor).Trim() } else { $Head }
    }
    if ($Head -or $Base) {
        if ($Head -cnotmatch '^[0-9a-f]{40}$' -or $Base -cnotmatch '^[0-9a-f]{40}$') { throw 'Two full hashes required' }
        $options += @('--head', $Head, '--base', $Base)
    }
    $response = & py -3 -B (Join-Path $PSScriptRoot 'gpu_evidence.py') @options
    if ($LASTEXITCODE -ne 0) { throw 'GPU evidence scan failed. Preserve the cursor.' }
    $cards = ConvertFrom-Json -InputObject $response
    foreach ($item in $cards) {
        $card = $item.card
        $request = Join-Path $item.folder 'request.json'
        $note = "GPU evidence $($item.role) for $($item.plan.source) on $($item.plan.host). Cases $($item.plan.cases -join ','). See $request and $PSScriptRoot\gpu-evidence.md."
        if ($item.role -eq 'RECONCILE') { $note += ' Confirm original job termination before any replay.' }
        if ($item.role -eq 'REPAIR') { $note += ' Hub owns reproduction, regression, repair and independent rerun. Preserve the failure.' }
        if ($item.role -eq 'REVIEW') { $note += ' Three unmeasured attempts. Hub adjudication required.' }
        if ($Preview) { Write-Output "PLAN $card $note"; continue }
        $queue = Join-Path $hub 'card-queue.json'
        function Get-RequestedCard {
            $data = ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($queue))
            if ($data.schema -isnot [string] -or $data.schema -cne 'mlv-app/card-queue/v1') { throw 'Unexpected hub schema' }
            $allRows = @($data.rows)
            if (@($allRows | Where-Object { $null -ne $_.card -and $_.card -isnot [string] }).Count -gt 0) {
                throw "Unconfirmed queue receipt for $card"
            }
            @($allRows | Where-Object { $_.card -is [string] -and $_.card -ceq $card })
        }
        $row = @(Get-RequestedCard)
        # A crash between a successful enqueue and marker creation must not reset an active row.
        if ($row.Count -eq 0) {
            & pwsh -NoProfile -NonInteractive -File (Join-Path $hub 'Update-CardQueue.ps1') -NoGh -Set $card -State queued -Kind $item.kind -Priority 1 -Origin hub -Note $note
            if ($LASTEXITCODE) { throw "Queue returned $LASTEXITCODE for $card" }
            $row = @(Get-RequestedCard)
        }
        if ($row.Count -ne 1 -or $row[0].notes -isnot [string] -or !$row[0].notes.Contains($request)) { throw "Unconfirmed queue receipt for $card" }
        if (!$Dispatch) {
            Write-Output "QUEUED ONLY $card (awaiting dispatch)"
            continue
        }
        Register-ProofWorker $item $request
        [IO.File]::WriteAllText((Join-Path $item.folder "$card.sent"), [datetime]::UtcNow.ToString('o'))
        Write-Output "QUEUED $card"
    }
    if ($Watch -and !$Preview) {
        $due = [datetime]::UtcNow.AddMinutes(15)
        $id = 'gpu-proof-' + $due.ToString('yyyyMMddHHmm')
        $next = '-Watch -Repo "{0}" -StateDir "{1}"' -f $Repo, $StateDir
        if ($Dispatch) { $next += ' -Dispatch' }
        $encoded = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($next))
        & pwsh -NoProfile -NonInteractive -File (Join-Path $hub 'Add-PendingAction.ps1') -Run $PSCommandPath -Id $id -RunArgsB64 $encoded -NotBeforeUtc $due.ToString('yyyy-MM-ddTHH:mm:ssZ')
        if ($LASTEXITCODE) { throw "GPU scan rearm failed $id" }
        [IO.File]::WriteAllText("$cursor.tmp", $Head)
        [IO.File]::Move("$cursor.tmp", $cursor, $true)
    }
    if (!$Preview) { Write-Output "ACTION-OK GPU queue scan finished, $(@($cards | Where-Object { $_ }).Count) enqueued" }
} finally {
    $lock.Dispose()
}
