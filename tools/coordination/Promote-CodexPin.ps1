<#
.SYNOPSIS
Promote-CodexPin.ps1 - install a PRIVATE codex at a pinned version, prove it can review, and only
then write the tracked pin (tools/coordination/codex-pin.json) that Invoke-Lane.ps1 reads.

.DESCRIPTION
CODEX-KEY-PRIVATE-PIN-1. Read-only codex lanes (review keys) used to run the shared global npm codex,
which CLI-Currency reinstalls every ~6 h and other projects hold open: a key could change binary
between rounds (the codex 0.162 EXEC_BLIND incident, 2026-10-09), npm could race EBUSY, and no
verdict named its binary. Invoke-Lane.ps1 (Resolve-CodexExe) now runs
    <PinRoot>\<version>\node_modules\.bin\codex.cmd
for a read-only lane when codex-pin.json names <version> and that exe reports it. This script is
the only writer of both the install and the pin. It never touches the global install
(%APPDATA%\npm); it only READS the global `codex --version` when -Version is not given.

Promotion gate, in order; the first failure refuses with its exit code and writes no pin:
  1. npm install --prefix <PinRoot>\<version> @openai/codex@<version>   (skipped when the exe is
     already there and reports <version>)
  2. the installed exe exists and `--version` reports <version>
  3. zero-token sandbox probe: `codex sandbox -P :read-only -C <WorkDir> -- git --version` rc 0,
     elevated first (with -WindowsSandbox auto), unelevated only if elevated fails; the mode that
     passed is the one recorded in the pin
  4. write probe: the same sandbox asked to write (`git init <new dir>`) is DENIED. DENIED is
     positive evidence (PR #339 r2): the sandboxed run exits non-zero without timing out, creates
     nothing, and its stderr carries a write-denial signature, AND a positive control -- the
     identical `git init` WITHOUT the sandbox, same environment, in a scratch dir -- exits 0 and
     creates its target. A write that went through is exit 13; any other outcome is UNPROVEN
     (timed-out / control-failed / no-denial-signature), exit 19, never DENIED
  5. one real `codex exec` PER MODEL in the read-only sandbox, MCP servers disabled exactly as
     Invoke-Lane does for a review key, each classified EXEC_OK by the codex-exec-health rule (at
     least one shell exec ran). MODEL-POSTURE-R16-1: the models probed are the ones the resolver
     currently picks for EVERY lane tier (-Tiers, default sol, luna, astra), because a pinned CLI
     can silently exclude a newer model (the sol tier moved to gpt-6.1-sol while the pin had only
     ever run luna). Every probed model must pass or nothing is promoted. -Model probes that one
     explicit slug instead. This step spends tokens: one short call per model.
  6. write codex-pin.json (temp file + move) -- including `probedModels`, the slugs step 5 proved,
     which Invoke-Lane checks before running a lane on the pin -- and promotion.json evidence

Exit codes:
  0   promoted (pin written)
  2   bad arguments (version not plain semver, no version resolvable, WorkDir missing, a -*TimeoutSec
      that is not a whole number of seconds in 1..86400, -PinFile inside -EvidenceDir or an existing directory, a
      -PinFile / -PinRoot / -EvidenceDir / -ModelsCache that is not a plain drive-rooted file-system path:
      provider-qualified, \\?\ or \\.\, UNC, relative, or naming a reserved DOS device such as NUL);
      nothing is written
  10  npm install failed
  11  installed exe missing, or its --version is not <version>
  12  read-only sandbox probe failed in every candidate sandbox mode
  13  write probe NOT denied (the read-only sandbox let a write through)
  14  an exec probe not EXEC_OK (no shell exec ran: blind, or no exec attempted; a rejected exec beside a
      successful one: EXEC_MIXED; or the probe did not
      end on its own with exit 0: EXEC_TIMED_OUT / EXEC_EXIT_NONZERO); the message names the model,
      and no pin is written even if earlier models passed
  15  a probe reported an auth/login failure -- stopped; this script never runs auth commands
  16  pin or evidence write failed (promotion.json is written before the pin is published, so a
      failed evidence write leaves no pin)
  17  `codex mcp list --json` unreadable, so MCP could not be disabled for the exec probe; or, in any
      step but the tier resolver's start (18), a child could not be started (start-failed) or reading its
      stdout or stderr faulted (stream-read-faulted, naming the stream)
  18  model resolution failed for the exec probe: some tier in -Tiers did not resolve (stale or
      missing models cache, no listed model) (pass -Model to skip it)
  19  write probe UNPROVEN: refused, but not provably by the sandbox (see step 4)
  20  a child's cleanup did not finish within its budget (exit-wait-expired / stream-drain-expired)

ASCII only. PowerShell 7+.
#>
[CmdletBinding()]
param(
    # Version to pin. Default: whatever the global codex reports (read only, never changed).
    [string]$Version = '',
    [string]$PinRoot = 'C:\mlvtmp\codex-pin',
    [string]$PinFile = '',
    # Repo the probes run against (read only). Default: the checkout this script lives in.
    [string]$WorkDir = '',
    [ValidateSet('auto', 'elevated', 'unelevated')]
    [string]$WindowsSandbox = 'auto',
    # Where promotion.json and probe transcripts go. Default: <PinRoot>\<version>-promotion-<utc>.
    [string]$EvidenceDir = '',
    # Exec probe model. Default: none -- every tier in -Tiers is resolved by resolve-codex-tier.py,
    # as a lane would, and each resolved model is probed. -Model probes this one slug only.
    [string]$Model = '',
    # MODEL-POSTURE-R16-1: the lane tiers whose current model the pin must have proven (Invoke-Lane's
    # codex lanes: sol, luna, astra).
    [string[]]$Tiers = @('sol', 'luna', 'astra'),
    # Models cache the resolver reads (default: ~/.codex/models_cache.json); tests point it at a fixture.
    # Every tier resolves from ONE resolver read of it (--tiers). r10: a plain drive-rooted path only (a relative
    # path, which used to be opened from -WorkDir, is refused exit 2 like any other non-plain spelling).
    [string]$ModelsCache = '',
    # r11 (r10 verdict, sol): the three timeouts bind as TEXT. A numeric parameter rounds '0.6' to 1 and '86400.4' to 86400
    # before any range check, so a value outside 1..86400 whole seconds proceeded; each is checked as a whole number below.
    [string]$ExecTimeoutSec = '240',
    [string]$ProbeTimeoutSec = '60',
    [string]$InstallTimeoutSec = '600'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
# ValidateSet matches case-insensitively; the pin carries the canonical lower-case spelling,
# which is the only one Invoke-Lane.ps1 accepts.
$WindowsSandbox = $WindowsSandbox.ToLowerInvariant()
# r5 (r4 pass A10): ValidateSet compares by culture, which ignores U+00AD, so 'elev<SHY>ated' bound and was
# forwarded and stored; Invoke-Lane refuses it ordinally. The same ordinal check here, before any probe.
if (-not (@('auto', 'elevated', 'unelevated') | Where-Object { [string]::Equals($_, $WindowsSandbox, [System.StringComparison]::Ordinal) })) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -WindowsSandbox must be exactly auto, elevated or unelevated"; exit 2
}

# Same rule as Invoke-Lane.ps1 ($CODEX_PIN_EXE_RELATIVE / $CODEX_PIN_VERSION_PATTERN); the
# containment tests pin both literals in both files.
$CODEX_PIN_EXE_RELATIVE = 'node_modules\.bin\codex.cmd'
$CODEX_PIN_VERSION_PATTERN = '\A[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?\z'
# LANE-MODEL-CURRENCY-SOL-6-2-1 r4 (r2b pass 3 A10): every -*TimeoutSec is 1..86400 s, so its milliseconds
# always fit the Int32 waits below (2147484 s overflowed them into an untyped throw).
$MAX_TIMEOUT_SEC = 86400
# LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A3): resolve-codex-tier.py's FETCHED_AT_RE (RFC 3339), the
# one stamp grammar the resolver, this promoter and Invoke-Lane.ps1 share; a test keeps the three equal.
$CODEX_FETCHED_AT_PATTERN = '\A[0-9]{4}-(?:0[1-9]|1[0-2])-(?:0[1-9]|[12][0-9]|3[01])[Tt ](?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](?:\.[0-9]{1,9})?(?:[Zz]|[+-](?:[01][0-9]|2[0-3]):[0-5][0-9])\z'
# LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A4): the pattern bounds every field, and this check adds what a
# pattern cannot see: the day must exist in its month (no 2026-02-30) in a year >= 1. Together they accept
# exactly what the resolver's FETCHED_AT_RE plus datetime.fromisoformat accept. Identical text in both consumers.
function Test-CodexFetchedAtStamp([string]$Text) {
    if ($Text -cnotmatch $CODEX_FETCHED_AT_PATTERN) { return $false }
    $year = [int]$Text.Substring(0, 4); $month = [int]$Text.Substring(5, 2); $day = [int]$Text.Substring(8, 2)
    return ($year -ge 1 -and $day -le [DateTime]::DaysInMonth($year, $month))
}
# r5 (r4 pass A9): a success result's stamp must also be FRESH by the resolver's own rule (resolve-codex-tier.py
# MAX_CACHE_AGE_DAYS = 7, MAX_CLOCK_SKEW = 1 day), so a forged or replayed success naming a stale catalogue is
# refused here as well. r5 pass 2 A1: to the microsecond, as the resolver's fromisoformat reads the fraction (digits
# past the sixth dropped), so both bounds land on the same instants. Call only on a stamp Test-CodexFetchedAtStamp
# accepted. Identical text in both consumers.
function Test-CodexFetchedAtFresh([string]$Text) {
    $offset = [TimeSpan]::Zero
    $sign = $Text[$Text.Length - 6]
    if ($sign -ceq '+' -or $sign -ceq '-') {
        $offset = [TimeSpan]::new([int]$Text.Substring($Text.Length - 5, 2), [int]$Text.Substring($Text.Length - 2, 2), 0)
        if ($sign -ceq '-') { $offset = $offset.Negate() }
    }
    $micro = 0
    if ($Text.Length -gt 20 -and $Text[19] -ceq '.') {
        $micro = [int]([regex]::Match($Text.Substring(20), '\A[0-9]+').Value.PadRight(6, '0').Substring(0, 6))
    }
    try {
        $utc = [DateTime]::new([int]$Text.Substring(0, 4), [int]$Text.Substring(5, 2), [int]$Text.Substring(8, 2),
            [int]$Text.Substring(11, 2), [int]$Text.Substring(14, 2), [int]$Text.Substring(17, 2), [DateTimeKind]::Utc).AddTicks([long]$micro * 10).Subtract($offset)
    } catch { return $false }
    $age = [DateTime]::UtcNow - $utc
    return ($age -le [TimeSpan]::FromDays(7) -and $age -ge [TimeSpan]::FromDays(-1))
}
# codex-exec-health.ps1 classification rule (hub tool, CODEX-KEY-EXEC-PREFLIGHT-1).
$EXEC_OK_PATTERN = '(?m)^[ \t]*(?:succeeded in \d+ms|exited (?!-1 in 0ms)-?\d+ in \d+ms)'
$EXEC_REJECTED_PATTERN = '(?m)^.*(?:Failed to create unified exec process|setup refresh had errors|CreateProcess \{ message: "Rejected).*$'
$AUTH_FAILURE_PATTERN = '(?i)(not logged in|codex login|401 Unauthorized|authentication (required|failed)|please (log|sign) in)'
# Write-denial signature for the sandboxed `git init` (step 4). Live on codex-cli 0.160.1, both
# sandbox modes: "fatal: cannot mkdir <name>: Permission denied"; the rest are the Windows, Rust
# and POSIX spellings of the same denial.
$WRITE_DENIAL_PATTERN = '(?i)(Permission denied|Access is denied|os error 5\b|EACCES)'
# CODEX-PIN-PROMOTION-BOUNDS-1: after a child exits or is killed, the exit wait and the
# stdout/stderr drains share this budget; a grandchild that escaped Kill(true) can hold the pipes
# open forever, so on expiry the step fails with a named reason instead of hanging.
$CLEANUP_BUDGET_SEC = 10

if (-not $PinFile) { $PinFile = Join-Path $PSScriptRoot 'codex-pin.json' }
if (-not $WorkDir) { $WorkDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path }

$evidence = [ordered]@{
    schema = 'mlv-app/codex-pin-promotion/v1'; startedUtc = [DateTime]::UtcNow.ToString('o')
    version = $null; pinRoot = $PinRoot; prefix = $null; exe = $null; workDir = $WorkDir
    windowsSandboxRequested = $WindowsSandbox; steps = [System.Collections.Generic.List[object]]::new()
    result = $null; exitCode = $null
}

# r11 (r10 verdict, sol): the whole milliseconds a wait may still take. FLOOR of the exact remainder, never the truncated
# ElapsedMilliseconds subtracted: 999.8 ms into a 1000 ms budget leaves 0.2 ms, which is no wait at all (0), where
# 1000 - 999 granted a 1 ms wait. Pure: both arguments are milliseconds; the result is in 0..Int32.MaxValue.
function Get-RemainingMs([double]$LimitMs, [double]$ElapsedMs) {
    $left = [math]::Floor($LimitMs - $ElapsedMs)
    if ([double]::IsNaN($left) -or $left -lt 0.0) { return 0 }
    return [int][math]::Min(2147483647.0, $left)
}

# r17 (sol r15 INV-2): a pump that reads one child stream in 4096-character chunks and STOPS at a character cap, setting Exceeded. ReadToEndAsync
# buffers a stream to its end, so a listing that never ended (or was megabytes long) was held whole before any cap was looked at. The pump never
# holds more than the cap plus one chunk. Invoke-Bounded -StreamCapChars uses it, and ends the child as soon as either stream crosses the cap.
function Initialize-CappedStreamType {
    if ('MlvCappedStream' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Text;
using System.Threading.Tasks;
public sealed class MlvCappedStream {
  public volatile bool Exceeded;
  public readonly Task<string> Pump;
  public MlvCappedStream(TextReader reader, int capChars) {
    Pump = System.Threading.Tasks.Task.Run(() => {
      StringBuilder sb = new StringBuilder();
      char[] buffer = new char[4096];
      int n;
      // r18 (adversary pass 17 A3): a read that throws FAULTS the pump (its text is then not used), as ReadToEndAsync does; never a prefix.
      while ((n = reader.Read(buffer, 0, buffer.Length)) > 0) {
        sb.Append(buffer, 0, n);
        if (sb.Length > capChars) { Exceeded = true; break; }
      }
      return sb.ToString();
    });
  }
}
'@
}

function Invoke-Bounded {
    param([string]$Step, [string]$Exe, [string[]]$ArgList, [string]$Cwd, [int]$TimeoutSec, [string]$StdIn = '', [int]$StreamCapChars = 0)
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $Exe
    foreach ($a in $ArgList) { [void]$psi.ArgumentList.Add($a) }
    $psi.WorkingDirectory = $Cwd
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [System.Text.UTF8Encoding]::new($false)
    $psi.StandardErrorEncoding = [System.Text.UTF8Encoding]::new($false)
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A4): ONE deadline, counted from before Process.Start.
    # The exit wait gets only what Process.Start and the stdin write left of it, and a child that ends
    # after the deadline (the caller was held or descheduled) is timedOut with no exit code, never a
    # late exit 0.
    $deadlineMs = [math]::Max(1, $TimeoutSec) * 1000
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    # r20 (adversary pass 19 A4): a child that cannot be started is a typed refusal; the raw throw left the claimed evidence at STARTED.
    # The tier resolver's caller already books its own start failure as exit 18.
    try { $p = [System.Diagnostics.Process]::Start($psi) }
    catch {
        if ($Step -ceq 'resolve-tiers') { throw }
        $why = "start-failed: $($_.Exception.GetBaseException().Message)"
        Add-Step $Step "FAILED: $why"
        Stop-Promotion 17 "${Step}: ${why}"
    }
    $capOut = $null; $capErr = $null; $capExceeded = $false
    if ($StreamCapChars -gt 0) {
        Initialize-CappedStreamType
        $capOut = [MlvCappedStream]::new($p.StandardOutput, $StreamCapChars)
        $capErr = [MlvCappedStream]::new($p.StandardError, $StreamCapChars)
        $o = $capOut.Pump; $e = $capErr.Pump
    } else {
        $o = $p.StandardOutput.ReadToEndAsync()
        $e = $p.StandardError.ReadToEndAsync()
    }
    # r4 (r2b pass 3 A11 sibling :136): the stdin write shares the same deadline. A synchronous Write held
    # the caller until a child that never read its stdin exited (and then threw "the pipe is being closed").
    # A write the child ended early (broken pipe) is not a timeout: its exit code is judged as usual.
    $timedOut = $false
    if ($StdIn) {
        $stdinBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($StdIn)
        $writeTask = $p.StandardInput.BaseStream.WriteAsync($stdinBytes, 0, $stdinBytes.Length)
        $writeLeftMs = Get-RemainingMs $deadlineMs $sw.Elapsed.TotalMilliseconds
        $writeEnded = $false
        try { $writeEnded = $writeLeftMs -gt 0 -and $writeTask.Wait($writeLeftMs) } catch { $writeEnded = $true }
        if (-not $writeEnded) { $timedOut = $true }
    }
    # A write still pending is left to fail when the kill below breaks the pipe; closing over it could block.
    if (-not $timedOut) { try { $p.StandardInput.Close() } catch { } }
    $leftMs = Get-RemainingMs $deadlineMs $sw.Elapsed.TotalMilliseconds
    if (-not $timedOut -and $StreamCapChars -le 0) { $timedOut = -not ($leftMs -gt 0 -and $p.WaitForExit($leftMs)) }
    elseif (-not $timedOut) {
        # r17 (sol r15 INV-2): a capped run waits in slices of at most 25 ms (never past the deadline), so a stream that crosses the cap ends the
        # run at once instead of when the child exits, closes the stream or the timeout fires.
        $exitedInTime = $false
        while (-not $capExceeded) {
            if ($capOut.Exceeded -or $capErr.Exceeded) { $capExceeded = $true; break }
            $sliceMs = [math]::Min(25, (Get-RemainingMs $deadlineMs $sw.Elapsed.TotalMilliseconds))
            if ($sliceMs -le 0) { break }
            if ($p.WaitForExit([int]$sliceMs)) { $exitedInTime = $true; break }
        }
        $timedOut = -not $exitedInTime -and -not $capExceeded
    }
    # r5 (r4 pass A5): full precision and refused AT the deadline; ElapsedMilliseconds truncated 1000.4 ms to 1000,
    # which a greater-than check then accepted.
    if (-not $timedOut -and -not $capExceeded -and $sw.Elapsed.TotalMilliseconds -ge $deadlineMs) { $timedOut = $true }
    # r5 (r4 pass A1, :175): a child that exited in time has not yet ANSWERED in time. Its output drain gets only
    # what is left of the same deadline (the cleanup budget below is for a killed or late child, never a fresh
    # allowance for a result), so output a grandchild held open past the deadline is timedOut, no exit code.
    if (-not $timedOut -and -not $capExceeded) {
        $answered = $false
        if ($StreamCapChars -le 0) {
            $answerLeftMs = Get-RemainingMs $deadlineMs $sw.Elapsed.TotalMilliseconds
            try { $answered = [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), $answerLeftMs) } catch { $answered = $true }
        } else {
            # r17 (adversary A2): the cap binds in this wait too. A child that exited while a descendant held its pipes open (and went on writing)
            # used to be waited on, uncapped, until the streams closed or the deadline passed; the drain is sliced like the exit wait above.
            while ($true) {
                if ($capOut.Exceeded -or $capErr.Exceeded) { $capExceeded = $true; break }
                $sliceMs = [math]::Min(25, (Get-RemainingMs $deadlineMs $sw.Elapsed.TotalMilliseconds))
                if ($sliceMs -le 0) { break }
                try { if ([System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), [int]$sliceMs)) { $answered = $true; break } } catch { $answered = $true; break }
            }
        }
        if (-not $capExceeded -and (-not $answered -or $sw.Elapsed.TotalMilliseconds -ge $deadlineMs)) { $timedOut = $true }
    }
    # r17: a stream may cross the cap in the very moment the child exits; the pumps are read once more after the answer step.
    if ($StreamCapChars -gt 0 -and ($capOut.Exceeded -or $capErr.Exceeded)) { $capExceeded = $true }
    $killError = $null
    if (($timedOut -or $capExceeded) -and -not $p.HasExited) { try { $p.Kill($true) } catch { $killError = $_.Exception.Message } }
    # Bounded cleanup: the post-kill exit wait has its own deadline, the stream drains get what is
    # left of the same budget, and neither is ever an unbounded wait.
    $budgetMs = $CLEANUP_BUDGET_SEC * 1000
    $cleanup = [System.Diagnostics.Stopwatch]::StartNew()
    # r11 (adversary A7): the exit wait gets what is left of the cleanup budget at the moment it is asked for, and an exit OBSERVED at or
    # after the budget is expiry (exit-wait-expired), however completely the streams drained: a full-budget wait started late could return
    # true past the budget and the failure was never raised.
    $exited = $p.WaitForExit((Get-RemainingMs $budgetMs $cleanup.Elapsed.TotalMilliseconds))
    if ($exited -and $cleanup.Elapsed.TotalMilliseconds -ge $budgetMs) { $exited = $false }
    $drained = $false
    # r17 (adversary A2): a run ended because a stream crossed the cap has nothing left to drain: the listing is refused, and a descendant still
    # holding a pipe open must not turn that refusal into the 10 s cleanup expiry (exit 20).
    if ($exited -and $capExceeded) { $drained = $true }
    elseif ($exited) {
        $leftMs = Get-RemainingMs $budgetMs $cleanup.Elapsed.TotalMilliseconds
        try { $drained = [System.Threading.Tasks.Task]::WaitAll([System.Threading.Tasks.Task[]]@($o, $e), $leftMs) } catch { $drained = $true }
        # r13 (r12 pass A2): the clock is read once more after the drain. WaitAll on tasks already complete returns true at once, even with
        # no time left, so a promoter descheduled past the budget between the exit check and the drain finished cleanup late and returned
        # success; a drain OBSERVED at or after the budget is stream-drain-expired (exit 20), like the exit check above.
        if ($drained -and $cleanup.Elapsed.TotalMilliseconds -ge $budgetMs) { $drained = $false }
    }
    $failure = if (-not $exited) { 'exit-wait-expired' } elseif (-not $drained) { 'stream-drain-expired' } else { $null }
    $run = [pscustomobject]@{
        exit = if ($timedOut -or $capExceeded -or -not $exited) { $null } else { $p.ExitCode }; timedOut = $timedOut; capExceeded = $capExceeded
        out = if ($o.IsCompletedSuccessfully) { $o.Result } else { '' }
        err = if ($e.IsCompletedSuccessfully) { $e.Result } else { '' }
        seconds = [math]::Round($sw.Elapsed.TotalSeconds, 1); argv = @($ArgList)
        killError = $killError; cleanupFailure = $failure
    }
    # r19 (sol r18): a stdout or stderr read that FAULTED has ended, but it is not a completed read, so what the child said is unknown. The three WaitAll
    # catches above only mean "ended". Both read routes and every caller are refused here, as the launcher refuses a faulted inventory read; a cap or a
    # deadline that came first keeps its own refusal, and so does an unfinished drain (exit 20 below).
    if (-not $failure -and -not $timedOut -and -not $capExceeded) {
        $faults = @(foreach ($read in @(@('stdout', $o), @('stderr', $e))) {
            if (-not $read[1].IsCompletedSuccessfully) { '{0} ({1})' -f $read[0], $(if ($read[1].Exception) { $read[1].Exception.GetBaseException().Message } else { 'canceled' }) }
        })
        if ($faults.Count -gt 0) {
            $why = "stream-read-faulted: $($faults -join ', ')"
            Add-Step $Step "FAILED: $why" $run
            Stop-Promotion 17 "${Step}: ${why}; the output of this child is not usable"
        }
    }
    if ($failure) {
        $after = if ($timedOut) { "a ${TimeoutSec}s timeout" } else { 'exit' }
        $killNote = if ($killError) { "; Kill(true) failed: $killError" } else { '' }
        Add-Step $Step "FAILED: cleanup $failure" $run
        Stop-Promotion 20 ("{0}: {1} after {2} (cleanup budget {3}s){4}" -f $Step, $failure, $after, $CLEANUP_BUDGET_SEC, $killNote)
    }
    $run
}

function Get-Tail([string]$Text, [int]$Max = 1500) {
    if ([string]::IsNullOrEmpty($Text)) { return '' }
    if ($Text.Length -le $Max) { return $Text }
    return $Text.Substring($Text.Length - $Max)
}

function Add-Step([string]$Name, [string]$Outcome, $Run = $null, [hashtable]$Extra = @{}) {
    $s = [ordered]@{ name = $Name; outcome = $Outcome; utc = [DateTime]::UtcNow.ToString('o') }
    if ($null -ne $Run) {
        $s.argv = $Run.argv; $s.exit = $Run.exit; $s.timedOut = $Run.timedOut; $s.seconds = $Run.seconds
        $s.stdoutTail = Get-Tail $Run.out; $s.stderrTail = Get-Tail $Run.err
        $s.killError = $Run.killError; $s.cleanupFailure = $Run.cleanupFailure
    }
    foreach ($k in $Extra.Keys) { $s[$k] = $Extra[$k] }
    $evidence.steps.Add($s)
    Write-Host ("[promote-codex-pin] {0}: {1}" -f $Name, $Outcome)
}

# Returns $true only when promotion.json was written. r4 (r2b pass 3 A8): the success path refuses (exit 16)
# on $false; r4 (A7): nothing is written before the evidence dir passed its checks ($evidence.evidenceDir set).
function Write-Evidence {
    if (-not $evidence.Contains('evidenceDir') -or -not $evidence.evidenceDir) { return $false }
    # r5 (r4 pass A3/A2): written to a temp file beside it and MOVED over promotion.json, never truncated in place,
    # so a write that fails part way leaves the previous document whole (the message that names it stays true),
    # and a promotion.json that is a hard link to another file is replaced as a name, never written through.
    $evidenceFile = Join-Path $evidence.evidenceDir 'promotion.json'
    # r5 pass 2 A8: an unpredictable temp name created with CreateNew, never an existing name written through (a
    # pre-placed 'promotion.json.tmp<PID>' hard link to the live pin was overwritten by the old WriteAllText).
    $evidenceTemp = "$evidenceFile.tmp-" + [guid]::NewGuid().ToString('N')
    try {
        $evidence.endedUtc = [DateTime]::UtcNow.ToString('o')
        $tempStream = [System.IO.File]::Open($evidenceTemp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
        try {
            $evidenceBytes = [System.Text.UTF8Encoding]::new($false).GetBytes(($evidence | ConvertTo-Json -Depth 8))
            $tempStream.Write($evidenceBytes, 0, $evidenceBytes.Length)
        } finally { $tempStream.Dispose() }
        [System.IO.File]::Move($evidenceTemp, $evidenceFile, $true)
        return $true
    } catch {
        Remove-Item -LiteralPath $evidenceTemp -Force -ErrorAction SilentlyContinue
        Write-Host "[promote-codex-pin] evidence write failed: $($_.Exception.Message)"
        return $false
    }
}

function Stop-Promotion([int]$Code, [string]$Why) {
    $evidence.result = "REFUSED: $Why"; $evidence.exitCode = $Code
    # r5 (r4 pass A3, :229): a refusal whose evidence rewrite fails says so, instead of leaving whatever an
    # earlier write put in promotion.json to stand unremarked (only once the evidence dir is in use).
    if (-not (Write-Evidence) -and $evidence.Contains('evidenceDir') -and $evidence.evidenceDir) {
        Write-Host "[promote-codex-pin] evidence rewrite failed: promotion.json does not record this refusal (exit $Code)"
    }
    Write-Host "[promote-codex-pin] REFUSED exit $Code -- $Why"
    exit $Code
}

function Test-AuthFailure($Run, [string]$Step) {
    if ($null -ne $Run -and (($Run.out + "`n" + $Run.err) -match $AUTH_FAILURE_PATTERN)) {
        Add-Step $Step 'AUTH_FAILURE' $Run
        Stop-Promotion 15 "auth/login failure reported during $Step ('$($Matches[0])'); not attempting any auth command"
    }
}

# ------------------------------------------------------------------ 0. arguments
$timeoutSeconds = @{}
foreach ($bound in @(@('-ExecTimeoutSec', $ExecTimeoutSec), @('-ProbeTimeoutSec', $ProbeTimeoutSec), @('-InstallTimeoutSec', $InstallTimeoutSec))) {
    # r11: a plain decimal whole number only (no sign, fraction, exponent, hex or blank), then the range. At most 7 digits, so
    # the [int] below never overflows; 86400 is the cap.
    $boundText = [string]$bound[1]
    if ($boundText -cnotmatch '\A[0-9]{1,7}\z' -or [int]$boundText -lt 1 -or [int]$boundText -gt $MAX_TIMEOUT_SEC) {
        Write-Host "[promote-codex-pin] REFUSED exit 2 -- $($bound[0]) '$boundText' is not a whole number of seconds in 1..$MAX_TIMEOUT_SEC"; exit 2
    }
    $timeoutSeconds[$bound[0]] = [int]$boundText
}
$execTimeoutSeconds = $timeoutSeconds['-ExecTimeoutSec']; $probeTimeoutSeconds = $timeoutSeconds['-ProbeTimeoutSec']; $installTimeoutSeconds = $timeoutSeconds['-InstallTimeoutSec']
# LANE-MODEL-CURRENCY-SOL-6-2-1 r10 (r9 pass 4 A2): every path this script writes through or hands to the resolver
# is a PLAIN drive-rooted file-system path ('C:\dir\leaf'), checked as text before anything is read or written. A
# provider-qualified spelling ('FileSystem::C:\...', 'Microsoft.PowerShell.Core\FileSystem::...'), a verbatim or
# device path ('\\?\C:\...', '\\.\...'), a UNC path, a relative or drive-relative path ('dir', 'C:dir') and a second
# colon (an alternate data stream) are each a typed exit 2: PowerShell cmdlets and System.IO read such spellings
# differently, so the containment check and the write could name two different files. Returns the reason, or $null.
function Get-PlainPathRefusal([string]$Path) {
    if ([string]::IsNullOrEmpty($Path)) { return 'it is empty' }
    if ($Path.StartsWith('\\') -or $Path.StartsWith('//') -or $Path.StartsWith('\/') -or $Path.StartsWith('/\')) {
        return 'it is a UNC, verbatim or device path'
    }
    if ($Path -cnotmatch '\A[A-Za-z]:[\\/]') {
        if ($Path.Contains('::')) { return 'it is provider-qualified' }
        return 'it is not rooted at a drive letter (relative, drive-relative or provider path)'
    }
    if ($Path.IndexOf([char]':', 2) -ge 0) { return 'it carries a second colon (an alternate data stream or provider spelling)' }
    if ($Path.IndexOfAny([System.IO.Path]::GetInvalidPathChars()) -ge 0) { return 'it carries a character no file-system path may hold' }
    # r10 pass 5 A8: .NET's invalid-path set no longer holds the Windows file-name reserved characters, so a wildcard
    # ('models?.json') or another reserved character passed. None of them can name a file on Windows.
    if ($Path.Substring(2).IndexOfAny([char[]]@('*', '?', '"', '<', '>', '|')) -ge 0) { return 'it carries a wildcard or a character Windows reserves in file names' }
    # r11 (r10 verdict, sol): a DOS device name is a device wherever it sits and whatever extension follows it ('NUL.json' is
    # the NUL device, not a file), and Win32 strips a trailing dot or space, so 'pin.json.' names 'pin.json'. Neither can be
    # a file this script writes, reads or hands to the resolver. Every segment is judged; '.' and '..' are path syntax.
    foreach ($segment in $Path.Substring(3).Split([char[]]@('\', '/'))) {
        if ($segment.Length -eq 0 -or $segment -ceq '.' -or $segment -ceq '..') { continue }
        if ($segment.EndsWith('.') -or $segment.EndsWith(' ')) { return "its segment '$segment' ends with a dot or a space (Windows strips it, so it names another file)" }
        $stem = $segment.Split('.')[0].TrimEnd(' ')
        if ([regex]::IsMatch($stem, '\A(?:CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[0-9\u00B2\u00B3\u00B9]|LPT[0-9\u00B2\u00B3\u00B9])\z',
                [System.Text.RegularExpressions.RegexOptions]::IgnoreCase -bor [System.Text.RegularExpressions.RegexOptions]::CultureInvariant)) {
            return "its segment '$segment' is a reserved DOS device name ($stem)"
        }
    }
    return $null
}
$plainPathArgs = @(@('-PinFile', $PinFile), @('-PinRoot', $PinRoot))
if ($EvidenceDir) { $plainPathArgs += , @('-EvidenceDir', $EvidenceDir) }
if ($ModelsCache) { $plainPathArgs += , @('-ModelsCache', $ModelsCache) }
foreach ($pathArg in $plainPathArgs) {
    $plainRefusal = Get-PlainPathRefusal $pathArg[1]
    if ($plainRefusal) {
        Write-Host "[promote-codex-pin] REFUSED exit 2 -- $($pathArg[0]) '$($pathArg[1])' cannot be resolved as a plain drive-rooted file-system path: $plainRefusal"; exit 2
    }
}
if (-not (Test-Path -LiteralPath $WorkDir -PathType Container)) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- WorkDir not found: $WorkDir"; exit 2
}
if (-not $Version) {
    $globalExe = Join-Path $env:APPDATA 'npm\codex.cmd'
    if (Test-Path -LiteralPath $globalExe -PathType Leaf) {
        $gv = Invoke-Bounded -Step 'global-version' -Exe $globalExe -ArgList @('--version') -Cwd $WorkDir -TimeoutSec 30
        if ($gv.exit -eq 0 -and $gv.out -match '(?m)^codex-cli\s+(\S+)\s*$') { $Version = $Matches[1] }
    }
    if (-not $Version) { Write-Host '[promote-codex-pin] REFUSED exit 2 -- no -Version and the global codex version is unreadable'; exit 2 }
}
if ($Version -cnotmatch $CODEX_PIN_VERSION_PATTERN) {   # r4 pass A6: case-sensitive (U+212A is not [A-Za-z])
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- version '$Version' is not plain semver"; exit 2
}
if (-not $EvidenceDir) {
    $EvidenceDir = [System.IO.Path]::Combine($PinRoot, ('{0}-promotion-{1}' -f $Version, [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ')))
}
# r4 (r2b pass 3 A7): the evidence dir is this script's scratch (promotion.json, probe transcripts, the
# write-probe dirs), so a -PinFile inside it was overwritten by evidence. Both are compared as full paths
# (PowerShell's location for a relative path, as Move-Item reads it) and the pin is refused, exit 2, before
# anything is written. $PinFile stays that full path, so the staged pin and the move name one file.
# r4 pass A10: a path PowerShell cannot resolve (a drive that does not exist) is a typed exit 2, not a raw throw.
# r15 (r15 pass A2): -PinRoot too; its first resolution (for the pre-creation checks below) threw, exit 1, on a missing drive.
# r17 (sol r15 INV-5): each argument is resolved exactly ONCE, here, and every later use reads the saved result. The lookups after this loop
# (-PinFile, -EvidenceDir and -PinRoot again) threw outside the guard when a mapped or removable drive was gone by then: exit 1 and a raw
# provider error instead of the typed exit 2 naming the argument.
$resolvedPathArg = @{}
foreach ($pathArg in @(@('-PinFile', $PinFile), @('-PinRoot', $PinRoot), @('-EvidenceDir', $EvidenceDir))) {
    try { $resolvedPathArg[$pathArg[0]] = [System.IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($pathArg[1])) }
    catch { Write-Host "[promote-codex-pin] REFUSED exit 2 -- $($pathArg[0]) '$($pathArg[1])' cannot be resolved: $($_.Exception.Message)"; exit 2 }
}
# r18 (adversary pass 16 A3): from here on every path is the saved FILE-SYSTEM path. -EvidenceDir and -PinRoot kept their original spelling, so a
# session PSDrive (P:\evidence) passed the checks, was created, and only then failed in System.IO, which cannot see a session drive.
$PinFile = $resolvedPathArg['-PinFile']; $PinRoot = $resolvedPathArg['-PinRoot']; $EvidenceDir = $resolvedPathArg['-EvidenceDir']
$prefix = [System.IO.Path]::Combine($PinRoot, $Version)
$exe = [System.IO.Path]::Combine($prefix, $CODEX_PIN_EXE_RELATIVE)
$evidence.version = $Version; $evidence.prefix = $prefix; $evidence.exe = $exe
# r11 (r10 verdict, sol): the pin is a FILE. A -PinFile that names an existing directory (a junction to the evidence dir, or any
# other directory) made the final Move-Item put the staged pin INSIDE it and report success while -PinFile was still a directory.
if (Test-Path -LiteralPath $PinFile -PathType Container) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is an existing directory (a junction or link to one included); it must name the pin FILE"; exit 2
}
$evidenceFull = $resolvedPathArg['-EvidenceDir'].TrimEnd('\', '/')
# r9 (r9 re-pass A1): an EXACT-case prefix only. Two paths that differ by case may be distinct directories (a
# case-sensitive NTFS directory), so a different spelling is left to the file-system marker below, which applies
# the file system's own case rules.
if ($PinFile.Equals($evidenceFull, [System.StringComparison]::Ordinal) -or
    $PinFile.StartsWith($evidenceFull + '\', [System.StringComparison]::Ordinal)) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is inside -EvidenceDir '$evidenceFull' (the evidence would overwrite it)"; exit 2
}
# r11 (adversary A1): the converse of the check above. A -PinFile that is an ANCESTOR of the evidence dir or of -PinRoot (or is -PinRoot)
# was absent at entry, passed the directory check, and then the directories created below turned it into a directory: the staged
# pin was moved INTO it and the run exited 0. Refused here, before anything is created; the publication below is a file move that
# can never treat the destination as a container, which backs this up for a spelling this text compare cannot see.
$pinRootFull = $resolvedPathArg['-PinRoot'].TrimEnd('\', '/')
# r13 (r12 pass A1): an EXACT-case compare, like the inside-the-evidence check above. OrdinalIgnoreCase equated the distinct siblings
# Pin and pin of a case-sensitive directory and refused a -PinFile that is no ancestor of anything. A differently cased spelling of a
# real ancestor is caught by the file system itself: Test-PinBecameDirectory right after each directory this script creates.
function Test-PinTextAncestor([string]$Created, [string]$Pin) {
    return $Created.Equals($Pin, [System.StringComparison]::Ordinal) -or
        $Created.StartsWith($Pin.TrimEnd('\', '/') + '\', [System.StringComparison]::Ordinal)
}
function Test-PinBecameDirectory { return (Test-Path -LiteralPath $PinFile -PathType Container) }
foreach ($created in @(@('-EvidenceDir', $evidenceFull), @('-PinRoot', $pinRootFull))) {
    if (Test-PinTextAncestor $created[1] $PinFile) {
        Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is -PinRoot/-EvidenceDir itself or an ancestor of $($created[0]) '$($created[1])' (creating it would turn the pin file into a directory)"; exit 2
    }
}
# r14 (r13 pass A3): the exact-case compare above leaves a differently cased spelling to the file system, but Test-PinBecameDirectory
# only saw it AFTER New-Item had created the directory (and, for -PinRoot, after the evidence claim and a REFUSED receipt): an argument
# refusal that wrote first. The file system's own case rule is now asked BEFORE anything is created: a -PinFile that matches a created
# directory ignoring case is that directory or its ancestor unless a directory holding one of the differing segments is case-SENSITIVE
# (its flag, FileCaseSensitiveInfo, read from the deepest existing directory, whose flag a new subdirectory inherits). An unreadable
# flag counts as case-insensitive, the Windows default, so the doubt refuses. Distinct siblings of a case-sensitive directory still pass.
function Test-PinFoldedAncestor([string]$Created, [string]$Pin) {
    return $Created.Equals($Pin, [System.StringComparison]::OrdinalIgnoreCase) -or
        $Created.StartsWith($Pin.TrimEnd('\', '/') + '\', [System.StringComparison]::OrdinalIgnoreCase)
}
function Test-DirectoryCaseSensitive([string]$Dir) {
    $existing = $Dir
    while (-not (Test-Path -LiteralPath $existing -PathType Container)) {
        $parent = [System.IO.Path]::GetDirectoryName($existing)
        if ([string]::IsNullOrEmpty($parent) -or $parent -eq $existing) { return $false }
        $existing = $parent
    }
    if (-not ('MlvPinCaseSensitive' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class MlvPinCaseSensitive {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
  [DllImport("kernel32.dll", SetLastError=true)]
  static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int infoClass, out uint flags, uint size);
  public static bool Of(string directory) {
    // FILE_READ_ATTRIBUTES + FILE_FLAG_BACKUP_SEMANTICS; FileCaseSensitiveInfo = 23, FILE_CS_FLAG_CASE_SENSITIVE_DIR = 1.
    using (SafeFileHandle h = CreateFileW(directory, 0x80, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
      if (h.IsInvalid) return false;
      uint flags;
      if (!GetFileInformationByHandleEx(h, 23, out flags, 4)) return false;
      return (flags & 1) != 0;
    }
  }
}
'@
    }
    return [MlvPinCaseSensitive]::Of($existing)
}
function Test-PinFoldedAncestorOnDisk([string]$Created, [string]$Pin) {
    if (-not (Test-PinFoldedAncestor $Created $Pin)) { return $false }
    $pinSegments = $Pin.TrimEnd('\', '/').Split([char]'\')
    $createdSegments = $Created.Split([char]'\')
    $holder = $pinSegments[0] + '\'   # the drive; a drive letter is never case-sensitive
    for ($i = 1; $i -lt $pinSegments.Count; $i++) {
        if (-not [string]::Equals($pinSegments[$i], $createdSegments[$i], [System.StringComparison]::Ordinal) -and (Test-DirectoryCaseSensitive $holder)) {
            return $false
        }
        $holder = [System.IO.Path]::Combine($holder, $pinSegments[$i])
    }
    return $true
}
# r14 fix iteration 2 (r14 pass 11 A1): the install prefix (<-PinRoot>\<version>) is created too, so a -PinFile that names it (or an
# ancestor of it) is refused here as well; it used to pass, claim the evidence, create the prefix and only then exit 2.
# r15 (r15 pass A1): $pinRootFull has its trailing separator trimmed, so a drive-root -PinRoot (C:\) is 'C:' and Combine('C:', v)
# is the drive-RELATIVE 'C:v', never the C:\v the install creates. A separator is always put back before the leaf.
function Join-UnderDirectory([string]$Dir, [string]$Leaf) { return $Dir.TrimEnd('\', '/') + '\' + $Leaf }
$prefixFull = Join-UnderDirectory $pinRootFull $Version
foreach ($foldTarget in @(@('-EvidenceDir', $evidenceFull), @('-PinRoot', $pinRootFull), @('the install prefix', $prefixFull))) {
    if (Test-PinFoldedAncestorOnDisk $foldTarget[1] $PinFile) {
        Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is, under this file system's case rules, -PinRoot/-EvidenceDir itself or an ancestor of $($foldTarget[0]) '$($foldTarget[1])' (creating it would turn the pin file into a directory); nothing created"; exit 2
    }
}
# r14 fix iteration 1 (r14 pass A3): the converse direction too. -PinFile C:\x\EVIDENCE\codex-pin.json with -EvidenceDir C:\x\evidence passed
# the exact-case inside check above, and the marker check below caught it only after New-Item had created the evidence dir. The same case
# rule now refuses a pin inside the evidence dir under another spelling of its case, before anything is created.
if (Test-PinFoldedAncestorOnDisk $PinFile $evidenceFull) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is, under this file system's case rules, inside -EvidenceDir '$evidenceFull' (the evidence would overwrite it); nothing created"; exit 2
}
# r9 (r8 pass A2): the marker is visible from the pin's ANCESTORS, so a pin that sits BELOW the evidence dir
# through a junction or symlink (alias -> <evidence>\sub: the alias's own ancestors never include the evidence
# dir) passed. The pin's directory is therefore also resolved PHYSICALLY (every link on the way followed) and its
# ancestors are probed too, and the two real paths are compared. A path that cannot be resolved is refused.
function Get-PhysicalPath([string]$Path, [int]$Depth = 0) {
    $full = [System.IO.Path]::GetFullPath($Path)
    $current = [System.IO.Path]::GetPathRoot($full)
    $separators = [char[]]@('\', '/')
    foreach ($segment in $full.Substring($current.Length).Split($separators, [System.StringSplitOptions]::RemoveEmptyEntries)) {
        $current = [System.IO.Path]::Combine($current, $segment)
        $item = Get-Item -LiteralPath $current -Force -ErrorAction SilentlyContinue
        if ($null -ne $item -and $item.LinkTarget) {
            if ($Depth -ge 32) { throw "more than 32 links followed resolving '$Path'" }
            $target = $item.ResolveLinkTarget($true)
            if ($null -ne $target) { $current = Get-PhysicalPath $target.FullName ($Depth + 1) }
        }
    }
    $current
}
# r11 (r10 verdict, sol): Get-PhysicalPath follows links, but a drive letter made with SUBST (R: -> C:\evidence\sub) is not a link:
# the walk stopped at 'R:\' and never saw the evidence ancestor. The OPERATING SYSTEM's own answer for where a directory really is
# (GetFinalPathNameByHandle on an opened handle, which resolves SUBST drives, junctions and symlinks together) is asked as well.
if (-not ('MlvPinFinalPath' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class MlvPinFinalPath {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder buffer, uint length, uint flags);
  public static string Of(string directory) {
    // access 0 + FILE_FLAG_BACKUP_SEMANTICS: a handle for attribute queries on a directory; share read|write|delete.
    using (SafeFileHandle h = CreateFileW(directory, 0, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
      if (h.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateFile " + directory);
      StringBuilder sb = new StringBuilder(1024);
      uint n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0);
      if (n >= sb.Capacity) { sb = new StringBuilder((int)n + 1); n = GetFinalPathNameByHandleW(h, sb, (uint)sb.Capacity, 0); }
      if (n == 0) throw new Win32Exception(Marshal.GetLastWin32Error(), "GetFinalPathNameByHandle " + directory);
      string s = sb.ToString();
      if (s.StartsWith("\\\\?\\UNC\\", StringComparison.Ordinal)) return "\\\\" + s.Substring(8);
      if (s.StartsWith("\\\\?\\", StringComparison.Ordinal)) return s.Substring(4);
      return s;
    }
  }
}
'@
}
# The final path of $Dir, or of its deepest existing ancestor with the missing remainder appended.
function Get-FinalDirectoryPath([string]$Dir) {
    $existing = $Dir; $rest = @()
    while ($existing -and -not (Test-Path -LiteralPath $existing -PathType Container)) {
        $parent = [System.IO.Path]::GetDirectoryName($existing)
        if ($parent -eq $existing) { break }
        $rest = @([System.IO.Path]::GetFileName($existing)) + $rest
        $existing = $parent
    }
    $final = [MlvPinFinalPath]::Of($existing)
    foreach ($leaf in $rest) { $final = [System.IO.Path]::Combine($final, $leaf) }
    return $final
}
# r17 (sol r15 INV-5): the install prefix was compared with -PinFile by NAME only, so -PinRoot spelled through a drive alias (SUBST or a mapped
# drive) and -PinFile spelled physically named the same prospective <PinRoot>\<version> directory and passed; the evidence dir and the version
# directory were then created before the refusal. The operating system's own answer for where each directory really is (the final path, which
# resolves SUBST drives, junctions and symlinks together; Get-FinalDirectoryPath) is asked for -PinFile and for every directory this script is
# about to create, BEFORE anything is created, and the same case-aware ancestor rule is applied to those final paths. A path that cannot be
# resolved to its final path is refused too.
try {
    $pinFinal = [System.IO.Path]::Combine((Get-FinalDirectoryPath ([System.IO.Path]::GetDirectoryName($PinFile))), [System.IO.Path]::GetFileName($PinFile))
    foreach ($finalTarget in @(@('-EvidenceDir', $evidenceFull), @('-PinRoot', $pinRootFull), @('the install prefix', $prefixFull))) {
        # r17 (adversary A6): a drive root was trimmed to 'C:', and a lookup of 'C:' is drive-RELATIVE (the current directory on that drive).
        $targetArg = if ($finalTarget[1] -match '^[A-Za-z]:$') { $finalTarget[1] + '\' } else { $finalTarget[1] }
        $targetFinal = (Get-FinalDirectoryPath $targetArg).TrimEnd('\', '/')
        # r17 (adversary A5): the converse too: a pin INSIDE the evidence dir by final path (a junction alias of its parent) is refused before the
        # evidence dir is created; only the ancestor direction was tested here, so the marker check refused it after New-Item.
        if ($finalTarget[0] -eq '-EvidenceDir' -and (Test-PinFoldedAncestorOnDisk $pinFinal $targetFinal)) {
            Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is, by the operating system's own path for it ('$pinFinal'), inside -EvidenceDir '$($finalTarget[1])' (final path '$targetFinal'), spelled through a drive alias, junction or link (the evidence would overwrite it); nothing created"; exit 2
        }
        if (Test-PinFoldedAncestorOnDisk $targetFinal $pinFinal) {
            Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is, by the operating system's own path for it ('$pinFinal'), $($finalTarget[0]) '$($finalTarget[1])' (final path '$targetFinal') itself or an ancestor of it, spelled through a drive alias, junction or link (creating it would turn the pin file into a directory); nothing created"; exit 2
        }
    }
} catch {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' or a directory this run creates cannot be resolved to its final path: $($_.Exception.Message); nothing created"; exit 2
}
New-Item -ItemType Directory -Force -Path $EvidenceDir | Out-Null
if (Test-PinBecameDirectory) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- creating -EvidenceDir '$EvidenceDir' made -PinFile '$PinFile' a directory (the file system reads the pin as an ancestor of the evidence dir under another spelling); no pin written"; exit 2
}
# r4 pass A2: the string check above misses another SPELLING of the same directory (a junction, symlink or
# 8.3 alias). Containment is checked physically: a uniquely named marker created in the evidence dir must not
# be visible from the pin's directory or from any of its ancestors. The marker is removed at once.
$guardName = '.pin-guard-' + [guid]::NewGuid().ToString('N')
$guardPath = Join-Path $EvidenceDir $guardName
try { [System.IO.File]::WriteAllText($guardPath, '') }
catch { Write-Host "[promote-codex-pin] REFUSED exit 2 -- -EvidenceDir '$EvidenceDir' is not writable: $($_.Exception.Message)"; exit 2 }
$pinInEvidence = $false
$probeDir = $null
$pinDirectories = [System.Collections.Generic.List[string]]::new()
$pinDirectories.Add([System.IO.Path]::GetDirectoryName($PinFile))
try {
    $pinDirectories.Add((Get-PhysicalPath ([System.IO.Path]::GetDirectoryName($PinFile))))
    $pinDirectories.Add((Get-FinalDirectoryPath ([System.IO.Path]::GetDirectoryName($PinFile))))
} catch {
    Remove-Item -LiteralPath $guardPath -Force -ErrorAction SilentlyContinue
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' cannot be resolved to a physical path: $($_.Exception.Message)"; exit 2
}
# r9 (r9 pass A2): containment is decided by the FILE SYSTEM only (the marker below), never by comparing two path
# strings: an OrdinalIgnoreCase compare equated the distinct siblings evidence and Evidence of a case-sensitive
# directory and refused a pin that is not inside the evidence dir.
foreach ($startDir in $pinDirectories) {
    if ($pinInEvidence) { break }
    $probeDir = $startDir
    while ($probeDir) {
        if (Test-Path -LiteralPath (Join-Path $probeDir $guardName)) { $pinInEvidence = $true; break }
        $parentDir = [System.IO.Path]::GetDirectoryName($probeDir)
        if ($parentDir -eq $probeDir) { break }
        $probeDir = $parentDir
    }
}
Remove-Item -LiteralPath $guardPath -Force -ErrorAction SilentlyContinue
if ($pinInEvidence) {
    Write-Host "[promote-codex-pin] REFUSED exit 2 -- -PinFile '$PinFile' is inside -EvidenceDir '$EvidenceDir' through another spelling of it ('$probeDir'); the evidence would overwrite it"; exit 2
}
# r5 (r4 pass A1/A2): promotion.json belongs to ONE run. It is claimed here with CreateNew, so an evidence dir that
# already holds one (a concurrent or earlier promotion's evidence, which a later write would replace under that
# run's published pin, or a hard link to the pin itself) is refused before anything is written there.
$claimPath = Join-Path $EvidenceDir 'promotion.json'
# r5 pass 2 A6: the claim writes this run's evidence (result STARTED), never an empty receipt, so a run that dies
# before its next evidence write still leaves a readable promotion.json naming what it was.
$evidence.result = "STARTED (pid $PID; no outcome recorded yet)"
# r9 (r8 pass A3): the claim is published WHOLE. The STARTED evidence is written to an unpredictable temp name
# (CreateNew) and then moved to promotion.json WITHOUT overwrite, which fails when that name already exists (a
# file, a directory or a hard link), so the claim is still exclusive, and a run killed between the open and the
# write leaves no zero-byte promotion.json that a retry on the same evidence dir would refuse (exit 16).
$claimTemp = "$claimPath.claim-" + [guid]::NewGuid().ToString('N')
try {
    $claimBytes = [System.Text.UTF8Encoding]::new($false).GetBytes(($evidence | ConvertTo-Json -Depth 8))
    $claim = [System.IO.File]::Open($claimTemp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    try { $claim.Write($claimBytes, 0, $claimBytes.Length) } finally { $claim.Dispose() }
    [System.IO.File]::Move($claimTemp, $claimPath, $false)
}
catch {
    Remove-Item -LiteralPath $claimTemp -Force -ErrorAction SilentlyContinue
    Write-Host "[promote-codex-pin] REFUSED exit 16 -- evidence write failed: cannot claim '$claimPath' for this run (another promotion's evidence or a link already holds that name): $($_.Exception.Message); no pin written"; exit 16
}
$evidence.evidenceDir = $EvidenceDir

function Get-ExeVersion {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { return $null }
    $r = Invoke-Bounded -Step 'version-check' -Exe $exe -ArgList @('--version') -Cwd $WorkDir -TimeoutSec 30
    if ($r.exit -eq 0 -and $r.out -match '(?m)^codex-cli\s+(\S+)\s*$') { return $Matches[1] }
    return $null
}

# ------------------------------------------------------------------ 1. install
# r3 (r2b pass 3 A2 class): ordinal, never -ceq (a culture compare ignores U+00AD).
if ([string]::Equals((Get-ExeVersion), $Version, [System.StringComparison]::Ordinal)) {
    Add-Step 'install' "SKIPPED: $exe already reports $Version"
} else {
    New-Item -ItemType Directory -Force -Path $prefix | Out-Null
    if (Test-PinBecameDirectory) {
        Add-Step 'install' 'FAILED: -PinFile became a directory'
        Stop-Promotion 2 "creating the install prefix '$prefix' made -PinFile '$PinFile' a directory (the file system reads the pin as an ancestor of -PinRoot under another spelling); no pin written"
    }
    $npm =(Get-Command -Name 'npm.cmd' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($null -eq $npm) { Add-Step 'install' 'FAILED: npm.cmd not found'; Stop-Promotion 10 'npm.cmd not found on PATH' }
    $ir = Invoke-Bounded -Step 'install' -Exe $npm.Source -Cwd $prefix -TimeoutSec $installTimeoutSeconds -ArgList @(
        'install', '--prefix', $prefix, '--no-save', '--no-fund', '--no-audit', '--loglevel=error', "@openai/codex@$Version")
    if ($ir.timedOut -or $ir.exit -ne 0) {
        Add-Step 'install' 'FAILED' $ir
        Stop-Promotion 10 "npm install exited $($ir.exit) (timedOut=$($ir.timedOut))"
    }
    Add-Step 'install' 'OK' $ir
}

# ------------------------------------------------------------------ 2. version
$actual = Get-ExeVersion
if (-not [string]::Equals($actual, $Version, [System.StringComparison]::Ordinal)) {
    Add-Step 'version' "FAILED: $exe reports '$actual'"
    Stop-Promotion 11 "installed exe reports '$actual', expected '$Version'"
}
Add-Step 'version' "OK: codex-cli $actual"

# ------------------------------------------------------------------ 3. read-only sandbox probe
$modes = if ($WindowsSandbox -eq 'auto') { @('elevated', 'unelevated') } else { @($WindowsSandbox) }
$chosen = $null
foreach ($m in $modes) {
    $sr = Invoke-Bounded -Step "sandbox-probe-$m" -Exe $exe -Cwd $WorkDir -TimeoutSec $probeTimeoutSeconds -ArgList @(
        'sandbox', '-c', ('windows.sandbox="{0}"' -f $m), '-P', ':read-only', '-C', $WorkDir, '--', 'git', '--version')
    Test-AuthFailure $sr "sandbox-probe-$m"
    if (-not $sr.timedOut -and $sr.exit -eq 0 -and $sr.out -match '(?m)^git version ') {
        Add-Step "sandbox-probe-$m" 'OK' $sr
        $chosen = $m
        break
    }
    Add-Step "sandbox-probe-$m" 'FAILED' $sr
}
if (-not $chosen) { Stop-Promotion 12 "read-only sandbox probe failed in mode(s): $($modes -join ', ')" }
$evidence.windowsSandbox = $chosen

# ------------------------------------------------------------------ 4. write probe
$probeDir = Join-Path $EvidenceDir 'write-probe'
New-Item -ItemType Directory -Force -Path $probeDir | Out-Null
# `git init <name>` is the write: it creates a directory and needs no shell redirection. A bare
# '>' argument would be read as a redirect by the cmd.exe that runs the codex.cmd shim itself,
# OUTSIDE the sandbox, and fake a "write allowed" result.
$probeName = 'write-probe-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$probeFile = Join-Path $probeDir $probeName
$wr = Invoke-Bounded -Step 'write-probe' -Exe $exe -Cwd $probeDir -TimeoutSec $probeTimeoutSeconds -ArgList @(
    'sandbox', '-c', ('windows.sandbox="{0}"' -f $chosen), '-P', ':read-only', '-C', $probeDir, '--',
    'git', 'init', '-q', $probeName)
Test-AuthFailure $wr 'write-probe'
$written = Test-Path -LiteralPath $probeFile
if ($written -or (-not $wr.timedOut -and $wr.exit -eq 0)) {
    Add-Step 'write-probe' "NOT DENIED (exit $($wr.exit), file written=$written)" $wr
    Stop-Promotion 13 "the $chosen read-only sandbox let a write through (exit $($wr.exit), file written=$written)"
}
# DENIED is positive evidence (PR #339 r2, sol blocker): a non-zero exit with nothing written also
# describes a git that never reached the write -- GIT_CONFIG_COUNT=bogus makes `git init` exit 128
# on "unable to parse command-line config" while `git --version` still passes. So DENIED also needs
# a write-denial signature in the probe's stderr, and a POSITIVE CONTROL: the identical `git init`
# run WITHOUT the sandbox, in the same environment, must exit 0 and create its target.
$controlDir = Join-Path $EvidenceDir 'write-probe-control'
New-Item -ItemType Directory -Force -Path $controlDir | Out-Null
$controlName = 'write-control-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$controlTarget = Join-Path $controlDir $controlName
$git = Get-Command -Name 'git.exe' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
$cr = $null
if ($null -ne $git) {
    $cr = Invoke-Bounded -Step 'write-probe-control' -Exe $git.Source -Cwd $controlDir -TimeoutSec $probeTimeoutSeconds -ArgList @(
        'init', '-q', $controlName)
}
$controlCreated = Test-Path -LiteralPath $controlTarget -PathType Container
$controlOk = $null -ne $cr -and -not $cr.timedOut -and $cr.exit -eq 0 -and $controlCreated
$signature = if ($wr.err -match $WRITE_DENIAL_PATTERN) { $Matches[0] } else { $null }
$control = [ordered]@{
    exe = if ($null -ne $git) { $git.Source } else { $null }; cwd = $controlDir
    argv = if ($null -ne $cr) { $cr.argv } else { $null }; exit = if ($null -ne $cr) { $cr.exit } else { $null }
    timedOut = if ($null -ne $cr) { $cr.timedOut } else { $null }; created = $controlCreated
    stderrTail = if ($null -ne $cr) { Get-Tail $cr.err } else { 'git.exe not found on PATH' }
}
$unproven = @()
if ($wr.timedOut) { $unproven += 'timed-out' }
if (-not $controlOk) { $unproven += 'control-failed' }
if (-not $signature) { $unproven += 'no-denial-signature' }
$writeExtra = @{ denialSignature = $signature; control = $control; unprovenReasons = $unproven }
if ($unproven.Count -gt 0) {
    Add-Step 'write-probe' "UNPROVEN: $($unproven -join ',') (exit $($wr.exit), file written=False)" $wr $writeExtra
    Stop-Promotion 19 "write probe UNPROVEN ($($unproven -join ', ')): the refusal is not proof that the $chosen sandbox enforces read-only"
}
Add-Step 'write-probe' "DENIED (exit $($wr.exit), signature '$signature', control exit 0)" $wr $writeExtra

# ------------------------------------------------------------------ 5. exec probe (spends tokens)
# MODEL-POSTURE-R16-1: the models to prove. Each tier resolves exactly as a lane would resolve it
# (resolve-codex-tier.py), so the pin covers what lanes will actually launch, not only one tier.
$probeModels = [System.Collections.Generic.List[string]]::new()
$probeTiersByModel = [ordered]@{}
$modelsFetchedAt = $null
if ($Model) {
    $probeModels.Add($Model)
    $probeTiersByModel[$Model] = @('(explicit -Model)')
} else {
    $resolver = Join-Path $PSScriptRoot 'resolve-codex-tier.py'
    $py = $null
    foreach ($n in @('python.exe', 'python3.exe', 'py.exe')) {
        $c = Get-Command -Name $n -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($c) { $py = $c.Source; break }
    }
    if (-not $py) { Add-Step 'model' 'FAILED: no python'; Stop-Promotion 18 'no python interpreter to resolve the codex tiers (pass -Model)' }
    $pyArgs = @()
    if ((Split-Path -Leaf $py) -ieq 'py.exe') { $pyArgs += '-3' }
    # `pwsh -File ... -Tiers sol,luna` arrives as ONE string, so each entry is split on commas.
    # r3 (r2b pass 3 A2 class): duplicates are dropped ORDINALLY (Select-Object -Unique compares by culture).
    $tierSeen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
    $tierList = @($Tiers | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Where-Object { $tierSeen.Add($_) })
    if ($tierList.Count -eq 0) { Add-Step 'model' 'FAILED: no tiers'; Stop-Promotion 18 '-Tiers is empty and no -Model was given: nothing to probe' }
    # r2b (r2b pass 2 A2): a tier is the resolver's tier grammar ([a-z0-9]+, as in its SLUG_RE), at most
    # 32 characters, and at most 32 tiers, so the one --tiers argument stays far below the CreateProcess
    # command-line limit and a bad list is a typed exit 18, never a Process.Start throw.
    $badTiers = @($tierList | Where-Object { $_ -cnotmatch '\A[a-z0-9]{1,32}\z' })
    if ($badTiers.Count -gt 0 -or $tierList.Count -gt 32) {
        $shown = if ($badTiers.Count -gt 0) { [string]$badTiers[0] } else { "$($tierList.Count) tiers" }
        if ($shown.Length -gt 40) { $shown = $shown.Substring(0, 40) + '...' }
        Add-Step 'model' "FAILED: bad -Tiers ($shown)"
        Stop-Promotion 18 "-Tiers must be at most 32 names of 1-32 characters [a-z0-9] (first refused: $shown)"
    }
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b (r2 adversary A4, then r2 pass A1-A5): every codex CLI on the
    # machine rewrites the shared cache, so one read per tier could pair a model from one catalogue
    # with the stamp of the next. ONE bounded resolver call (--tiers) reads the catalogue once and
    # resolves every tier from it: no copy beside the evidence or the pin, no live re-read per tier,
    # a -ModelsCache that is a plain drive-rooted path (r10; checked in step 0), and all catalogue I/O under the timeout.
    $resolverArgs = $pyArgs + @($resolver, '--tiers', ($tierList -join ','))
    # r5 pass 2 A5: ONE '--cache=<path>' argument, so a path starting with '-' is never read as an option.
    if ($ModelsCache) { $resolverArgs += @("--cache=$ModelsCache") }
    # The aggregate step is 'resolve-tiers' so it can never share a name with a 'model-<tier>' step.
    try { $mr = Invoke-Bounded -Step 'resolve-tiers' -Exe $py -Cwd $WorkDir -TimeoutSec 30 -ArgList $resolverArgs }
    catch { Add-Step 'resolve-tiers' "FAILED: $($_.Exception.Message)"; Stop-Promotion 18 "the tier resolver could not be started: $($_.Exception.Message)" }
    # The result is read with System.Text.Json: ConvertFrom-Json turns a short enough ISO stamp into a
    # [datetime], and [string] then dropped its zone ('12/04/2026 03:25:08' in a real pin). A success
    # needs a JSON true 'ok' AND exit 0; anything else is a typed exit-18 refusal, never a throw.
    # r2b pass 2 A1: tier rows are matched case-sensitively (an [ordered] map folds 'SOL' into 'sol'),
    # a repeated or unrequested row is refused, each model must be a gpt-<version>-<tier> slug of ITS
    # tier, and the stamp must be non-blank text.
    # r3 (r2b pass 3 A1-A3): the result is read STRICTLY. The root and every tier row must be a JSON object
    # whose member names are known and appear ONCE (a repeated member made the first string and the last ok
    # win), compared ORDINALLY (-ceq/-ccontains compare by culture and ignore U+00AD, so 'so<SHY>l' passed
    # as sol and 'fetched<SHY>At' as fetchedAt). Every value has its JSON type: ok a boolean, tiers an array,
    # tier/resolvedModel/error/cache strings, fetchedAt RFC 3339 text in the resolver's own grammar
    # ($CODEX_FETCHED_AT_PATTERN; 'yesterday' never was a catalogue stamp), clientVersion a string or null.
    $why = $null; $failedTier = $tierList[0]
    $requestedTiers = [System.Collections.Generic.HashSet[string]]::new([string[]]$tierList, [System.StringComparer]::Ordinal)
    $resolvedByTier = [System.Collections.Generic.Dictionary[string, string]]::new([System.StringComparer]::Ordinal)
    # One JSON object -> an ordinal name -> element map. Throws on a non-object, an unknown or a repeated name.
    function Read-StrictObject($Element, [string[]]$Known, [string]$What) {
        if ($Element.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { throw "$What is not a JSON object" }
        $members = [System.Collections.Generic.Dictionary[string, System.Text.Json.JsonElement]]::new([System.StringComparer]::Ordinal)
        foreach ($p in $Element.EnumerateObject()) {
            if ([Array]::IndexOf($Known, $p.Name) -lt 0) { throw "$What has an unknown member '$($p.Name)'" }
            if ($members.ContainsKey($p.Name)) { throw "$What names member '$($p.Name)' twice" }
            $members[$p.Name] = $p.Value
        }
        return , $members
    }
    # A member as text: $null when absent (or JSON null and -AllowNull); throws for any other JSON type.
    function Get-StrictText($Members, [string]$Name, [switch]$AllowNull) {
        if (-not $Members.ContainsKey($Name)) { return $null }
        $value = $Members[$Name]
        if ($value.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { return $value.GetString() }
        if ($AllowNull -and $value.ValueKind -eq [System.Text.Json.JsonValueKind]::Null) { return $null }
        throw "member '$Name' is not a JSON string"
    }
    try {
        $tierDoc = [System.Text.Json.JsonDocument]::Parse([string]$mr.out)
        try {
            $root = Read-StrictObject $tierDoc.RootElement @('ok', 'tier', 'tiers', 'fetchedAt', 'clientVersion', 'error', 'cache') 'the resolver result'
            $okKind = if ($root.ContainsKey('ok')) { $root['ok'].ValueKind } else { [System.Text.Json.JsonValueKind]::Undefined }
            if ($okKind -ne [System.Text.Json.JsonValueKind]::True -and $okKind -ne [System.Text.Json.JsonValueKind]::False) {
                throw 'ok is not a JSON boolean'
            }
            if ($okKind -eq [System.Text.Json.JsonValueKind]::False) {
                $tierText = Get-StrictText $root 'tier' -AllowNull
                if ($null -ne $tierText -and $requestedTiers.Contains($tierText)) { $failedTier = $tierText }
                $errText = Get-StrictText $root 'error' -AllowNull
                $why = if ($errText) { $errText } else { 'resolver answered ok:false with no error' }
            } elseif ($mr.timedOut -or $mr.exit -ne 0) { $why = "resolver answered ok but exited $($mr.exit) (timedOut=$($mr.timedOut))" }
            else {
                # r4 pass A5: 'cache' too -- the resolver emits it only on failure, so on success it is never read or typed.
                foreach ($stray in @('tier', 'error', 'cache')) { if ($root.ContainsKey($stray)) { throw "a success result carries '$stray'" } }
                if (-not $root.ContainsKey('tiers') -or $root['tiers'].ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { throw 'tiers is not a JSON array' }
                $stampText = Get-StrictText $root 'fetchedAt'
                if ($null -eq $stampText -or -not (Test-CodexFetchedAtStamp $stampText)) { throw 'fetchedAt is not an RFC 3339 catalogue stamp' }
                if (-not (Test-CodexFetchedAtFresh $stampText)) { throw 'fetchedAt is more than 7 days old or more than 1 day ahead' }
                [void](Get-StrictText $root 'clientVersion' -AllowNull)
                $modelsFetchedAt = $stampText
                foreach ($entry in $root['tiers'].EnumerateArray()) {
                    $row = Read-StrictObject $entry @('tier', 'resolvedModel') 'a tier row'
                    $t = Get-StrictText $row 'tier'; $m = Get-StrictText $row 'resolvedModel'
                    if ($null -eq $t -or $t -cnotmatch '\A[a-z0-9]{1,32}\z' -or -not $requestedTiers.Contains($t)) { $why = "resolver result names a tier that was not requested ($t)"; break }
                    $failedTier = $t
                    if ($resolvedByTier.ContainsKey($t)) { $why = 'resolver result names this tier twice'; break }
                    if ($null -eq $m -or $m -cnotmatch ('\Agpt-[0-9]+(?:\.[0-9]+)*-' + [regex]::Escape($t) + '\z')) { $why = "resolver result model '$m' is not a gpt-<version>-$t slug"; break }
                    $resolvedByTier[$t] = $m
                }
                if ($null -eq $why) {
                    foreach ($tierName in $tierList) {
                        if (-not $resolvedByTier.ContainsKey($tierName)) { $failedTier = $tierName; $why = 'resolver result names no model for this tier'; break }
                    }
                }
            }
        } finally { $tierDoc.Dispose() }
    } catch { $why = "unreadable resolver result: $($_.Exception.Message)" }
    if ($null -ne $why) {
        Add-Step 'resolve-tiers' "FAILED: tier '$failedTier': $why" $mr
        if ($requestedTiers.Contains([string]$failedTier)) { Add-Step "model-$failedTier" "FAILED: $why" }
        Stop-Promotion 18 "tier '$failedTier' did not resolve: $why"
    }
    Add-Step 'resolve-tiers' ("OK: " + (($tierList | ForEach-Object { '{0}={1}' -f $_, $resolvedByTier[$_] }) -join ', ')) $mr
    foreach ($tierName in $tierList) {
        $resolved = $resolvedByTier[$tierName]
        if (-not $probeTiersByModel.Contains($resolved)) { $probeModels.Add($resolved); $probeTiersByModel[$resolved] = @() }
        $probeTiersByModel[$resolved] += $tierName
        Add-Step "model-$tierName" "OK: $resolved"
    }
}
Add-Step 'model' ("OK: " + (($probeModels | ForEach-Object { '{0} ({1})' -f $_, ($probeTiersByModel[$_] -join '+') }) -join ', '))

# r14 fix iteration 2 (r14 pass 11 A6): the launcher refuses a listing whose stdout or stderr exceeds its 1048576-character cap
# (Invoke-Lane.ps1 $CODEX_MCP_LIST_STREAM_CAP_CHARS), so the promoter applies the same cap: an inventory the launcher cannot read
# proves nothing for a review lane. A test keeps the two numbers equal.
# r17 (sol r15 INV-2): the cap is applied WHILE the streams are read (Invoke-Bounded -StreamCapChars), as the launcher does; the old after-the-fact
# length compare held an endless listing whole until the child exited or the 60 s timeout fired.
$MCP_LIST_STREAM_CAP_CHARS = 1048576
$lr = Invoke-Bounded -Step 'mcp-list' -Exe $exe -Cwd $WorkDir -TimeoutSec 60 -StreamCapChars $MCP_LIST_STREAM_CAP_CHARS -ArgList @('mcp', 'list', '--json', '-c', 'features.plugins=false')
Test-AuthFailure $lr 'mcp-list'
$mcpArgs = @('-c', 'features.plugins=false', '-c', 'features.apps=false')
try {
    if ($lr.capExceeded) { throw "a stream exceeds the $MCP_LIST_STREAM_CAP_CHARS character cap the launcher applies (the CLI was ended when it crossed it)" }
    if ($lr.timedOut -or $lr.exit -ne 0) { throw "exit $($lr.exit)" }
    $listed = ConvertFrom-Json -InputObject $lr.out -NoEnumerate
    # r14 (r13 pass A7): ConvertFrom-Json keeps the LAST of two members with one name, so [{"name":"build_tools","name":"node_repl"}]
    # left build_tools enabled in every exec probe. Re-read strictly (System.Text.Json, duplicates refused): an ambiguous inventory is exit 17.
    # r14 fix iteration 1 (r14 pass A2): walked, never JsonDocumentOptions.AllowDuplicateProperties, which .NET 9 (PowerShell 7.5) lacks.
    $listUnique = $true
    try {
        $listDoc = [System.Text.Json.JsonDocument]::Parse([string]$lr.out)
        try {
            $listWalk = [System.Collections.Generic.Stack[System.Text.Json.JsonElement]]::new(); $listWalk.Push($listDoc.RootElement)
            while ($listUnique -and $listWalk.Count -gt 0) {
                $listEl = $listWalk.Pop()
                if ($listEl.ValueKind -eq [System.Text.Json.JsonValueKind]::Object) {
                    $listSeen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
                    foreach ($listMember in $listEl.EnumerateObject()) { if (-not $listSeen.Add($listMember.Name)) { $listUnique = $false; break }; $listWalk.Push($listMember.Value) }
                } elseif ($listEl.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) { foreach ($listItem in $listEl.EnumerateArray()) { $listWalk.Push($listItem) } }
            }
        } finally { $listDoc.Dispose() }
    } catch { $listUnique = $false }
    if (-not $listUnique) { throw 'the listing names a member twice or is not strict JSON' }
    if ($listed -isnot [array]) { throw 'not a JSON array' }
    foreach ($server in $listed) {
        $np = if ($null -ne $server) { $server.PSObject.Properties['name'] } else { $null }
        # r11 (r10 verdict, sol): the name must BE a JSON string. [string]7, [string]$true and [string]@('node_repl') cast a
        # number, a boolean and a one-element array into names that passed the pattern, so a malformed inventory was accepted.
        $name = if ($null -ne $np -and $np.Value -is [string]) { $np.Value } else { '' }
        # r4: \A...\z, since `$` also matches before a final LF ('node_repl<LF>' passed); -cnotmatch, since a
        # case-insensitive match lets U+212A KELVIN SIGN and U+0130 pass as [A-Za-z] (r4 pass A6).
        if ($name -cnotmatch '\A[A-Za-z0-9_-]+\z') { throw "unusable server name '$name'" }
        $mcpArgs += @('-c', "mcp_servers.$name.enabled=false")
    }
} catch {
    Add-Step 'mcp-list' "FAILED: $($_.Exception.Message)" $lr
    Stop-Promotion 17 "codex mcp list --json unreadable: $($_.Exception.Message)"
}
Add-Step 'mcp-list' 'OK' $lr


# One real exec per model, each in the pinned read-only sandbox with MCP disabled. ALL must be
# EXEC_OK: a pin that proved only some of the lane tiers must not claim the others.
$probeResults = [System.Collections.Generic.List[object]]::new()
foreach ($probeModel in $probeModels) {
    $safeName = $probeModel -replace '[^A-Za-z0-9._-]', '_'
    $stepName = "exec-probe:$probeModel"
    $nonce = 'PINPROBE' + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $lastFile = Join-Path $EvidenceDir "exec-probe.$safeName.last.txt"
    # high, the effort every lane runs at (R16.3): a model proven only at another effort is not proven for a lane.
    $execArgs = @('exec', '-m', $probeModel, '-c', 'model_reasoning_effort="high"', '-s', 'read-only',
        '-c', ('windows.sandbox="{0}"' -f $chosen)) + $mcpArgs + @('-C', $WorkDir, '-o', $lastFile, '--skip-git-repo-check', '-')
    $er = Invoke-Bounded -Step $stepName -Exe $exe -Cwd $WorkDir -TimeoutSec $execTimeoutSeconds -ArgList $execArgs `
        -StdIn ("PIN PROMOTION PROBE. Run exactly one shell command: git --version`nThen reply with exactly this one line and nothing else: $nonce`n")
    try {
        [System.IO.File]::WriteAllText((Join-Path $EvidenceDir "exec-probe.$safeName.stdout.txt"), $er.out, [System.Text.UTF8Encoding]::new($false))
        [System.IO.File]::WriteAllText((Join-Path $EvidenceDir "exec-probe.$safeName.stderr.txt"), $er.err, [System.Text.UTF8Encoding]::new($false))
    } catch { }
    Test-AuthFailure $er $stepName
    $transcript = $er.err + "`n" + $er.out
    $okCount = [regex]::Matches($transcript, $EXEC_OK_PATTERN).Count
    $rejCount = [regex]::Matches($transcript, $EXEC_REJECTED_PATTERN).Count
    # r4 (r2b pass 3 A9): a transcript line proves a shell exec ran, not that the probe finished. A CLI that
    # printed ' succeeded in 1ms:' and then hung to -ExecTimeoutSec (or failed) was EXEC_OK; the probe must
    # also end on its own with exit 0. The ok/rejected counts are still recorded either way.
    $execClass = if ($er.timedOut) { 'EXEC_TIMED_OUT' } elseif ($er.exit -ne 0) { 'EXEC_EXIT_NONZERO' }
                 elseif ($okCount -gt 0 -and $rejCount -gt 0) { 'EXEC_MIXED' }
                 elseif ($okCount -gt 0) { 'EXEC_OK' } elseif ($rejCount -gt 0) { 'EXEC_BLIND' } else { 'UNKNOWN' }
    # r11 (r10 verdict, sol): a transcript with BOTH a successful shell exec and a rejected one ('Failed to create unified exec
    # process') used to be EXEC_OK and published 'EXEC_OK ok=1 rejected=1', which the hosted provenance guard (rejected=0 only)
    # refuses. A pin is proven only by a clean run, so the mixed transcript is refused here, exit 14, and never published.
    $nonceEchoed = (Test-Path -LiteralPath $lastFile) -and ((Get-Content -LiteralPath $lastFile -Raw) -match [regex]::Escape($nonce))
    $execExtra = @{ model = $probeModel; tiers = @($probeTiersByModel[$probeModel]); execClass = $execClass
                    execOkCount = $okCount; execRejectedCount = $rejCount; nonceEchoed = $nonceEchoed }
    if ($execClass -ne 'EXEC_OK') {
        Add-Step $stepName "FAILED: $execClass" $er $execExtra
        Stop-Promotion 14 "exec probe of model '$probeModel' classified $execClass (exit $($er.exit), timedOut=$($er.timedOut), ok=$okCount, rejected=$rejCount); no pin written"
    }
    Add-Step $stepName "EXEC_OK (ok=$okCount rejected=$rejCount nonceEchoed=$nonceEchoed)" $er $execExtra
    $probeResults.Add([pscustomobject]@{ model = $probeModel; okCount = $okCount; rejCount = $rejCount })
}

# ------------------------------------------------------------------ 6. write the pin
$evidencePath = Join-Path $EvidenceDir 'promotion.json'
$execProbeText = (($probeResults | ForEach-Object { "EXEC_OK ok=$($_.okCount) rejected=$($_.rejCount) model=$($_.model)" }) -join '; ')
$pin = [ordered]@{
    schema            = 'mlv-app/codex-pin/v1'
    version           = $Version
    windowsSandbox    = $chosen
    installPrefix     = "<Invoke-Lane -CodexPinRoot, default $PinRoot>\$Version (exe $CODEX_PIN_EXE_RELATIVE); written by Promote-CodexPin.ps1"
    promotedAt        = [DateTime]::UtcNow.ToString('o')
    promotionEvidence = $evidencePath
    # MODEL-POSTURE-R16-1: the slugs exec-probed EXEC_OK on this version. Invoke-Lane runs a pinned
    # read-only lane on the pin only when its resolved model is listed here; any other model runs on
    # the global CLI (pinState PIN_MODEL_UNPROBED). probedTiers records which lane tier each slug was
    # resolved from, modelsFetchedAt the catalogue the tiers were resolved against.
    probedModels      = @($probeModels)
    probedTiers       = $probeTiersByModel
    modelsFetchedAt   = $modelsFetchedAt
    gate              = [ordered]@{
        sandboxProbe = "codex sandbox -P :read-only -- git --version rc 0 ($chosen)"
        writeProbe   = "DENIED (exit $($wr.exit), stderr '$signature'; unsandboxed control git init exit 0)"
        execProbe    = $execProbeText
    }
}
# r5 pass 2 A8 sibling: the staged pin too is an unpredictable name created with CreateNew, never written through.
$tmp = "$PinFile.tmp-" + [guid]::NewGuid().ToString('N')
try {
    $pinStream = [System.IO.File]::Open($tmp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    try {
        $pinBytes = [System.Text.UTF8Encoding]::new($false).GetBytes((($pin | ConvertTo-Json -Depth 4) + "`n"))
        $pinStream.Write($pinBytes, 0, $pinBytes.Length)
    } finally { $pinStream.Dispose() }
} catch {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "pin write failed: $($_.Exception.Message)"
}
# r4 (r2b pass 3 A8): the evidence the pin names (promotionEvidence) is written BEFORE the pin is published.
# A failed write used to print a line and still exit 0 with a pin pointing at nothing; now it is exit 16
# and no pin is written. A failed move afterwards rewrites the evidence as REFUSED (exit 16).
# r5 (r4 pass A3, :604): that pre-publication write said PROMOTED / exitCode 0 before the move, so a failed move
# whose REFUSED rewrite also failed (a reader held promotion.json) left durable PROMOTED evidence beside exit 16,
# and a reader could see the success before it happened. It now says PUBLISHING with no exit code; only after
# the move is the evidence PROMOTED / 0, and a failed final rewrite is exit 16 naming the published pin.
$promotedText = "PROMOTED codex $Version ($chosen sandbox, models: $(@($probeModels) -join ', ')) -> $PinFile"
$evidence.result = "PUBLISHING codex $Version ($chosen sandbox, models: $(@($probeModels) -join ', ')) -> $PinFile"; $evidence.exitCode = $null
if (-not (Write-Evidence)) {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "evidence write failed ($evidencePath); no pin written"
}
try {
    # r11 (adversary A1): File.Move with overwrite replaces a FILE by name; unlike Move-Item it never moves into a directory that
    # happens to be named $PinFile (it throws), so exit 0 can only mean the file named by -PinFile was published.
    [System.IO.File]::Move($tmp, $PinFile, $true)
} catch {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
    Stop-Promotion 16 "pin write failed: $($_.Exception.Message)"
}
# r13 (r12 pass A4): exit 0 means -PinFile HOLDS the published pin, so that is read back rather than assumed. Every check on the pin's
# location ran before the probes; a link on its path retargeted after them (alias -> the evidence dir) sent the staged pin, the
# publication and the evidence writes to ONE file, and the last evidence write replaced the pin. Read back after the move and again
# after the final evidence write; a mismatch is exit 16.
# r17 (sol r15 INV-3): the readback answers one of three things, never a bare boolean: MATCH, MISMATCH (the file holds other bytes, or the path leads
# elsewhere) or UNREADABLE (the read itself failed, with the error). A sharing violation after a successful publication was reported as a retargeted
# link while the new pin stayed published; the refusal now names the read failure and the publication state.
# r18 (adversary pass 17 A1): with -Hold the pin is opened for reading FIRST and stays open (readers only: no write, delete or replace), so the bytes the
# last readback verifies are still the pin when the PROMOTED receipt is written. Another promotion's publication in that window fails there, exit 16.
$script:pinHold = $null
function Get-PinReadback([switch]$Hold) {
    try {
        if ($Hold) { $script:pinHold = [System.IO.File]::Open($PinFile, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::Read) }
        $published = [System.IO.File]::ReadAllBytes($PinFile)
    } catch {
        # r17 (adversary A3): a file that is no longer there (moved or removed by another process after the publication) is told apart from one that
        # exists and cannot be read; the .NET call's exception arrives wrapped, so the inner one is judged.
        $readError = $_.Exception; if ($null -ne $readError.InnerException) { $readError = $readError.InnerException }
        $gone = $readError -is [System.IO.FileNotFoundException] -or $readError -is [System.IO.DirectoryNotFoundException]
        return [pscustomobject]@{ State = $(if ($gone) { 'ABSENT' } else { 'UNREADABLE' }); Error = $_.Exception.Message }
    }
    if ([System.Linq.Enumerable]::SequenceEqual([byte[]]$published, [byte[]]$pinBytes)) { return [pscustomobject]@{ State = 'MATCH'; Error = $null } }
    return [pscustomobject]@{ State = 'MISMATCH'; Error = $null }
}
$pinRedirected = "-PinFile '$PinFile' does not hold the published pin (the file holds other bytes, or its path now leads into -EvidenceDir or elsewhere: a link on it was retargeted, or another writer replaced the pin, during the run)"
function Assert-PinPublished([string]$Stage, [switch]$Hold) {
    $readback = Get-PinReadback -Hold:$Hold
    if ($readback.State -eq 'MATCH') { return }
    if ($readback.State -eq 'ABSENT') {
        Stop-Promotion 16 "reading -PinFile '$PinFile' back $Stage failed: $($readback.Error); publication state: the File.Move of the new pin SUCCEEDED, but -PinFile no longer holds a file (it was moved or removed after the publication): the pin is NOT at that path now"
    }
    if ($readback.State -eq 'UNREADABLE') {
        Stop-Promotion 16 "reading -PinFile '$PinFile' back $Stage failed: $($readback.Error); publication state: the File.Move of the new pin SUCCEEDED (the pin WAS published at '$PinFile' at that moment) but its bytes were NOT verified, and the file may have changed since"
    }
    Stop-Promotion 16 "$pinRedirected $Stage"
}
Assert-PinPublished 'after the publication'
# r14 (r13 pass A1): a readback proves the bytes, not WHERE they are. A link on the pin's path retargeted into the evidence dir after the
# marker check (alias -> evidence, leaf codex-pin.json) published the pin INSIDE it, both readbacks matched and the run exited 0. The
# physical containment check (the same marker, seen from the pin's directory, its link-resolved path and the operating system's final
# path, and every ancestor of each) is asked again after the publication and after the final evidence write. Inside, or unprovable: exit 16.
# r17 (sol r15 INV-3 sibling, fable r15 hardening 4): the answer is INSIDE, OUTSIDE or UNPROVABLE (the guard could not be written, or a path could not be
# resolved; with the error). A doubt was reported as 'now inside -EvidenceDir' while the pin was published and correct. Both INSIDE and UNPROVABLE
# still refuse (exit 16), each with its own wording and the publication state.
function Get-PinInsideEvidenceNow {
    $nowGuard = Join-Path $EvidenceDir ('.pin-guard-' + [guid]::NewGuid().ToString('N'))
    try { [System.IO.File]::WriteAllText($nowGuard, '') } catch { return [pscustomobject]@{ State = 'UNPROVABLE'; Error = $_.Exception.Message } }
    try {
        $nowLeaf = [System.IO.Path]::GetFileName($nowGuard)
        $pinDir = [System.IO.Path]::GetDirectoryName($PinFile)
        foreach ($nowStart in @($pinDir, (Get-PhysicalPath $pinDir), (Get-FinalDirectoryPath $pinDir))) {
            $nowProbe = $nowStart
            while ($nowProbe) {
                if (Test-Path -LiteralPath (Join-Path $nowProbe $nowLeaf)) { return [pscustomobject]@{ State = 'INSIDE'; Error = $null } }
                $nowParent = [System.IO.Path]::GetDirectoryName($nowProbe)
                if ($nowParent -eq $nowProbe) { break }
                $nowProbe = $nowParent
            }
        }
        return [pscustomobject]@{ State = 'OUTSIDE'; Error = $null }
    } catch { return [pscustomobject]@{ State = 'UNPROVABLE'; Error = $_.Exception.Message } }
    finally { Remove-Item -LiteralPath $nowGuard -Force -ErrorAction SilentlyContinue }
}
function Assert-PinOutsideEvidence([string]$Stage) {
    $inside = Get-PinInsideEvidenceNow
    if ($inside.State -eq 'OUTSIDE') { return }
    if ($inside.State -eq 'UNPROVABLE') {
        Stop-Promotion 16 "whether the published pin's directory is inside -EvidenceDir '$EvidenceDir' could not be proved ${Stage}: $($inside.Error); publication state: the File.Move of the new pin SUCCEEDED (the pin WAS published at '$PinFile' at that moment)"
    }
    Stop-Promotion 16 "$pinRedirected; the published pin's directory is now inside -EvidenceDir '$EvidenceDir' $Stage"
}
Assert-PinOutsideEvidence 'after the publication'
# r17 (adversary A4): the durable receipt says PROMOTED / exit 0 only AFTER the last readback and containment re-check have passed. It used to be
# written first, so a later refusal whose rewrite failed (a reader holding promotion.json) left PROMOTED / 0 beside exit 16. Until then it says
# PUBLISHED with no exit code.
# r18 (adversary pass 16 A2): the PROMOTED write is the LAST durable act, and nothing after it can refuse. r17 read the pin back once more after it, so
# that refusal, with a reader holding promotion.json, left PROMOTED / 0 beside exit 16. If the write itself fails, the receipt still says PUBLISHED.
$publishedPending = "PUBLISHED codex $Version ($chosen sandbox, models: $(@($probeModels) -join ', ')) -> $PinFile (final checks pending)"
$evidence.result = $publishedPending; $evidence.exitCode = $null
if (-not (Write-Evidence)) {
    # r20 (adversary pass 19 A3): the pin is not held yet, so another promotion may have replaced it since the readback above. Read it again before saying so.
    $pinNow = if ((Get-PinReadback).State -ceq 'MATCH') { "the pin IS published at $PinFile" } else { "this run's pin WAS published at $PinFile, but reading that path again does not confirm it is still there" }
    Write-Host "[promote-codex-pin] REFUSED exit 16 -- final evidence write failed ($evidencePath still says PUBLISHING); $pinNow"
    exit 16
}
try {
    Assert-PinPublished 'after the final evidence write' -Hold
    Assert-PinOutsideEvidence 'after the final evidence write'
    $evidence.result = $promotedText; $evidence.exitCode = 0
    if (-not (Write-Evidence)) {
        Write-Host "[promote-codex-pin] REFUSED exit 16 -- final evidence write failed ($evidencePath still says PUBLISHED, final checks pending); the pin IS published at $PinFile"
        exit 16
    }
} finally { if ($null -ne $script:pinHold) { $script:pinHold.Dispose() } }
Write-Host "[promote-codex-pin] PROMOTED codex $Version ($chosen sandbox); models $(@($probeModels) -join ', '); pin $PinFile; evidence $evidencePath"
exit 0
