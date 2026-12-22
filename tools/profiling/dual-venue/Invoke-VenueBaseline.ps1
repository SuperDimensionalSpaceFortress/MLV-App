# Invoke-VenueBaseline.ps1 -- the TRACKED regular playback baseline runner (UM-REGULAR-BASELINE-1). RUN THIS ON THE HUB VM (VIRTUAL-TEN).
#
# Owner directive 2026-10-18 (Layi, hub chat): "I'm curious how playback performs on ultramagnus so id like regular benchmarking there as well when possible".
# Ultra-Magnus is a REGULAR benchmark venue, not only a failover. Bachelor stays the ACCEPTANCE venue: the roles come from venues.json and are never set here, so
# every Ultra-Magnus row says "supplementary". The hub VM (VIRTUAL-TEN) is a guest on Ultra-Magnus, so each run records the hub-VM load at its start and its end.
#
# What it does, in order (a refusal at any step is a typed non-zero exit; see the table below):
#   1. reads venues.json and the two standard leg specs (legs\m16-1243-look.json, legs\m16-1243-display-fullscreen-s1.json), and takes each leg's ROLE from the
#      table (Get-DvVenueRole, the card named in the spec). -SourceCommit defaults to the local fork/master ref (-Fetch runs `git fetch fork master` first, as a child bounded
#      by -MaxTotalSec and killed past it: FETCH_TIMEOUT; -WhatIf never fetches);
#   2. -WhatIf stops here: it prints the plan (BASELINE_PLAN / BASELINE_LEG / BASELINE_CMD lines) and runs nothing, fetches nothing, reads no share and samples nothing;
#   3. samples the hub-VM load (commit GiB, CPU %), refuses when the venue claim is live or a ticket is queued (AGENT_BUSY), refuses when the agent share does not
#      answer inside -ProbeTimeoutSec (SHARE_UNREACHABLE), and finds the staged build manifest (BUILD_NOT_STAGED when it is not there);
#   4. runs the standard legs through the tracked Invoke-VenueChain.ps1 -PreferQuietWindows, once per backend (cuda, then cpu), as a CHILD process bounded by
#      -MaxTotalSec (+ -KillGraceSec): the chain's own -DeadlineUtc stops it gracefully, the kill is the backstop, so nothing here can wait unbounded;
#      The chain's exit code is read before any row is built (a pinned consumer of the evidence launchers: tools/repo_hygiene/test_playback_evidence_completeness.py).
#      A leg is recorded RAN, with figures, only when the chain ended on its own with exit 0 that agrees with its CHAIN_RESULT, and the leg's receipt is readable, is THIS
#      run's receipt (receiptId = its file name, legId, venue, subject.backend and buildManifestSha256 as planned, startedUtc after this run began; anything else is receipt identity
#      EVIDENCE_INCOMPLETE and the receipt is not even validated) and its validator verdict is ADVISORY / VERIFIED* (INVALID, INCOMPLETE and a validator error are refused;
#      NO_SIGNAL is readable but carries no figure: RECEIPT_NO_SIGNAL); otherwise the row is status EVIDENCE_INCOMPLETE
#      (EVIDENCE_INVALID for an INVALID verdict) / outcome INVALID with a `failure` text and NO figures. An undocumented or disagreeing exit exits CHAIN_FAILED (27); a documented
#      non-zero exit (7, 3, gate) keeps its own typed exit but its legs carry no figures either.
#   5. appends ONE JSON line per leg that touched the venue to the trend file (default <main checkout>\.claude-state\dual-venue\baseline-trend.jsonl), then
#      samples the hub-VM load again; the same two samples sit in every row of the run. The append is ONE write under a machine-wide named mutex, opened with
#      FileShare.ReadWrite: two runs appending to one trend file queue behind each other, no row is lost and no line is interleaved (TREND_APPEND_FAILED when the mutex
#      is not won in 60 s; the rows are then still in <RunDir>\baseline-rows.jsonl, written first).
#
# WALL-CLOCK BOUND (BASELINE_BOUND line, `wallClockBound` in BASELINE_RESULT). The chains, the fetch and the preflight reads are bounded by -MaxTotalSec (+ -KillGraceSec for the
# chain). What runs AFTER the chain is NOT counted in -MaxTotalSec: the end hub-load sample (CIM + counter, a bounded child: -ProbeTimeoutSec) and each -ValidatorScript call (a bounded
# child: -ProbeTimeoutSec) are bounded each, and so is each chain transcript copy (a bounded worker, written after the LAST chain: -ProbeTimeoutSec, 30 s cap; VENUE-CHAIN-
# TRANSCRIPT-DIR-REFUSE-1 r10), so the worst case past the cap is KillGraceSec + (1 + legs + backends) x ProbeTimeoutSec; the in-process receipt read and validator
# (Test-DvReceiptValid over local files) and the trend append (60 s mutex wait) have no bound of their own. The run is therefore NOT promised to end by MaxTotalSec, only by MaxTotalSec
# + KillGraceSec + that bookkeeping. A kill past the cap is an ATTEMPT until the pid is re-queried: killAttempted and terminationConfirmed are reported apart (confirmed = the pid is gone,
# or is a process with another start time); an unconfirmed termination is named as such in the detail.
#
# STAGING. The chain never builds or stages: Invoke-VenueLeg refuses (DEVICE_UNAVAILABLE BUILD_NOT_STAGED) a build that is not in the venue's cache. This script adds
# no staging logic. It finds the manifest the tracked staging path already published (<agentShare>\cache\playback-attr-3-cuda-<sha12>-build.json, the file
# Invoke-VenueLeg hashes) and passes its sha256 to the chain, or takes -BuildManifestSha256 from the caller. A commit that is not staged is exit 22; the hub stages it
# first (docs/dual-venue-evidence.md, "How to run a leg on a venue": playback-attr-3-cuda-assemble.ps1 on the board host, then playback-attr-3-cuda-stage-job.ps1).
#
#   pwsh -NoProfile -File "<repo>\tools\profiling\dual-venue\Invoke-VenueBaseline.ps1" [-Venue ultra-magnus] [-SourceCommit <40-hex>] [-TrendFile <path>] [-WhatIf]
#
# Exit codes (typed; the BASELINE_EXIT line and BASELINE_RESULT json carry the token): 0 every planned leg ran (the chain exited 0 for both backends) AND at least one row
# carries a figure (reason OK); 0 also for reason NO_MEASUREMENT (every row is unmeasured: no figure at all -- never reported as OK; the exit code stays 0 until
# BASELINE-EXIT-NO-MEASUREMENT-1 changes it, `measuredRows` in BASELINE_RESULT counts the rows with a figure); 2 usage;
# 20 AGENT_BUSY (a live claim or queued ticket, or the venue never went quiet before the deadline with no leg run); 21 SHARE_UNREACHABLE; 22 BUILD_NOT_STAGED;
# 23 GATE_REFUSED (the chain stopped on GATE_UNREADABLE / HOST_MISMATCH / VENUE_QUIET_UNKNOWN / an unhealthy streak: chain exits 4, 5, 6, 8);
# 24 BASELINE_CAP_EXCEEDED (-MaxTotalSec ran out; rows for the legs that did run are still appended); 25 LEG_FAILED (a leg process died: chain exit 7);
# 26 SOURCE_COMMIT_UNRESOLVED; 27 CHAIN_FAILED (the chain ended with no CHAIN_RESULT or an undocumented exit);
# 28 FETCH_TIMEOUT (-Fetch: git fetch outlived -MaxTotalSec and a kill was attempted: the detail says whether the termination was confirmed);
# 29 TREND_APPEND_FAILED (the trend file could not be appended: mutex not won in 60 s, or the write failed; the rows are in <RunDir>\baseline-rows.jsonl).
# 17 is NOT used: it is the hub-VM playback refusal.
#
# NO LOCAL PLAYBACK: this script never starts MLVApp. Playback happens only on the venue, through the chain (hub-hosts.json, HUB-VM-NO-LOCAL-PLAYBACK-1).
# -ChainScript / -ValidatorScript / -GitExe / -HubLoadScript / -ProcessProbeScript / -AgentShare / -ClaimDir / -VenueTablePath / -RepoRoot are seams for the offline tests (tools/repo_hygiene/test_venue_baseline.py);
# production passes none. Scheduling is NOT here: the hub wires one call into MLVHubAutopilot (see the PR body).
[CmdletBinding()]
param(
    [ValidateSet('bachelor', 'ultra-magnus')][string]$Venue = 'ultra-magnus',
    [ValidatePattern('^[0-9a-f]{40}\z')][string]$SourceCommit = '',
    [ValidatePattern('^[0-9a-f]{64}$')][string]$BuildManifestSha256 = '',
    [string]$TrendFile = '',
    [string]$RunDir = '',
    # Total wall-clock cap for everything after the plan (probes, quiet waits, claim waits, legs, cooldowns). The default fits two 4-leg-minutes chains with their waits.
    [ValidateRange(10, 28800)][int]$MaxTotalSec = 7200,
    [ValidateRange(0, 600)][int]$KillGraceSec = 120,
    [ValidateRange(1, 300)][int]$ProbeTimeoutSec = 30,
    [ValidateRange(1, 3600)][int]$QuietMaxWaitSec = 600,
    [switch]$WhatIf,
    [switch]$Fetch,
    [string]$ChainScript = '',
    [string]$ValidatorScript = '',
    [string]$GitExe = 'git',
    [string]$HubLoadScript = '',
    [string]$ProcessProbeScript = '',
    [string]$AgentShare = '',
    [string]$ClaimDir = '',
    [string]$VenueTablePath = '',
    [string]$RepoRoot = ''
)
$ErrorActionPreference = 'Stop'
# VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r8 (pass 12 A9 sibling): ValidateSet matches any case and keeps the caller's spelling; the chain call, the claim status read and the
# ordinal receipt venue check below want the canonical word, so it is fixed here once
# r9 (adversary pass 15 A1 sibling): chosen by ValidateSet's own compare (invariant culture, ignore case: U+00AD is ignorable), never an ordinal one
$Venue = $(if ([cultureinfo]::InvariantCulture.CompareInfo.Compare([string]$Venue, 'bachelor', [Globalization.CompareOptions]::IgnoreCase) -eq 0) { 'bachelor' } else { 'ultra-magnus' })
$here = $PSScriptRoot
Import-Module (Join-Path $here 'VenueChain.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'DualVenueRunner.psm1') -Force -DisableNameChecking
Import-Module (Join-Path $here 'VenueLegSpecPreflight.psm1') -Force -DisableNameChecking   # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r2: Lock-VenueChainOutputName (the transcript copy's name pin)

$StandardLegs = @('legs\m16-1243-look.json', 'legs\m16-1243-display-fullscreen-s1.json')
$StandardBackends = @('cuda', 'cpu')
$ExitCodes = [ordered]@{
    OK = 0; USAGE = 2; AGENT_BUSY = 20; SHARE_UNREACHABLE = 21; BUILD_NOT_STAGED = 22; GATE_REFUSED = 23
    BASELINE_CAP_EXCEEDED = 24; LEG_FAILED = 25; SOURCE_COMMIT_UNRESOLVED = 26; CHAIN_FAILED = 27; FETCH_TIMEOUT = 28; TREND_APPEND_FAILED = 29
    NO_MEASUREMENT = 0      # an all-unmeasured run: exit 0 (unchanged; BASELINE-EXIT-NO-MEASUREMENT-1 owns that) but never the token OK
}
$startedUtc = [DateTime]::UtcNow
$pwshExe = [Environment]::ProcessPath

function Out-Line([string]$Text) { Write-Output $Text }

function Stop-Baseline([string]$Reason, [string]$Detail) {
    # A refusal before any leg ran: one typed line, one result line, the exit code of the table above.
    $code = [int]$ExitCodes[$Reason]
    Out-Line "BASELINE_EXIT code=$code reason=$Reason detail=$Detail"
    $r = [ordered]@{ schema = 'mlv-app/venue-baseline-result/v1'; venue = $Venue; exitCode = $code; reason = $Reason; detail = $Detail; startedUtc = $startedUtc.ToString('o'); finishedUtc = [DateTime]::UtcNow.ToString('o') }
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r2 (r1 pass 3 A7): the "one result line" of this refusal is on STDOUT too, as the run's own BASELINE_RESULT is, so a refusal whose
    # baseline-result.json cannot be written (a directory at that name, a RunDir not made yet) still hands its caller the typed result. (r2 pass 5 A6: printed BEFORE the file
    # is written, so storage that stalls the file write never delays the typed result on stdout.)
    Out-Line ('BASELINE_RESULT=' + ($r | ConvertTo-Json -Compress -Depth 6))
    # r12 (adversary pass 19 A6): the folder probe and the file write run on the bounded worker (-ProbeTimeoutSec, 30 s cap), so storage that stalls under -RunDir (what the
    # transcript refusals below report) never holds this refusal's exit; a write that fails or stalls costs only the file, stdout already carries the result
    if ($script:RunDirResolved) {
        [void](Invoke-Bounded { param([string]$Dir, [string]$Text) if ([IO.Directory]::Exists($Dir)) { [IO.File]::WriteAllText([IO.Path]::Combine($Dir, 'baseline-result.json'),$Text) } } @([string]$script:RunDirResolved, [string]($r | ConvertTo-Json -Compress -Depth 6)) ([int][Math]::Min(30.0, [double]$ProbeTimeoutSec)))
    }
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r2 (adversary A2 sibling): a by-name read given up on is a live foreground thread the host would wait for at exit; end now.
    Complete-VenueProcess -ExitCode $code
    exit $code
}

function Invoke-Bounded([scriptblock]$Script, [object[]]$ArgList, [int]$Sec, [datetime]$NotAfterUtc = [datetime]::MaxValue, [hashtable]$Grant = $null) {
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r11 (adversary pass 18 A3, A4): -Grant is a synchronized hashtable the caller also hands the worker in $ArgList. It is stamped
    # here immediately before the worker starts (t0 = Stopwatch timestamp, bound = $Sec), so the worker checks the MONOTONIC grant before every lookup (one whose caller
    # was descheduled past the grant starts none); stop is set when the wait gives up; and the worker's own cause (cut = 'deadline'), written before it emits its
    # '#DEADLINE', is read whether or not the worker completed (a worker paused between that marker and its completion was abandoned unread: USAGE kind=unanswered).
    # Run $Script on a worker thread and give up after $Sec seconds: a UNC path of a host that is down can block a Test-Path for minutes. A worker still stuck when we give
    # up is abandoned (BeginStop, no wait), never joined: the process exits soon after.
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r3 (r2 pass 5 A2 sibling): ONE WaitOne($Sec) slept through a UTC step and spent a caller's delay outside the grant. The wait is sliced
    # (50 ms) and, before every slice, what is left of $Sec (monotonic, from the worker's start) and of the room before -NotAfterUtc (UTC, read again) is recomputed.
    $ps = [powershell]::Create()
    [void]$ps.AddScript($Script.ToString())
    foreach ($a in $ArgList) { [void]$ps.AddArgument($a) }
    if ($null -ne $Grant) { $Grant.bound = [double]$Sec; $Grant.stop = $false; $Grant.t0 = [Diagnostics.Stopwatch]::GetTimestamp() }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $async = $ps.BeginInvoke()
    $answered = $false
    # r9 (the chain's pass 14 A1 / pass 11 A6, siblings :305/:315): deadlineCut = the wait ended on -NotAfterUtc, from the SAME clock reading that ended it, so a caller that
    # reads the wall clock again later (stepped back) still sees the deadline's cut, never the cap's
    $deadlineCut = $false
    while ($true) {
        $wallLeft = $(if ($NotAfterUtc -eq [datetime]::MaxValue) { [double]::MaxValue } else { ($NotAfterUtc - [DateTime]::UtcNow).TotalSeconds })
        $left = [Math]::Min([double]($Sec - $sw.Elapsed.TotalSeconds), [double]$wallLeft)
        # r10 (the chain's pass 17 A4, sibling :138): the slice is rounded DOWN; a room under 1 ms ends the wait (a 1 ms floor waited past the grant or -NotAfterUtc)
        $sliceMs = [Math]::Min(50.0, [Math]::Floor($left * 1000.0))
        if ($sliceMs -lt 1.0) { $deadlineCut = ($wallLeft * 1000.0 -lt 1.0); break }
        if ($async.AsyncWaitHandle.WaitOne([int]$sliceMs)) { $answered = $true; break }
    }
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r2 (r1 pass 3 A4 sibling): an answer is used only when it came within $Sec by a clock started with the worker; a caller that woke
    # past that (descheduled) finds a finished worker whose late answer is refused as the cap's, as an unanswered one is
    # r10 (the chain's pass 16 A1, siblings :136/:143): a late answer is still refused (ok=false, timedOut), but its value is READ and handed back, so a worker that named
    # the deadline's cut ('#DEADLINE') keeps it for the caller: it was disposed unread, and a full 30 s grant then read USAGE (kind=unanswered) instead of the cap's stop.
    # A worker that completed after the wait's last slice (the caller descheduled) is read the same way, never abandoned unread.
    $late = $false; $lateUtc = $false
    if ($answered) {
        $lateUtc = ($NotAfterUtc -ne [datetime]::MaxValue -and [DateTime]::UtcNow -ge $NotAfterUtc)
        $late = ($sw.Elapsed.TotalSeconds -gt $Sec -or $lateUtc)
    } elseif ($async.IsCompleted) { $late = $true }
    $workerCut = ($null -ne $Grant -and [string]$Grant.cut -ceq 'deadline')   # r11 (pass 18 A3): the worker's own cause, read whether or not it completed
    if ($late) {
        $lv = @(try { $ps.EndInvoke($async) } catch { } finally { $ps.Dispose() })
        return [pscustomobject]@{ ok = $false; timedOut = $true; deadlineCut = ($lateUtc -or $deadlineCut -or $workerCut); value = $(if ($lv.Count -gt 0) { $lv[0] } else { $null }); error = "answered after the $Sec s cap or -NotAfterUtc" }
    }
    if (-not $answered) {
        if ($null -ne $Grant) { $Grant.stop = $true; $workerCut = ([string]$Grant.cut -ceq 'deadline') }   # (r11: stop first, then the cause the worker wrote before it)
        try { [void]$ps.BeginStop($null, $null) } catch { }
        # r2 (A2 sibling): counted, so Complete-VenueProcess ends the process at exit instead of waiting for this worker
        & (Get-Module VenueChain) { $script:VenueAbandonedReads++ }
        return [pscustomobject]@{ ok = $false; timedOut = $true; deadlineCut = ($deadlineCut -or $workerCut); value = $null; error = "no answer in $Sec s" }
    }
    try { $v = @($ps.EndInvoke($async)); [pscustomobject]@{ ok = $true; timedOut = $false; deadlineCut = $false; value = $(if ($v.Count -gt 0) { $v[0] } else { $null }); error = $null } }
    catch { [pscustomobject]@{ ok = $false; timedOut = $false; deadlineCut = $false; value = $null; error = $_.Exception.Message } }
    finally { $ps.Dispose() }
}

function Invoke-BoundedChild([string[]]$ArgList, [int]$Sec) {
    # Run pwsh with $ArgList as a CHILD bounded by $Sec seconds (killed with its tree past it, the pipes read on tasks so a full pipe cannot stall it). ok = it ended on its own with exit 0.
    $psi = [Diagnostics.ProcessStartInfo]::new($pwshExe)
    foreach ($a in $ArgList) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $p.StandardInput.Close()
    $outTask = $p.StandardOutput.ReadToEndAsync(); [void]$p.StandardError.ReadToEndAsync()
    $timedOut = -not $p.WaitForExit([int]($Sec * 1000))
    if ($timedOut) { try { $p.Kill($true) } catch { }; [void]$p.WaitForExit(5000) }
    $out = $(if ($outTask.Wait(5000)) { $outTask.Result } else { '' })
    [pscustomobject]@{ ok = ((-not $timedOut) -and ($p.ExitCode -eq 0)); timedOut = $timedOut; exit = $(if ($timedOut) { $null } else { $p.ExitCode }); stdout = $out }
}

# The hub-load reading as a bounded child: a CIM query or a counter that hangs costs -ProbeTimeoutSec, never an unbounded wait (I1). Same formula the venue health probe uses (commitUsedGiB).
$HubLoadProbeCommand = @'
$r = [ordered]@{ commitGiB = $null; cpuPercent = $null }
try { $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop; $r.commitGiB = [math]::Round(($os.TotalVirtualMemorySize - $os.FreeVirtualMemory) / 1MB, 1) } catch { }
try { $c = (Get-Counter -Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3 -ErrorAction Stop).CounterSamples | ForEach-Object { $_.CookedValue }; $r.cpuPercent = [math]::Round((($c | Measure-Object -Average).Average), 1) } catch { }
$r | ConvertTo-Json -Compress
'@

function Get-HubLoad {
    # {utc, host, commitGiB, cpuPercent} of THIS host (the hub VM). A reading that cannot be taken (or does not return inside -ProbeTimeoutSec) is $null, never zero.
    # -HubLoadScript (tests) prints one JSON object.
    $s = [ordered]@{ utc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ'); host = $env:COMPUTERNAME; commitGiB = $null; cpuPercent = $null }
    try {
        $argv = $(if ($HubLoadScript) { @('-NoProfile', '-NonInteractive', '-File', $HubLoadScript) } else { @('-NoProfile', '-NonInteractive', '-Command', $HubLoadProbeCommand) })
        $r = Invoke-BoundedChild $argv $ProbeTimeoutSec
        if ($r.ok) { $o = $r.stdout | ConvertFrom-Json; $s.commitGiB = $o.commitGiB; $s.cpuPercent = $o.cpuPercent }
    } catch { }
    [pscustomobject]$s
}

function Test-ProcessAlive([int]$ProcessId, $StartedAt) {
    # Re-query the pid: alive only while a process with that id AND the start time recorded at launch still exists (a reused pid is another process). A probe that cannot answer
    # is ALIVE (an unconfirmed termination is never rounded up to a confirmed one). -ProcessProbeScript (tests) prints ALIVE or GONE.
    if ($ProcessProbeScript) {
        $o = Invoke-BoundedChild @('-NoProfile', '-NonInteractive', '-File', $ProcessProbeScript, '-ProcessId', [string]$ProcessId) 20
        return (-not $o.ok) -or ($o.stdout.Trim() -cne 'GONE')
    }
    $q = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if ($null -eq $q) { return $false }
    try { if ($null -ne $StartedAt -and $q.StartTime -ne $StartedAt) { return $false } } catch { }
    $true
}

function Stop-ProcessConfirmed($Proc, $StartedAt) {
    # I2: Kill($true) is an ATTEMPT. The termination is confirmed only when the pid is re-queried after it and is gone (or is a process with another start time).
    $killError = $null
    try { $Proc.Kill($true) } catch { $killError = $_.Exception.Message }
    try { [void]$Proc.WaitForExit(15000) } catch { }
    [pscustomobject]@{ killAttempted = $true; terminationConfirmed = (-not (Test-ProcessAlive $Proc.Id $StartedAt)); processId = $Proc.Id; killError = $killError }
}

function Format-Termination($Kill) {
    if ($Kill.terminationConfirmed) { return "kill attempted, termination confirmed (pid $($Kill.processId) is gone)" }
    "kill attempted, termination NOT confirmed (pid $($Kill.processId) still answers after the attempt$(if ($Kill.killError) { ": $($Kill.killError)" }))"
}

# ------------------------------------------------------------------ 1. the plan --------------------------------------------------------------------------------
$repo = $(if ($RepoRoot) { $RepoRoot } else { (Resolve-Path (Join-Path $here '..\..\..')).Path })
$mainRoot = Get-VenueMainRoot -From $repo
$tablePath = $(if ($VenueTablePath) { $VenueTablePath } else { Join-Path $here 'venues.json' })
$chainPath = $(if ($ChainScript) { $ChainScript } else { Join-Path $here 'Invoke-VenueChain.ps1' })
if (-not $TrendFile) { $TrendFile = Join-Path $mainRoot '.claude-state\dual-venue\baseline-trend.jsonl' }
if (-not $RunDir) { $RunDir = Join-Path $mainRoot ('.claude-state\dual-venue\baseline-runs\' + $startedUtc.ToString('yyyyMMddTHHmmssZ') + '-' + $Venue) }
$script:RunDirResolved = $null

$table = try { Read-DvVenueTable $tablePath } catch { Stop-Baseline 'USAGE' $_.Exception.Message }
$venueEntry = $table.venues.PSObject.Properties[$Venue]
if ($null -eq $venueEntry) { Stop-Baseline 'USAGE' "venues.json has no venue '$Venue'" }
# The trend rows name receipt paths of owner-clip runs: they stay under a .claude-state directory, like the receipts themselves.
# r5 (adversary r4b pass 5 A1): the trend file must name a FILE. The spelling is judged on the RAW argument, before any normalisation: the locality helper trims a trailing separator from the path it
# returns, so a check on the certificate never sees one (`<state>\ls\` was certified as `<state>\ls` and planned). The identity is judged on the certified target below.
# r5 fix 1 (adversary r5 pass 6 A1): the raw LAST COMPONENT (split on both separators) must be a file name that survives normalisation: a trailing separator (empty component), a navigation component
# (`not-yet\.`, `not-yet\child\..`, which normalise to the DIRECTORY `not-yet`) and a name Windows trims (`trend.jsonl.`, a trailing space) all refuse.
# r6 (adversary r6 pass 7 A1, A2, A3): that judgement is LEXICAL, on the text alone. r5 compared the raw leaf with the leaf of the .NET full-path normaliser, which (A1) keeps a verbatim `\\?\` spelling as
# given, so `\\?\...\not-yet\.` compared `.` with `.` and planned; (A2) expands an 8.3 alias (a `~` in the text) through GetLongPathNameW, so a UNC path was read on its share BEFORE the locality refusal
# below; and (A3) resolves a relative value against the PROCESS directory, not the PowerShell location the helper uses, and refused a valid name because an unrelated alias there expanded. The rule is
# the normaliser's own rule for the last component, applied to the text: refuse when it is empty, `.` or `..`, or ends in a dot or a space. No file system, share or location is read here.
$rawTrendLeaf = @($TrendFile -split '[\\/]')[-1]
# r6 fix 1 (adversary r6 pass 8 A1): every comparison is ORDINAL. PowerShell's -ceq is culture-aware and ignores a zero-width character, so the valid name `.` + U+200B (kept by Windows as spelled) was refused as `.`.
if ([string]::IsNullOrEmpty($rawTrendLeaf) -or [string]::Equals($rawTrendLeaf, '.', [StringComparison]::Ordinal) -or [string]::Equals($rawTrendLeaf, '..', [StringComparison]::Ordinal) -or $rawTrendLeaf.EndsWith('.', [StringComparison]::Ordinal) -or $rawTrendLeaf.EndsWith(' ', [StringComparison]::Ordinal)) {
    Stop-Baseline 'USAGE' "-TrendFile must name a file: its last component '$rawTrendLeaf' is not a file name that survives normalisation (a trailing separator, '.', '..' or a name Windows trims): $TrendFile"
}
$trendCert = Test-DvLocalReceiptRoot -Path $TrendFile
if (-not $trendCert) { Stop-Baseline 'USAGE' '-TrendFile must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: a row names the receipt of an owner-clip run and stays local' }
# LEASE-BATCH-RECEIPT-ROOT-1-ADV-A1 (adversary r11 A1): the trend file is a FILE-valued output, so the marker must be a DIRECTORY ancestor of it. Test-DvLocalReceiptRoot accepts any exact `.claude-state` segment, the
# terminal one included, so `<anywhere>\.claude-state` named as the FILE was certified and appended outside every .claude-state directory. The certified path's PARENT is judged by the same whole rule (the leaf name is never the marker);
# it goes through Test-DvLocalReceiptRoot, not the marker test alone (test_adversary_dot_a2_every_write_root_guard_goes_through_the_locality_helper), and the certificate is idempotent, so a real trend file's parent is always accepted.
$trendParentCert = Test-DvLocalReceiptRoot -Path ([IO.Path]::GetDirectoryName($trendCert))
if (-not $trendParentCert) { Stop-Baseline 'USAGE' '-TrendFile must have a .claude-state DIRECTORY above it (the file name itself is never the marker): a row names the receipt of an owner-clip run and stays under .claude-state' }
$trendLeaf = [IO.Path]::GetFileName($trendCert)
if ([string]::IsNullOrEmpty($trendLeaf)) { Stop-Baseline 'USAGE' "-TrendFile must name a file (it ends in a separator): $TrendFile" }
$runDirCert = Test-DvLocalReceiptRoot -Path $RunDir
if (-not $runDirCert) { Stop-Baseline 'USAGE' '-RunDir must be a LOCAL path (no UNC, device path, venue agentShare or network drive) under a .claude-state directory: a row names the receipt of an owner-clip run and stays local' }
# r4 A2: write to the path that was certified. r2 (adversary pass 3 A2): the trend file is retained as the leaf UNDER THE PARENT THAT WAS CERTIFIED AND PROBED above, not as the full path certified earlier, so the directory
# that was judged is, by construction, the directory the rows are appended in (a directory swapped between the two certificates cannot be kept).
# r2 (adversary pass 4 A2): the path assembled that way is itself certified as a whole (its leaf was only ever examined under the directory it came from: a file link at the leaf would send the append somewhere
# nobody probed), and the certificate must still sit in the probed parent, else a link was followed away from it. r2 (adversary pass 4 A1): the join is a STRING join: Join-Path resolves the PowerShell DRIVE of its
# first argument and throws a raw DriveNotFound for a drive letter with no volume, which the locality helper admits (it rejects only a network drive).
$trendFinal = Test-DvLocalReceiptRoot -Path ([IO.Path]::Combine($trendParentCert, $trendLeaf))
# r5 fix 1 (adversary r5 pass 6 A2): the parent comparison is ORDINAL. A case-sensitive NTFS directory holds `P` and `p` as distinct children, so a case-insensitive match accepted a certificate that a link
# had moved into the sibling. The certificate keeps the spelling it was given when no link is followed, so the ordinal match never refuses a direct path.
if (-not $trendFinal -or -not [string]::Equals([IO.Path]::GetDirectoryName($trendFinal), $trendParentCert, [StringComparison]::Ordinal)) { Stop-Baseline 'USAGE' '-TrendFile does not stay inside the directory that was judged (a link at the file name leads out of it): the rows are appended only where the .claude-state check ran' }
# The shape walk runs LAST, over the path that is retained (r5 fix 1, adversary r5 pass 6 A3: run before the final certificate, it left a window in which the parent it had judged a directory was replaced by an
# ordinary file, and the final read took the missing child for absence). From the retained path upward:
# - the path itself, when it exists, is not a DIRECTORY (r5, adversary r4b pass 5 A1: `<state>\ls`, `<state>\ls\.`, whatever the spelling: the rows would be appended to a directory);
# - no ancestor is an ORDINARY FILE (adversary pass 2 A2: the helper's link walk steps through an existing file, so a file named `.claude-state` was certified as the parent of `child\trend.jsonl`).
# It FAILS CLOSED (r2, adversary pass 3 A1): [IO.File]::Exists answers $false for a path whose attributes cannot be read, so only a not-found answer is absence and an unreadable component refuses.
# A component replaced after this walk is the certify-then-use window the base already has (r4b A2, introduced=false): no directory identity is held across certification and the append.
$ancIsLeaf = $true
# r7 (adversary r6 pass 9 A1): a not-ready answer is absence only when it is the answer of the WHOLE walk. A not-ready leaf followed by a readable parent means the medium turned ready mid-walk, and the leaf
# that was taken for absent is never re-probed (a DIRECTORY named trend.jsonl would be retained); a not-ready marker under a readable ancestor leaves the marker unjudged (it could be an ordinary file).
# Any mix of not-ready with another answer (readable, or not-found, which also needs a ready device) means the device changed state during the walk, and refuses.
$walkNotReady = $false; $walkAnsweredReady = $false
for ($anc = $trendFinal; $anc; $anc = [IO.Path]::GetDirectoryName($anc)) {
    $ancAttr = $null
    $atLeaf = $ancIsLeaf; $ancIsLeaf = $false
    try { $ancAttr = [IO.File]::GetAttributes($anc) }
    catch {
        $ancErr = $_.Exception; if ($ancErr.InnerException) { $ancErr = $ancErr.InnerException }
        if ($ancErr -is [IO.FileNotFoundException] -or $ancErr -is [IO.DirectoryNotFoundException]) { $walkAnsweredReady = $true; continue }
        # r6 fix 1 (adversary r6 pass 8 A2): a drive letter whose device is NOT READY (ERROR_NOT_READY 21, HRESULT 0x80070015: an empty card reader, a removable drive with no medium) holds nothing, so
        # nothing below it exists: absence, as for a drive letter with no volume (the r2/r3 regressions), and the plan is complete. Every other unreadable answer still refuses (fail closed).
        if ($ancErr -is [IO.IOException] -and $ancErr.HResult -eq -2147024875) { $walkNotReady = $true; continue }
        Stop-Baseline 'USAGE' "-TrendFile has a component that cannot be judged ('$anc': $($ancErr.GetType().Name)): its attributes cannot be read, so it is not admitted"
    }
    $walkAnsweredReady = $true
    $ancIsDir = ($ancAttr -band [IO.FileAttributes]::Directory) -ne 0
    if ($atLeaf) {
        if ($ancIsDir) { Stop-Baseline 'USAGE' "-TrendFile must name a file ('$trendFinal' is an existing directory)" }
    } elseif (-not $ancIsDir) { Stop-Baseline 'USAGE' "-TrendFile has an ordinary FILE for an ancestor ('$anc'): the .claude-state it needs must be a directory" }
}
if ($walkNotReady -and $walkAnsweredReady) { Stop-Baseline 'USAGE' "-TrendFile is on a device that changed state while it was judged ('$trendFinal': some components answered not-ready and others answered as a ready drive), so it is not admitted" }
$TrendFile = $trendFinal; $RunDir = $runDirCert

$legs = [System.Collections.Generic.List[object]]::new()
foreach ($rel in $StandardLegs) {
    $path = Join-Path $here $rel
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { Stop-Baseline 'USAGE' "no standard leg spec at '$path'" }
    # r6 (adversary-fa329743.json A4): the spec is read ONCE; its plan fields and its planned leg type come from that one text
    $specText = try { [IO.File]::ReadAllText($path) } catch { Stop-Baseline 'USAGE' "leg spec '$path' could not be read" }
    $spec = try { $specText | ConvertFrom-Json } catch { Stop-Baseline 'USAGE' "leg spec '$path' is not valid JSON" }
    # r6 (adversary-de8e3799.json A3): plannedLegType is read HERE, at planning, before any chain runs (a spec replaced later grants nothing)
    $legs.Add([pscustomobject]@{ legId = [string]$spec.legId; card = [string]$spec.card; spec = (Resolve-Path -LiteralPath $path).Path; backends = @($spec.backends); role = (Get-DvVenueRole -Table $table -Card ([string]$spec.card) -Venue $Venue); plannedLegType = (Get-VenuePlannedLegType -SpecText $specText) })
}

$deadline = $startedUtc.AddSeconds($MaxTotalSec)

function Invoke-BoundedFetch {
    # `git fetch fork master` as a CHILD bounded by the same -MaxTotalSec budget as everything else: past the deadline a kill of the child and its tree is attempted. Returns $null when
    # it ended in time, else the kill record (killAttempted, terminationConfirmed: the pid is re-queried, an attempt is not a confirmation).
    $psi = [Diagnostics.ProcessStartInfo]::new($GitExe)
    foreach ($a in @('-C', $repo, 'fetch', '--quiet', 'fork', 'master')) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $startedAt = try { $p.StartTime } catch { $null }
    $p.StandardInput.Close()
    [void]$p.StandardOutput.ReadToEndAsync(); [void]$p.StandardError.ReadToEndAsync()
    $done = $p.WaitForExit([int][Math]::Max(1000.0, ($deadline - [DateTime]::UtcNow).TotalMilliseconds))
    if (-not $done) { return (Stop-ProcessConfirmed $p $startedAt) }
    $null
}

$commit = $SourceCommit
if (-not $commit) {
    # -WhatIf never fetches (it runs nothing); a failed fetch is not an error (the local fork/master ref is used), a stalled one is FETCH_TIMEOUT.
    if ($Fetch -and -not $WhatIf) {
        $fetchKill = try { Invoke-BoundedFetch } catch { $null }
        if ($fetchKill) { Stop-Baseline 'FETCH_TIMEOUT' "git fetch fork master was still running at the $MaxTotalSec s cap; $(Format-Termination $fetchKill)" }
    }
    $ref = (& git -C $repo rev-parse --verify --quiet 'refs/remotes/fork/master^{commit}' 2>$null)
    if ($LASTEXITCODE -ne 0 -or [string]$ref -cnotmatch '^[0-9a-f]{40}$') { Stop-Baseline 'SOURCE_COMMIT_UNRESOLVED' 'refs/remotes/fork/master does not resolve; pass -SourceCommit <40-hex> or fetch fork' }
    $commit = [string]$ref
}

function Get-ChainArgs([string]$Backend, [string]$ChainRunDir, [string]$Manifest) {
    @('-NoProfile', '-NonInteractive', '-File', $chainPath, '-Venue', $Venue, '-LegSpec', (($legs | ForEach-Object { $_.spec }) -join ','), '-Backend', $Backend,
        '-RunDir', $ChainRunDir, '-SourceCommit', $commit, '-BuildManifestSha256', $Manifest, '-PreferQuietWindows', '-QuietMaxWaitSec', [string]$QuietMaxWaitSec,
        '-DeadlineUtc', $deadline.ToString('o'), '-Purpose', "UM-REGULAR-BASELINE-1 $Venue baseline $($commit.Substring(0, 12)) backend $Backend")
}

if ($WhatIf) {
    $total = $legs.Count * $StandardBackends.Count
    Out-Line "BASELINE_PLAN venue=$Venue sourceCommit=$commit legs=$total maxTotalSec=$MaxTotalSec trendFile=$TrendFile runDir=$RunDir (plan only: nothing is run, no share is read, nothing is sampled)"
    $n = 0
    foreach ($b in $StandardBackends) {
        foreach ($l in $legs) {
            $n++
            Out-Line ('BASELINE_LEG {0}/{1} leg={2} card={3} backend={4} role={5}' -f $n, $total, $l.legId, $l.card, $b, $l.role)
        }
    }
    foreach ($b in $StandardBackends) {
        $manifest = $(if ($BuildManifestSha256) { $BuildManifestSha256 } else { '<sha256 of the staged build.json, read from the venue cache at run time>' })
        $argv = Get-ChainArgs $b ([IO.Path]::Combine($RunDir, "chain-$b")) $manifest
        Out-Line ("BASELINE_CMD backend=$b pwsh " + (($argv | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }) -join ' '))
    }
    exit 0
}

# ------------------------------------------------------------------ 2. preflight --------------------------------------------------------------------------------
New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$RunDir = (Resolve-Path -LiteralPath $RunDir).Path
$script:RunDirResolved = $RunDir
# VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 (the chain's PR #1000 pass-7 A10, this script's sibling): each chain's transcript (<RunDir>\chain-<backend>.out.txt) is written AFTER that
# chain ran, by a throwing WriteAllText, so a directory (or link or device) at that name lost every row and BASELINE_RESULT once the chain had run. It is refused here, before any
# chain, hub-load sample or venue read (a -Fetch git child of the planning step above may already have run): absent or a regular file only. One made later costs only the copy.
# r2 (r1 pass 3 A6 sibling): the kinds are read on the bounded worker (Invoke-Bounded: what is left before the deadline, 30 s cap), so a -RunDir share that stalls here never
# holds the run unseen; a read that did not answer is the same typed refusal (kind=unanswered), never a guess.
# (r2 pass 4 A7: the grant is the whole seconds LEFT before the deadline, 30 s cap, never a floor of 1 s: no room is the cap's own stop, and an answer read at or after the
# deadline is too)
$tkSec = [int][Math]::Min(30.0, [Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds))
if ($tkSec -lt 1) { Stop-Baseline 'BASELINE_CAP_EXCEEDED' "-MaxTotalSec ran out before the chain transcript names were judged; no chain is started" }
# r3 (r2 pass 5 A2 sibling): the wait ends at the deadline too (-NotAfterUtc, read again every slice), and the worker starts no lookup at or after it
# r11 (adversary pass 18 A3, A4): the worker's grant (Invoke-Bounded -Grant): it starts no lookup past its MONOTONIC grant or once the wait gave up ('#GRANT': an
# unanswered read, never an all-clear), and writes the deadline's cut into $G before it emits '#DEADLINE', so the cause survives a worker given up on before completing
$tkGrant = [hashtable]::Synchronized(@{ t0 = [long]0; bound = [double]0; stop = $false; cut = '' })
$tkRead = Invoke-Bounded {
    param([string]$Dir, [string[]]$Backends, [long]$NotAfterTicks, [hashtable]$G)
    @(foreach ($b in $Backends) {
        if ([DateTime]::UtcNow.Ticks -ge $NotAfterTicks) { $G.cut = 'deadline'; '#DEADLINE'; break }   # r9 (pass 14 A1 sibling :308): the deadline's cut, named as itself, never a refusal
        if ($G.stop -or (([Diagnostics.Stopwatch]::GetTimestamp() - [long]$G.t0) / [double][Diagnostics.Stopwatch]::Frequency) -ge [double]$G.bound) { $G.cut = 'grant'; '#GRANT'; break }
        # (r10, the chain's pass 17 A1 sibling :327: the last lookup's own end is sampled below the loop, so a lookup that returned past the deadline is the cut too)
        $tp = Join-Path $Dir "chain-$b.out.txt"
        $ta = try { [IO.File]::GetAttributes($tp) } catch [IO.FileNotFoundException] { $null } catch [IO.DirectoryNotFoundException] { $null } catch { 'unreadable' }
        $tk = $(if ($null -eq $ta) { '' } elseif ($ta -is [string]) { $ta } elseif ($ta -band [IO.FileAttributes]::Directory) { 'directory' } elseif ($ta -band [IO.FileAttributes]::ReparsePoint) { 'link' } elseif ($ta -band [IO.FileAttributes]::Device) { 'device' } else { '' })
        if ($tk) { "path=$tp kind=$tk" }
        # (r12, adversary pass 19 A3: so is its end on the MONOTONIC grant and the caller's stop: a last lookup that returned past them is '#GRANT', never an all-clear)
    }; if ([DateTime]::UtcNow.Ticks -ge $NotAfterTicks) { $G.cut = 'deadline'; '#DEADLINE' }
    elseif ([string]$G.cut -ceq '' -and ($G.stop -or (([Diagnostics.Stopwatch]::GetTimestamp() - [long]$G.t0) / [double][Diagnostics.Stopwatch]::Frequency) -ge [double]$G.bound)) { $G.cut = 'grant'; '#GRANT' }) -join "`n"
} @($RunDir, [string[]]$StandardBackends, [long]$deadline.Ticks, $tkGrant) $tkSec $deadline $tkGrant
# r9 (the chain's pass 14 A1 siblings :308/:315/:318): a deadline cut SEEN by the worker ('#DEADLINE') or by the wait (deadlineCut) is the cap's stop, whatever the wall
# clock reads now (one stepped back made it USAGE: a TRANSCRIPT_PATH_REFUSED path=<deadline>). pass 12 A5: a grant shorter than the 30 s cap was the room left before the
# deadline (floored to whole seconds), so a wait that ran it out is the cap's stop too (BASELINE_CAP_EXCEEDED, exit 24), never a kind=unanswered USAGE refusal.
$tkLines = @(([string]$tkRead.value) -split "`n" | Where-Object { $_ })
# r11 (pass 18 A4): a worker that stopped at its grant ('#GRANT') read only some names: it is an unanswered read (the cap's stop under a grant shorter than 30 s, else
# kind=unanswered), never an empty all-clear
$tkGrantCut = ($tkLines -ccontains '#GRANT')
$tkCut = ([bool]$tkRead.deadlineCut -or ($tkLines -ccontains '#DEADLINE') -or ((((-not $tkRead.ok) -and [bool]$tkRead.timedOut) -or $tkGrantCut) -and $tkSec -lt 30))
if ($tkCut -or [DateTime]::UtcNow -ge $deadline) { Stop-Baseline 'BASELINE_CAP_EXCEEDED' "-MaxTotalSec ran out while the chain transcript names were judged; no chain is started" }
if ($tkGrantCut) { Stop-Baseline 'USAGE' "TRANSCRIPT_PATH_REFUSED path=$RunDir kind=unanswered (the chain transcript names were not all read within $tkSec s; no chain is started)" }
if (-not $tkRead.ok) { Stop-Baseline 'USAGE' "TRANSCRIPT_PATH_REFUSED path=$RunDir kind=unanswered (the chain transcript names did not answer within $tkSec s: $($tkRead.error -replace '\s+', ' '); no chain is started)" }
$tkFirst = $tkLines | Select-Object -First 1
if ($tkFirst) { Stop-Baseline 'USAGE' "TRANSCRIPT_PATH_REFUSED $tkFirst (a chain transcript name in -RunDir is not a regular file; no chain is started)" }
$hubStart = Get-HubLoad
Out-Line "BASELINE_START venue=$Venue sourceCommit=$commit runDir=$RunDir deadlineUtc=$($deadline.ToString('o')) hubLoadStart=$($hubStart | ConvertTo-Json -Compress)"

$wallClockBound = "the chains and the fetch end by MaxTotalSec $MaxTotalSec s + KillGraceSec $KillGraceSec s; the end hub-load sample and each -ValidatorScript call are bounded children of ProbeTimeoutSec $ProbeTimeoutSec s each, and each chain transcript copy (written after the last chain) a bounded worker of the same grant (30 s cap); the in-process receipt read + validator and the trend append (60 s mutex wait) are NOT counted in MaxTotalSec"
Out-Line "BASELINE_BOUND maxTotalSec=$MaxTotalSec killGraceSec=$KillGraceSec probeTimeoutSec=$ProbeTimeoutSec ($wallClockBound)"

$status = Get-VenueClaimStatus -Venue $Venue -ClaimDir $ClaimDir
$liveTickets = @($status.tickets | Where-Object { $_.state -cne 'STALE' })
if ($status.claim.state -cin @('LIVE', 'BUSY') -or $liveTickets.Count -gt 0) {
    $holder = $(if ($status.claim.claim) { "pid=$($status.claim.claim.ownerPid) runDir=$($status.claim.claim.runDir)" } else { "claimState=$($status.claim.state)" })
    Stop-Baseline 'AGENT_BUSY' "the $Venue agent is in use ($holder liveTickets=$($liveTickets.Count)); a baseline never queues behind another chain"
}

$share = $(if ($AgentShare) { $AgentShare } else { [string]$venueEntry.Value.agentShare })
$cache = $share.TrimEnd('\') + '\cache'
$reach = Invoke-Bounded { param($p) Test-Path -LiteralPath $p -PathType Container } @($cache) $ProbeTimeoutSec
if (-not $reach.ok -or $reach.value -ne $true) { Stop-Baseline 'SHARE_UNREACHABLE' "the agent share cache '$cache' did not answer as a directory ($(if ($reach.timedOut) { $reach.error } elseif ($reach.error) { $reach.error } else { 'not found' }))" }

$manifest = $BuildManifestSha256
if (-not $manifest) {
    $buildJson = "$cache\playback-attr-3-cuda-$($commit.Substring(0, 12))-build.json"
    # VENUE-STAGE-SAME-SHA-RESTAGE-GUARD-1 r12 (r10's OPEN): the cache name carries only the sha's first 12 hex, so the manifest standing there may be ANOTHER commit's
    # build. ONE read: the bytes hashed are the bytes whose sourceCommit is read (decoded as Assert-AttrCudaBuildManifest decodes them); a manifest that does not declare
    # this commit (compared as the leg job compares it, ordinally) is not this commit's staged build, so it is never pinned for the chains.
    # r13 (Grok G19 on #814): the worker runs under EAP Stop, as VenueChain.psm1's canonical read does, so a manifest that exists but cannot be read (a writer holding
    # it open, a share error) ends the read with its own error (-not $m.ok: SHARE_UNREACHABLE below). Under the runspace's default Continue the failed byte read went
    # on, the worker returned nothing, and a staged build it never looked at was reported BUILD_NOT_STAGED.
    $m = Invoke-Bounded {
        param($p)
        $ErrorActionPreference = 'Stop'
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { return '' }
        $bytes = [IO.File]::ReadAllBytes($p)
        $declared = try { $j = [IO.StreamReader]::new([IO.MemoryStream]::new($bytes), [Text.Encoding]::UTF8, $true).ReadToEnd() | ConvertFrom-Json -ErrorAction Stop; $q = $j.PSObject.Properties['sourceCommit']; if ($null -eq $q) { '<absent>' } else { [string]$q.Value } } catch { '<unparseable>' }
        [pscustomobject]@{ hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)).ToLowerInvariant(); commit = $declared }
    } @($buildJson) $ProbeTimeoutSec
    if ($m.timedOut) { Stop-Baseline 'SHARE_UNREACHABLE' "reading '$buildJson' $($m.error)" }
    if (-not $m.ok) { Stop-Baseline 'SHARE_UNREACHABLE' "reading '$buildJson' failed: $($m.error)" }
    if (-not $m.value) { Stop-Baseline 'BUILD_NOT_STAGED' "no staged build manifest for $($commit.Substring(0, 12)) at '$buildJson'; the hub stages it first (assemble + stage job), this script stages nothing" }
    if (-not [string]::Equals([string]$m.value.commit, $commit, [StringComparison]::OrdinalIgnoreCase)) { Stop-Baseline 'BUILD_NOT_STAGED' "the staged build manifest at '$buildJson' declares '$($m.value.commit)', not $commit (the 12-hex cache name holds another build); this commit is not staged, so no chain runs on it; the hub stages it first, this script stages nothing" }
    $manifest = [string]$m.value.hash
}
Out-Line "BASELINE_BUILD sourceCommit=$commit buildManifestSha256=$manifest"

# ------------------------------------------------------------------ 3. the chains (bounded children) --------------------------------------------------------------
function Invoke-BoundedChain([string]$Backend) {
    $chainRun = [IO.Path]::Combine($RunDir, "chain-$Backend")
    New-Item -ItemType Directory -Force -Path $chainRun | Out-Null
    $psi = [Diagnostics.ProcessStartInfo]::new($pwshExe)
    foreach ($a in (Get-ChainArgs $Backend $chainRun $manifest)) { [void]$psi.ArgumentList.Add($a) }
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.RedirectStandardInput = $true; $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $startedAt = try { $p.StartTime } catch { $null }
    $p.StandardInput.Close()
    $outTask = $p.StandardOutput.ReadToEndAsync(); $errTask = $p.StandardError.ReadToEndAsync()
    $waitMs = [int][Math]::Max(1000.0, ($deadline - [DateTime]::UtcNow).TotalMilliseconds + ($KillGraceSec * 1000))
    $timedOut = -not $p.WaitForExit($waitMs)
    $kill = $null
    if ($timedOut) { $kill = Stop-ProcessConfirmed $p $startedAt }
    [void]$outTask.Wait(15000); [void]$errTask.Wait(15000)
    $out = $(if ($outTask.IsCompleted) { $outTask.Result } else { '' }); $err = $(if ($errTask.IsCompleted) { $errTask.Result } else { '' })
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r1 (adversary A10): the operator's copy is best-effort; the result below is read from the captured stdout, so a name that became a
    # directory (or a read-only file) after the preflight never costs this chain's rows, the earlier chain's rows or BASELINE_RESULT
    # r2 (r1 pass 3 A2 sibling): the name is PINNED for the write (Lock-VenueChainOutputName: opened as itself, never followed, held without delete sharing), so a link put at
    # chain-<backend>.out.txt during the chain is refused and never written through (its target keeps its bytes); a link on the way to it (a junctioned -RunDir) keeps the base write
    # r2 pass 4 A1: a pin that is not taken is classified by the NAME's own kind (its attributes), never by its message text (which quotes the caller's path); a name still
    # absent or a regular file (a link on the way, another handle sharing no read) keeps the base write. r2 pass 4 A5: the pin and the write run on the bounded worker
    # (Invoke-Bounded, 30 s), so storage that stalls the copy never holds the result read below.
    # r10 (adversary pass 15 A3, introduced): the copy ran HERE, on a fresh 30 s grant, before the next backend's chain started, and that chain's -DeadlineUtc is the run's one
    # deadline: a stalled copy spent the next chain's budget (CPU skipped, BASELINE_CAP_EXCEEDED). The copy is now only recorded here and written after the LAST chain
    # (Write-ChainTranscriptCopy), on a grant of -ProbeTimeoutSec (30 s cap), so no chain budget pays for it and the time past the cap it costs is in the bound above.
    $tText = $out + $(if ($err) { "`n--- stderr ---`n$err" } else { '' })
    $resultLine = @($out -split "`r?`n" | Where-Object { $_ -like 'CHAIN_RESULT=*' }) | Select-Object -Last 1
    $result = $(if ($resultLine) { try { $resultLine.Substring('CHAIN_RESULT='.Length) | ConvertFrom-Json } catch { $null } } else { $null })
    [pscustomobject]@{ backend = $Backend; exit = $(if ($timedOut) { $null } else { $p.ExitCode }); timedOut = $timedOut; result = $result; stderr = $err
        kill = $kill; killAttempted = [bool]$kill; terminationConfirmed = $(if ($kill) { [bool]$kill.terminationConfirmed } else { $null }); transcriptText = $tText }
}

function Write-ChainTranscriptCopy([string]$Backend, [string]$tText) {
    $tPath = [IO.Path]::Combine($RunDir, "chain-$Backend.out.txt")
    $copySec = [int][Math]::Min(30.0, [double]$ProbeTimeoutSec)
    # r3 (r2 pass 5 A1 sibling): a name that was not pinned was written BY NAME (the base write), so a leaf replaced by a link between the kind check and the write was
    # written through. The pin is taken at the folder's FINAL path (VenueLegSpecPreflight.psm1 PinFinal: a junctioned -RunDir is pinned too) and only the PINNED path is
    # written; a name that cannot be pinned costs the copy (REFUSED, kind=unpinned when it is still absent or a regular file), never an unpinned write.
    # r4 (adversary r4 pass 6 A2 sibling): the worker's native pin carries the copy's grant (taken here, before the worker starts, so it ends no later than Invoke-Bounded's
    # own 30 s): a folder lookup that answers after the wait gave up creates nothing (rc 4, REFUSED, so it costs only the copy)
    $copyQpcEnd = [Diagnostics.Stopwatch]::GetTimestamp() + $copySec * [Diagnostics.Stopwatch]::Frequency
    $copyUtcEnd = [DateTime]::UtcNow.AddSeconds($copySec).Ticks
    $tw = Invoke-Bounded {
        param([string]$P, [string]$Text, [long]$QpcEnd, [long]$UtcEnd)
        $h = $null; $pp = $null; $e = $null
        $rc = [VenueLegSpecNative]::PinFinalBy($P, [string[]]@(), $QpcEnd, $UtcEnd, [ref]$h, [ref]$pp, [ref]$e)
        try {
            # r10 (adversary pass 17 A2): the native pin's last grant check is before its final-path metadata stage, so a pin can come back after the copy's grant ended;
            # the write starts only inside that grant (monotonic and UTC), else the copy is refused and nothing is written
            if ($rc -eq 0 -and ([Diagnostics.Stopwatch]::GetTimestamp() -ge $QpcEnd -or [DateTime]::UtcNow.Ticks -ge $UtcEnd)) { return "REFUSED path=$P kind=late (the pin answered after the copy's grant ended; nothing was written)" }
            # r11 (adversary pass 18 A4, sibling :440): a pin that answered rc 4 (its grant ended), or any answer once the grant is over, starts no attribute lookup
            if ($rc -ne 0 -and ($rc -eq 4 -or [Diagnostics.Stopwatch]::GetTimestamp() -ge $QpcEnd -or [DateTime]::UtcNow.Ticks -ge $UtcEnd)) { return "REFUSED path=$P kind=late (the copy's grant ended before its pin answered: $($e -replace '\s+', ' '); nothing was written)" }
            if ($rc -ne 0 -or -not $pp) {
                $a = try { [IO.File]::GetAttributes($P) } catch [IO.FileNotFoundException] { $null } catch [IO.DirectoryNotFoundException] { $null } catch { 'unreadable' }
                $k = $(if ($null -eq $a) { '' } elseif ($a -is [string]) { $a } elseif ($a -band [IO.FileAttributes]::Directory) { 'directory' } elseif ($a -band [IO.FileAttributes]::ReparsePoint) { 'link' } elseif ($a -band [IO.FileAttributes]::Device) { 'device' } else { '' })
                return "REFUSED path=$P kind=$(if ($k) { $k } else { 'unpinned' }) ($($e -replace '\s+', ' '))"
            }
            [IO.File]::WriteAllText($pp, $Text)
            'WRITTEN'
        } catch { "FAILED $($_.Exception.Message)" } finally { if ($h) { $h.Dispose() } }
    } @($tPath, $tText, $copyQpcEnd, $copyUtcEnd) $copySec
    if (-not $tw.ok -or [string]$tw.value -cne 'WRITTEN') {
        $why = $(if ($tw.ok) { [string]$tw.value } else { [string]$tw.error })
        try { [Console]::Error.WriteLine("chain transcript write failed for ${Backend}: $($why -replace '\s+', ' ')") } catch { }
    }
}

function Get-RowFigures([string]$ReceiptPath, $Leg, [string]$Backend, [object]$PublishedSha = $null) {
    # The figures exactly as the receipt reports them (null when the receipt does not carry one; never a default). presentedFps / timelineFpsAfterFirstPresent come from
    # the receipt's own hashed run log through Get-DvMatrixRow, which refuses a log that no longer hashes to the receipt.
    $f = [ordered]@{ receipt = $null; outcome = $null; fps = $null; drops = $null; stall = $null; verification = $null; rejected = $null; noFigure = $null; identity = $null; resultJsonSha256 = $null; receiptSha256 = $null }
    if (-not $ReceiptPath -or -not (Test-Path -LiteralPath $ReceiptPath -PathType Leaf)) { return $f }
    # r6 (adversary-de8e3799.json A4): the receipt bytes are read ONCE; the figures come from them and the host-load read is bound to their sha256
    # (merge with master's R3-RESIDUE-1 A1: the decoded TEXT is kept too, as $rcText, because the validator below takes the text as well as the parsed object)
    $rcText = ''
    try { $rcBytes = [IO.File]::ReadAllBytes($ReceiptPath); $rcText = [IO.StreamReader]::new([IO.MemoryStream]::new($rcBytes), [Text.UTF8Encoding]::new($false), $true).ReadToEnd().TrimStart([char]0xFEFF); $rc = $rcText | ConvertFrom-Json; $f.receiptSha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($rcBytes)) } catch { return $f }
    # adversary-7efea617.json A2: -PublishedSha is the sha256 the leg published for its receipt, carried in the chain row ($null only for a chain row that has no
    # such member: a legacy row). When the member is there, the bytes read above must BE those bytes: this read's own hash is never the expectation of itself, so a
    # receipt (and the result.json it binds) replaced between the chain's read and this one is refused as not the leg's, and no figure is taken from it.
    if ($null -ne $PublishedSha -and ([string]::IsNullOrEmpty([string]$PublishedSha) -or -not [string]::Equals([string]$PublishedSha, $f.receiptSha256, [StringComparison]::OrdinalIgnoreCase))) {
        $f.identity = "receipt bytes sha256 $($f.receiptSha256) are not the sha256 the leg published ($(if ([string]::IsNullOrEmpty([string]$PublishedSha)) { 'none' } else { [string]$PublishedSha }))"
        return $f
    }
    # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3 (adversary-01a12498.json A2): the smoke binding of the receipt these figures come from; the host-load read is bound to it
    $boundSha = Get-DvProp (Get-DvProp $rc 'evidence') 'resultJsonSha256'
    $f.resultJsonSha256 = $(if ($boundSha -is [string]) { $boundSha } elseif ($null -eq $boundSha) { '' } else { 'not-a-sha' })
    # The receipt must be the one THIS run's leg wrote, not a stale or foreign file the chain's path happens to name: its receiptId is its file name, its legId / venue /
    # buildManifestSha256 are the planned ones, and it started after this run did (the hub VM stamps it on the same clock). Anything else is `identity`: not validated, no figure.
    $idProblems = [System.Collections.Generic.List[string]]::new()
    $rcId = [string](Get-DvProp $rc 'receiptId')
    if (-not $rcId -or $rcId -cne [IO.Path]::GetFileNameWithoutExtension($ReceiptPath)) { $idProblems.Add("receiptId '$rcId' is not the receipt's file name") }
    if ([string](Get-DvProp $rc 'legId') -cne $Leg.legId) { $idProblems.Add("legId '$([string](Get-DvProp $rc 'legId'))' is not the planned $($Leg.legId)") }
    if ([string](Get-DvProp (Get-DvProp $rc 'venue') 'name') -cne $Venue) { $idProblems.Add("venue '$([string](Get-DvProp (Get-DvProp $rc 'venue') 'name'))' is not $Venue") }
    if (([string](Get-DvProp (Get-DvProp $rc 'subject') 'buildManifestSha256')).ToLowerInvariant() -cne $manifest.ToLowerInvariant()) { $idProblems.Add('buildManifestSha256 is not the staged manifest this run passed to the chain') }
    # The receipt's own backend must be the one this leg was planned for: the validator checks receipt/backend consistency, not the baseline's plan, so a valid CUDA receipt
    # would otherwise land its figures in a cpu-labelled row (and the reverse). A receipt that names no backend fails closed.
    $rcBackend = [string](Get-DvProp (Get-DvProp $rc 'subject') 'backend')
    if (-not $rcBackend -or $rcBackend -ne $Backend) { $idProblems.Add("backend '$rcBackend' is not the planned $Backend") }
    $rcStartRaw = Get-DvProp $rc 'startedUtc'
    $rcStart = [DateTime]::MinValue
    $rcStartOk = $(if ($rcStartRaw -is [DateTime]) { $rcStart = $rcStartRaw.ToUniversalTime(); $true }
                   else { [DateTime]::TryParse([string]$rcStartRaw, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]'AdjustToUniversal,AssumeUniversal', [ref]$rcStart) })
    if (-not $rcStartOk -or $rcStart -lt $startedUtc.AddSeconds(-5) -or $rcStart -gt [DateTime]::UtcNow.AddSeconds(5)) { $idProblems.Add("startedUtc '$rcStartRaw' is not inside this run (began $($startedUtc.ToString('o')))") }
    if ($idProblems.Count -gt 0) {
        $f.identity = $idProblems -join '; '
        $f.verification = [ordered]@{ status = 'NOT_VALIDATED'; valid = $false; reasons = @('RECEIPT_IDENTITY_MISMATCH') }
        return $f
    }
    # The evidence-bearing validator (-RepoRoot re-derives the admission from the committed blobs and the run from the hashed evidence). Its verdict is recorded in the row AND gates
    # the figures: a production receipt is ADVISORY at best (valid=false by design, so `valid` is not the gate). Only ADVISORY / VERIFIED / VERIFIED_OFFLINE_TEST receipts can have
    # their figures copied; NO_SIGNAL is readable (not rejected) but carries no figure. INVALID, INCOMPLETE, a validator error or any status not named here is `rejected`: no figure,
    # the caller types the row. A figure needs MORE than that: the receipt's own outcome must be PASS or FAIL (a measurement) AND the status ADVISORY / VERIFIED*. NO_SIGNAL is
    # the validator's answer for every other outcome, including the INVALID the tracked writer rewrites a refused PASS/FAIL to while keeping its metrics, so it has no figure: `noFigure`
    # names the typed reason.
    $v = try {
        if ($ValidatorScript) {
            $vr = Invoke-BoundedChild @('-NoProfile', '-NonInteractive', '-File', $ValidatorScript, '-ReceiptPath', $ReceiptPath) $ProbeTimeoutSec
            if (-not $vr.ok) { throw "validator exit $($vr.exit) timedOut=$($vr.timedOut)" }
            $vr.stdout | ConvertFrom-Json
        }
        else { Test-DvReceiptValid -Receipt $rc -RepoRoot $repo -ReceiptText $rcText }   # the TEXT too: ConvertFrom-Json keeps only the last of two same-name members (R3-RESIDUE-1 A1)
    } catch { $null }
    $f.verification = $(if ($v -and [string]$v.status) { [ordered]@{ status = [string]$v.status; valid = [bool]$v.valid; reasons = @($v.reasons | Select-Object -First 3) } } else { [ordered]@{ status = 'VALIDATOR_ERROR'; valid = $false; reasons = @() } })
    if ($f.verification.status -cnotin @('ADVISORY', 'NO_SIGNAL', 'VERIFIED', 'VERIFIED_OFFLINE_TEST')) { $f.rejected = $f.verification.status; return $f }
    $outcomeText = [string](Get-DvProp $rc 'outcome')
    if (-not $outcomeText) { return $f }      # no outcome, no figure: the caller types a RAN leg whose receipt names none
    $f.outcome = $outcomeText
    if ($f.verification.status -ceq 'NO_SIGNAL') { $f.noFigure = 'RECEIPT_NO_SIGNAL'; return $f }
    if (-not (Test-DvOrdinalIn $outcomeText @('PASS', 'FAIL'))) { $f.noFigure = "RECEIPT_OUTCOME_$outcomeText"; return $f }
    $m =Get-DvProp $rc 'metrics'; $pb = Get-DvProp $rc 'playback'; $pm = Get-DvProp $m 'presentMonStats'
    $entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = $Leg.legId; backend = $Backend; displayMode = [string](Get-DvProp (Get-DvProp $rc 'display') 'requestedMode'); scaleFactor = Get-DvProp (Get-DvProp $rc 'scale') 'requestedScale' }
    $row = try { Get-DvMatrixRow -PlanEntry $entry -Receipt $rc } catch { $null }
    $f.outcome = [string](Get-DvProp $rc 'outcome')
    $f.fps = [ordered]@{
        presentedFps = $(if ($row) { $row.presentedFps } else { $null }); timelineFpsAfterFirstPresent = $(if ($row) { $row.timelineFpsAfterFirstPresent } else { $null })
        cpuPaceTimelineFps = Get-DvProp $m 'cpuPaceTimelineFps'; presentMonFpsEquivalentMean = Get-DvProp $pm 'fpsEquivalentMean'
        nativeFps = Get-DvProp $pb 'nativeFps'; paceFps = Get-DvProp $pb 'paceFps'
    }
    $f.drops = [ordered]@{
        skippedOrUnpresentedRatio = Get-DvProp $m 'skippedOrUnpresentedRatio'; sourceAdvanced = Get-DvProp $pb 'sourceAdvanced'; requiredSourceFrames = Get-DvProp $pb 'requiredSourceFrames'
        gpuFramesTotal = Get-DvProp $m 'gpuFramesTotal'; cpuFrames = Get-DvProp $m 'cpuFrames'
    }
    $f.stall = [ordered]@{
        presentMonTemporalMaxGapMs = Get-DvProp $m 'presentMonTemporalMaxGapMs'; presentMonTemporalGapKind = Get-DvProp $m 'presentMonTemporalGapKind'
        presentMonStatus = Get-DvProp $m 'presentMonStatus'; presentMonP99Ms = Get-DvProp $pm 'p99Ms'
    }
    $f
}

$rows = [System.Collections.Generic.List[object]]::new()
$chains = [System.Collections.Generic.List[object]]::new()
$typed = $null     # the first non-OK typed outcome: @{ reason; detail }
foreach ($b in $StandardBackends) {
    if ([DateTime]::UtcNow -ge $deadline) { if ($null -eq $typed) { $typed = @{ reason = $(if ($rows.Count -gt 0) { 'BASELINE_CAP_EXCEEDED' } else { 'AGENT_BUSY' }); detail = "the $MaxTotalSec s cap was spent before the $b chain started" } }; break }
    Out-Line "BASELINE_CHAIN backend=$b start"
    $c = Invoke-BoundedChain $b
    $chains.Add($c)
    if ($c.killAttempted) { Out-Line "BASELINE_KILL backend=$b pid=$($c.kill.processId) $(Format-Termination $c.kill)" }
    # The chain's exit code is read BEFORE any row is built. A leg is recorded RAN only when the chain ended on its own with a documented exit that agrees with the
    # exit its CHAIN_RESULT reports (the guard in test_playback_evidence_completeness.py pins this statement). Anything else is a typed EVIDENCE_INCOMPLETE row.
    $resultExit = $(if ($c.result -and $c.result.PSObject.Properties['exitCode']) { [int]$c.result.exitCode } else { $null })
    $chainComplete = (-not $c.timedOut) -and ($null -ne $c.exit) -and ($null -ne $resultExit) -and ($resultExit -eq [int]$c.exit) -and (([int]$c.exit) -in 0, 2, 3, 4, 5, 6, 7, 8)
    # A trend figure needs more than a documented, agreeing exit: the chain must also have EXITED 0. A chain that died (7), hit its deadline (3) or stopped on a gate has no clean
    # measurement, even for a leg that RAN before it.
    $chainClean = $chainComplete -and ([int]$c.exit -eq 0)
    $ranHere = 0
    if ($c.result) {
        foreach ($leg in @($c.result.legs)) {
            if ($leg.status -cnotin @('RAN', 'LEG_FAILED')) { continue }
            $ranHere++
            $planLeg = @($legs | Where-Object { $leg.spec -and ([IO.Path]::GetFullPath([string]$leg.spec) -ieq $_.spec) })[0]
            if ($null -eq $planLeg) { $planLeg = @($legs | Where-Object { [string]$leg.name -like "*$($_.legId)*" })[0] }
            if ($null -eq $planLeg) { continue }
            # An unclean chain's receipts are never read: no figure of such a leg reaches the trend file.
            # adversary-7efea617.json A2: the sha256 the leg published for its receipt (the chain row's receiptSha256), the expectation of every read of that receipt below
            $publishedSha = $(if ($leg.PSObject.Properties['receiptSha256']) { [string]$leg.receiptSha256 } else { $null })
            $fig = Get-RowFigures $(if ($chainClean -and $leg.PSObject.Properties['receipt']) { [string]$leg.receipt } else { '' }) $planLeg $b $publishedSha
            $legStatus = [string]$leg.status
            $legOutcome = $(if ($fig.outcome) { $fig.outcome } else { [string]$leg.outcome })
            $failure = $null
            if (-not $chainComplete) { $failure = "the $b chain did not end on its own with a documented exit that agrees with its CHAIN_RESULT (exit=$($c.exit) timedOut=$($c.timedOut) resultExit=$resultExit)" }
            elseif (-not $chainClean) { $failure = "the $b chain ended on its own with a documented non-zero exit ($($c.exit), stopReason=$($c.result.stopReason)), so none of its legs is a clean measurement and no figure is recorded" }
            elseif ($fig.identity) {
                $failure = "EVIDENCE_INCOMPLETE: receipt identity is not this run's ($($fig.identity)), so the receipt is not validated and no figure is recorded"
                if ($null -eq $typed) { $typed = @{ reason = 'LEG_FAILED'; detail = "a $b leg ($($planLeg.legId)) names a receipt that is not this run's ($($fig.identity)); no figure was recorded" } }
            }
            elseif ($fig.rejected) {
                $failure = "$(if ($fig.rejected -ceq 'INVALID') { 'EVIDENCE_INVALID' } else { 'EVIDENCE_INCOMPLETE' }): the leg's receipt validated $($fig.rejected), so no figure is recorded"
                if ($null -eq $typed) { $typed = @{ reason = 'LEG_FAILED'; detail = "a $b leg ($($planLeg.legId)) has a receipt the validator refused ($($fig.rejected)); no figure was recorded" } }
            }
            elseif ($fig.noFigure) { $failure = "$($fig.noFigure): the leg's receipt is not a PASS/FAIL measurement (outcome $($fig.outcome), validator $($fig.verification.status)), so no figure is recorded" }
            elseif ($legStatus -ceq 'RAN' -and -not $fig.outcome) {
                $failure = 'the leg is RAN but its receipt is missing or unreadable, so no figure can be recorded'
                if ($null -eq $typed) { $typed = @{ reason = 'LEG_FAILED'; detail = "a $b leg ($($planLeg.legId)) is RAN but its receipt is missing or unreadable (EVIDENCE_INCOMPLETE)" } }
            }
            if ($failure -and $legStatus -ceq 'RAN') { $legStatus = 'EVIDENCE_INCOMPLETE'; $legOutcome = 'INVALID' }
            if ($fig.noFigure) { $legOutcome = $fig.outcome }      # a noFigure row keeps the receipt's own outcome (the failure text names why it carries no figure)
            if ($failure) { $fig.fps = $null; $fig.drops = $null; $fig.stall = $null }      # a typed failure never carries figures, whatever the receipt held
            if ($fig.rejected -ceq 'INVALID' -and $legStatus -ceq 'EVIDENCE_INCOMPLETE') { $legStatus = 'EVIDENCE_INVALID' }
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3 (sol r2 B1): the leg's host-load standing from its own hash-bound smoke result (VenueChain.psm1 Get-VenueLegHostLoad).
            # A provisional or unknown RAN row keeps its figures for the trend file but is never a measured reference row (the $measuredRows predicate below).
            # adversary-ac6205bd.json A7: an unclean chain's receipts are never read (the same rule as Get-RowFigures above): no path, so the standing is unknown unread
            $hlReceipt = $(if ($chainClean -and $leg.PSObject.Properties['receipt'] -and $leg.receipt) { [string]$leg.receipt } else { '' })
            # (adversary-01a12498.json A2: bound to the receipt Get-RowFigures took the figures from; no receipt read there means no figures and no expectation)
            # r6 (sol r5 B2): the export exemption comes only from the PLANNED leg type (the plan leg's spec), never from the receipt's shape
            $hlPlanned = $(if ($null -ne $planLeg -and $planLeg.PSObject.Properties['plannedLegType']) { [string]$planLeg.plannedLegType } else { 'unknown' })
            # adversary-7efea617.json A2 (the legacy-row tail, r2): the expectation is ONLY the sha256 the leg published. A chain row with no receiptSha256 member (a legacy or stub row) has none,
            # so its standing is 'unknown' (an empty expectation never matches), never this read's own hash judging itself; a receipt Get-RowFigures refused (no figures, no binding) is unknown too.
            $hlExpectSha = $(if ($null -ne $publishedSha) { [string]$publishedSha } else { '' })
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R3-MERGE-RESIDUE-1 r1 (adversary-55dcf49e.json A5): a receipt Get-RowFigures REFUSED (its identity is not this run's, or the validator rejected it: a missing
            # evidence manifest, an INVALID or incomplete verdict) is not this leg's receipt, so it binds no host load either: the standing is read from NO receipt (the reader's own unknown, provisional and
            # uncollected answer), never from a result.json that merely hashes to what the refused receipt claims. Get-RowFigures sets resultJsonSha256 BEFORE it validates, so that field alone cannot say so.
            $figRefused = (-not [string]::IsNullOrEmpty([string]$fig.identity)) -or (-not [string]::IsNullOrEmpty([string]$fig.rejected))
            # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1-R4-NARROW-1 r2 (adversary-6596e055.json A5, NARROWED): the chain's own host-load refusal survives this handoff. A chain row that says HOSTLOAD_PROVISIONAL (its class), or whose
            # hostLoadProvisional member is anything but the boolean false, was judged by the chain (at its deadline it skips the read: the unknown, provisional standing). Re-reading the standing here on a fresh
            # default 20 s budget promoted such a row to quiet and counted it in measuredRows, so a row the chain refused reads unknown, provisional and uncollected: no read is made. A legacy row with neither member is unchanged.
            $chainRefusedHostLoad = ($leg.PSObject.Properties['class'] -and [string]::Equals([string]$leg.class, 'HOSTLOAD_PROVISIONAL', [StringComparison]::Ordinal)) -or
                ($leg.PSObject.Properties['hostLoadProvisional'] -and -not ($leg.hostLoadProvisional -is [bool] -and -not $leg.hostLoadProvisional))
            # R2-NARROW-1 r3 (adversary-baf2e69a.json A5): the two reading branches end at the run's ONE absolute deadline ($deadline, set once from MaxTotalSec): a row read cannot run on a fresh 20 s past the cap.
            # Under 1 s to it nothing is read (unknown, provisional, uncounted: the safe side).
            $hl = $(if ($figRefused -or $chainRefusedHostLoad) { Get-VenueLegHostLoad -ReceiptPath '' -PlannedLegType $hlPlanned -ExpectReceiptSha256 '' }
                    elseif ($null -ne $fig.resultJsonSha256) { Get-VenueLegHostLoad -ReceiptPath $hlReceipt -ExpectResultJsonSha256 ([string]$fig.resultJsonSha256) -PlannedLegType $hlPlanned -ExpectReceiptSha256 $hlExpectSha -CallDeadlineUtc $deadline }
                    else { Get-VenueLegHostLoad -ReceiptPath $hlReceipt -PlannedLegType $hlPlanned -ExpectReceiptSha256 '' -CallDeadlineUtc $deadline })
            # R2-NARROW-1 r7 (sol r7 A3, key3 fable r7 parity gap): the standing is judged against the run's absolute end where it is CONSUMED, by the same VenueChain.psm1 guard the chain and the lease batch
            # use. A standing the reader returned at 899.9 s of a 900 s cap, consumed after a suspension at 901 s, reads unknown, provisional and uncollected: the row is kept for the trend file, never measured.
            $hl = Limit-VenueHostLoadToDeadline -Standing $hl -DeadlineUtc $deadline
            $hlLine = Get-VenueReferenceHostLoadRefusal -LegId $(if ($hlReceipt) { [IO.Path]::GetFileNameWithoutExtension($hlReceipt) } else { [string]$planLeg.legId }) -Standing $hl
            if ($hlLine -and $legStatus -ceq 'RAN') { Out-Line $hlLine }
            $rows.Add([ordered]@{
                schema = 'mlv-app/venue-baseline-trend/v1'; utc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ'); venue = $Venue; role = $planLeg.role
                sourceCommit = $commit; leg = $planLeg.legId; card = $planLeg.card; backend = $b; status = $legStatus; failure = $failure
                outcome = $legOutcome; fps = $fig.fps; drops = $fig.drops; stall = $fig.stall; receiptVerification = $fig.verification
                receiptPath = $(if ($leg.PSObject.Properties['receipt'] -and $leg.receipt) { [string]$leg.receipt } else { $null }); buildManifestSha256 = $manifest; runDir = $RunDir; hubLoad = $null
                hostLoadState = [string]$hl.state; hostLoadProvisional = [bool]$hl.provisional
                # VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-RESIDUE-1 r1 (sol r6 B3): the row keeps the standing's collected (Test-DvHostLoadRowClean requires a real $true)
                hostLoadCollected = ($hl.collected -is [bool] -and $hl.collected)
            })
        }
    }
    $stop = $c.result.stopReason
    if ($c.timedOut) { if ($null -eq $typed) { $typed = @{ reason = 'BASELINE_CAP_EXCEEDED'; detail = "the $b chain was still running at the $MaxTotalSec s cap + $KillGraceSec s grace; $(Format-Termination $c.kill)" } }; break }
    if (-not $chainComplete) { if ($null -eq $typed) { $typed = @{ reason = 'CHAIN_FAILED'; detail = "the $b chain exit ($($c.exit)) and its CHAIN_RESULT (exitCode $resultExit) are not a documented, agreeing pair; its legs are recorded as EVIDENCE_INCOMPLETE" } }; break }
    switch ($c.exit) {
        0 { }
        2 {
            # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r5 (adversary pass 7 A8): exit 2 is also the chain's TRANSCRIPT_PATH_REFUSED stop. It keeps reason USAGE (as the baseline's own
            # transcript refusal) but carries the chain's record and the refused name (its NOT_RUN row's reason), never 'refused its arguments (CHAIN_USAGE)'.
            # r5 (pass 8 A7): the path comes only from a NOT_RUN refusal row. r5 (pass 8 A1): after an earlier backend's LEG_FAILED (the one typed cause that lets the next
            # backend run) the first cause still decides the exit, and this chain's refusal and its path are added to that detail, never dropped.
            if ($stop -ceq 'TRANSCRIPT_PATH_REFUSED') {
                $tpr = @(@($c.result.legs) | Where-Object { $_ -and $_.PSObject.Properties['status'] -and [string]$_.status -ceq 'NOT_RUN' -and $_.PSObject.Properties['verdict'] -and [string]$_.verdict -ceq 'TRANSCRIPT_PATH_REFUSED' -and $_.PSObject.Properties['reason'] -and [string]$_.reason } | Select-Object -First 1)
                $tprDetail = "TRANSCRIPT_PATH_REFUSED $(if ($tpr.Count -gt 0) { [string]$tpr[0].reason } else { 'path=unknown (the chain named no NOT_RUN refusal row)' }) (the $b chain refused a transcript name in its run folder; no leg was measured past it)"
                if ($null -eq $typed) { $typed = @{ reason = 'USAGE'; detail = $tprDetail } }
                else { $typed.detail = "$($typed.detail); then $tprDetail" }
            } elseif ($null -eq $typed) { $typed = @{ reason = 'USAGE'; detail = "the $b chain refused its arguments (CHAIN_USAGE)" } }
            break
        }
        3 {
            if ($null -eq $typed) {
                if ($rows.Count -gt 0) { $typed = @{ reason = 'BASELINE_CAP_EXCEEDED'; detail = "the $b chain hit its deadline after $($rows.Count) leg(s) had run" } }
                else { $typed = @{ reason = 'AGENT_BUSY'; detail = "the $b chain reached its deadline with no leg run: the venue claim was held or the venue never went quiet" } }
            }
            break
        }
        { $_ -in 4, 5, 6, 8 } { if ($null -eq $typed) { $typed = @{ reason = 'GATE_REFUSED'; detail = "the $b chain stopped: exit $($c.exit) stopReason=$stop" } }; break }
        7 { if ($null -eq $typed) { $typed = @{ reason = 'LEG_FAILED'; detail = "a leg process of the $b chain exited non-zero (chain exit 7)" } } }
        default { if ($null -eq $typed) { $typed = @{ reason = 'CHAIN_FAILED'; detail = "the $b chain exited $($c.exit)$(if (-not $c.result) { ' with no CHAIN_RESULT' })" } }; break }
    }
    if ($null -ne $typed -and $typed.reason -cne 'LEG_FAILED') { break }
    if ($null -eq $c.result -and $null -eq $typed) { $typed = @{ reason = 'CHAIN_FAILED'; detail = "the $b chain printed no CHAIN_RESULT" }; break }
}
# r10 (adversary pass 15 A3): the operator's transcript copies, written after the LAST chain so no chain's budget pays for one (each a bounded worker of -ProbeTimeoutSec)
foreach ($c in $chains) { Write-ChainTranscriptCopy ([string]$c.backend) ([string]$c.transcriptText) }

# ------------------------------------------------------------------ 4. the trend rows ---------------------------------------------------------------------------
$hubEnd = Get-HubLoad
$load = [ordered]@{ host = $hubStart.host; start = [ordered]@{ utc = $hubStart.utc; commitGiB = $hubStart.commitGiB; cpuPercent = $hubStart.cpuPercent }; end = [ordered]@{ utc = $hubEnd.utc; commitGiB = $hubEnd.commitGiB; cpuPercent = $hubEnd.cpuPercent } }
# r8 (pass 12 A4): rowsAppended is the number of rows the trend file took, set only after the append returned; a failed append leaves it 0
$trendRowsAppended = 0
if ($rows.Count -gt 0) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $TrendFile) | Out-Null
    $text = ($rows | ForEach-Object { $_['hubLoad'] = $load; ($_ | ConvertTo-Json -Compress -Depth 8) }) -join "`n"
    $bytes = [Text.UTF8Encoding]::new($false).GetBytes($text + "`n")
    # F: ONE write under a machine-wide named mutex, the file opened shared for read AND write: a second run appending to the same trend file waits its turn (no sharing violation,
    # no row lost, no line interleaved). The rows are first written to the run dir, so a lost mutex or a failed write still leaves them on disk.
    # VENUE-CHAIN-TRANSCRIPT-DIR-REFUSE-1 r7 (r6 pass 11 A5): the run-dir copy is best effort: a write that fails (a directory at that name) is reported on stderr and never
    # throws past the typed cause decided above (a LEG_FAILED, a chain's transcript refusal) before BASELINE_EXIT, BASELINE_RESULT and its exit code; the trend append goes on
    $rowsCopy = [IO.Path]::Combine($RunDir, 'baseline-rows.jsonl')
    try { [IO.File]::WriteAllBytes($rowsCopy, $bytes) } catch { $rowsCopy = $null; try { [Console]::Error.WriteLine("baseline rows copy write failed for '$([IO.Path]::Combine($RunDir, 'baseline-rows.jsonl'))': $($_.Exception.Message -replace '\s+', ' ')") } catch { } }
    $mutexName = 'Global\MLV-VenueBaselineTrend-' + [BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes([IO.Path]::GetFullPath($TrendFile).ToLowerInvariant()))).Replace('-', '').Substring(0, 24)
    $trendMutex = [Threading.Mutex]::new($false, $mutexName)
    $held = $false
    try {
        try { $held = $trendMutex.WaitOne([TimeSpan]::FromSeconds(60)) } catch [Threading.AbandonedMutexException] { $held = $true }      # an abandoned mutex is ours; a whole-line append by a dead run left no torn line
        if (-not $held) { throw 'the trend-file mutex was not won in 60 s' }
        $fs = [IO.File]::Open($TrendFile, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
        try { $fs.Write($bytes, 0, $bytes.Length) } finally { $fs.Dispose() }
        $trendRowsAppended = $rows.Count
    } catch {
        $trendDetail = "the trend file '$TrendFile' was not appended ($($_.Exception.Message -replace '\s+', ' ')); $(if ($rowsCopy) { "the rows are in $RunDir\baseline-rows.jsonl" } else { 'the run-dir rows copy was not written either: no copy of the rows is on disk (see stderr)' })"
        # r8 (pass 12 A4): an earlier typed cause (a LEG_FAILED) keeps the exit, and the failed append is named after it instead of being dropped
        if ($null -eq $typed) { $typed = @{ reason = 'TREND_APPEND_FAILED'; detail = $trendDetail } }
        else { $typed.detail = "$($typed.detail); then TREND_APPEND_FAILED $trendDetail" }
    }
    finally { if ($held) { try { $trendMutex.ReleaseMutex() } catch { } }; $trendMutex.Dispose() }
}
# I3: a run in which no row carries a figure is never OK. It keeps exit 0 (the BASELINE-EXIT-NO-MEASUREMENT-1 behaviour) under its own token.
# VENUE-LEG-HOSTLOAD-CIM-UNKNOWN-1 r3 (sol r2 B1): a row is measured only when its hostLoadProvisional is the boolean false (a provisional or unknown leg is never counted).
# r6 (sol r5 B3): the same strict row predicate as the matrix (DualVenueRunner.psm1 Test-DvHostLoadRowClean: state exactly 'quiet' AND provisional a real $false,
# and since residue r1 (sol r6 B3) hostLoadCollected a real $true).
$measuredRows = @($rows | Where-Object { $_.status -ceq 'RAN' -and $null -ne $_.fps -and (Test-DvHostLoadRowClean -Row $_) }).Count
$reason = $(if ($typed) { $typed.reason } elseif ($measuredRows -eq 0) { 'NO_MEASUREMENT' } else { 'OK' })
$code = [int]$ExitCodes[$reason]
$noMeasurementDetail = "no row carries a figure ($trendRowsAppended row(s) appended, 0 measured); this is NOT an OK run"
$summary = [ordered]@{
    schema = 'mlv-app/venue-baseline-result/v1'; venue = $Venue; sourceCommit = $commit; buildManifestSha256 = $manifest; runDir = $RunDir; trendFile = $TrendFile
    startedUtc = $startedUtc.ToString('o'); finishedUtc = [DateTime]::UtcNow.ToString('o'); maxTotalSec = $MaxTotalSec; exitCode = $code; reason = $reason
    detail = $(if ($typed) { $typed.detail } elseif ($reason -ceq 'NO_MEASUREMENT') { $noMeasurementDetail } else { $null }); rowsAppended = $trendRowsAppended; measuredRows = $measuredRows
    wallClockBound = $wallClockBound; hubLoad = $load
    chains = @($chains | ForEach-Object { [ordered]@{ backend = $_.backend; exit = $_.exit; timedOut = $_.timedOut; killAttempted = $_.killAttempted; terminationConfirmed = $_.terminationConfirmed
        stopReason = $_.result.stopReason; ran = $_.result.ran; failed = $_.result.failed; notRun = $_.result.notRun } })
}
# r7 (r6 pass 11 A5): the result file is best effort as Stop-Baseline's is: a write that fails (a directory at that name) is reported on stderr, and the typed lines and the
# exit code below still reach the caller (stdout is the run's own contract)
try { [IO.File]::WriteAllText([IO.Path]::Combine($RunDir, 'baseline-result.json'),($summary | ConvertTo-Json -Compress -Depth 8)) } catch { try { [Console]::Error.WriteLine("baseline result file write failed for '$([IO.Path]::Combine($RunDir, 'baseline-result.json'))': $($_.Exception.Message -replace '\s+', ' ')") } catch { } }
Out-Line "BASELINE_EXIT code=$code reason=$reason rows=$($rows.Count)$(if ($typed) { " detail=$($typed.detail)" } elseif ($reason -ceq 'NO_MEASUREMENT') { " detail=$noMeasurementDetail" })"
Out-Line ('BASELINE_RESULT=' + ($summary | ConvertTo-Json -Compress -Depth 8))
Complete-VenueProcess -ExitCode $code
exit $code
