"""BACHELOR-LEASE-MONOTONIC-CLOCK-1: the venue agent's intervals and deadlines read a monotonic clock.

tools/profiling/bachelor/ultra-magnus-agent.ps1 measured lease, wait and deadline intervals with local-time Get-Date. Across a DST
fall-back (local time steps back one hour) or any wall-clock step, such an interval is wrong by the step: a wait ends early or runs an
hour long, and a parked lease looks idle or fresh when it is not. The fix reuses the agent's own Stopwatch helpers (the
VENUE-NIGHTLY-MONOTONIC-DEADLINE-1 / #842 pattern: elapsed time on a Stopwatch; a stored wall instant is read against the wall clock as
what is left, and the deadline only ever moves earlier).

r2 (adversary pass 1 on b0a3bed4, A1-A4, A6, A9): every interval is compared in INTEGER Stopwatch ticks (Get-AgentMonotonicTicks) against
[long][Math]::Ceiling(<sec> * frequency), with the frequency read before the start tick and both helpers called through the function drive
(& ${function:...}), the Complete-HeavySlotCli pattern of #1137. A difference of two absolute doubles read 29.999999999996 s at the 30 s
tick (A1), and a bare-name call let a caller-scope alias freeze the clock (A3). The adopted child's deadline is the minimum of the
monotonic and the stored-instant remainders at every poll (A2); the elapsed origins are read right after the start (A4); a re-try is
scheduled from a fresh reading after a slow failed start (A6); and the static guard censuses every non-stamp Get-Date (A9).

The behavioural rows lift the agent's REAL functions from its AST into a pwsh process whose Get-Date is shadowed by a function that
returns local time shifted by WallStepSec (a function outranks a cmdlet in command lookup), and, for the tick rows, whose clock helpers are
a virtual clock. MLV_MONO_AGENT points the rows at another agent copy (the RED runs use fork/master's and b0a3bed4's).
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from fractions import Fraction
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
AGENT = Path(os.environ.get("MLV_MONO_AGENT") or (REPO / "tools" / "profiling" / "bachelor" / "ultra-magnus-agent.ps1"))
PWSH = shutil.which("pwsh")

PRELUDE = r"""
$ErrorActionPreference = 'Stop'
$tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:MLV_MONO_AGENT, [ref]$tokens, [ref]$errs)
if ($errs.Count -ne 0) { throw "agent does not parse: $($errs.Count) errors" }
$optional = @('Get-QuietLeasePendingSec', 'Get-QuietLeasePendingTicks', 'Get-AgentMonotonicTicks', 'Get-AgentMonotonicFrequency',
    'Get-AgentUtcNowTicks', 'Get-JobExitTicks', 'ConvertTo-ProcessIdentity', 'Get-LiveProcessKeys', 'Open-ProcessForStop', 'Stop-IdentifiedProcess')   # r9: optional, so its rows run RED on af270733
foreach ($n in @(__NAMES__)) {
    $f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq $n }, $true)
    # r6: MLV_SWAP_CLOCK reads an inlined Stopwatch tick (Move-FileChecked's) through the virtual clock too; nothing else of the text changes
    if ($null -ne $f) { $text = $f.Extent.Text; if ($env:MLV_SWAP_CLOCK) { $text = $text.Replace('[long][System.Diagnostics.Stopwatch]::GetTimestamp()', '(Get-AgentMonotonicTicks)') }; . ([scriptblock]::Create($text)) } elseif ($n -notin $optional) { throw "agent defines $n" }
}
# The wall-clock step: every bare Get-Date the lifted code makes is local time shifted by this many seconds.
$script:WallStepSec = 0.0
function Get-Date { [DateTime]::Now.AddSeconds($script:WallStepSec) }
function Add-AgentLogLine { param([string]$Message) }
"""

# A virtual monotonic clock: the three helpers read $script:VT ticks at $script:VF ticks per second (the #1137 sweep seam).
VCLOCK = r"""
$script:VT = [long]0; $script:VF = [long]10000000
function Get-AgentMonotonicTicks { return [long]$script:VT }
function Get-AgentMonotonicFrequency { return [long]$script:VF }
function Get-AgentMonotonicSec { return $script:VT / [double]$script:VF }
"""

CLOCK_NAMES = ["Get-AgentMonotonicSec", "Get-AgentMonotonicTicks", "Get-AgentMonotonicFrequency"]

# Boundary inputs for the tick sweeps: start ticks that make a difference of two doubles round below the bound (A1's 327679999997 at
# 10 MHz), large ones, and frequencies from 1 kHz to 1 GHz (3.579545 MHz is the ACPI PM timer's).
SWEEP_T0 = [327679999997, 2 * 10**15, 12345678901234, 999999999999937, 2**52 + 7]
SWEEP_F = [10_000_000, 1_000_000_000, 3_579_545, 1000]
SWEEP_S = [1, 7, 30, 60]


def sweep_cases() -> list[dict]:
    return [{"t0": t0, "f": f, "s": s, "d": s * f + off} for t0 in SWEEP_T0 for f in SWEEP_F for s in SWEEP_S for off in (-1, 0, 1)]


def run_ps(names: list[str], body: str, timeout: int = 120, env_extra: dict[str, str] | None = None) -> dict:
    script = PRELUDE.replace("__NAMES__", ", ".join(f"'{n}'" for n in names)) + body
    env = dict(os.environ, MLV_MONO_AGENT=str(AGENT), **(env_extra or {}))
    with tempfile.TemporaryDirectory() as d:
        ps1 = Path(d) / "case.ps1"
        ps1.write_text(script, encoding="utf-8-sig")
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(ps1)], capture_output=True, text=True, timeout=timeout,
                           env=dict(env, MLV_CASE_DIR=d))
    if p.returncode != 0:
        raise AssertionError(f"pwsh exit {p.returncode}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    lines = [l for l in p.stdout.splitlines() if l.strip().startswith("{")]
    if not lines:
        raise AssertionError(f"no JSON from pwsh\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    return json.loads(lines[-1])


def side_by_side(call, rows: list[tuple]) -> list[dict]:
    """The independent rows of one test, each its own pwsh, three at a time (they mostly wait on real time); results in row order."""
    with ThreadPoolExecutor(max_workers=3) as pool:
        return list(pool.map(lambda row: call(*row), rows))


@unittest.skipUnless(PWSH and sys.platform == "win32", "needs Windows pwsh")
class WallStepBehaviourTests(unittest.TestCase):
    # ---------------------------------------------------------------- a parked batch lease's idle bound (Update-LeaseBatchHold)
    BATCH = r"""
function Get-LeaseBatchAdmission { param($Batch, [bool]$Reused) 'adm' }
function Get-QuietLeaseRemainingSec { param($Lease) 9999 }
function Get-QuietLeaseRenewOkGapSec { param($Lease) 0 }
function Invoke-QuietLeaseRenewTick { }
function Update-QuietLeaseRequest { param($Lease) [pscustomobject]@{ state = 'active'; why = 'stub' } }
$script:Closed = [System.Collections.Generic.List[string]]::new()
function Close-LeaseBatch { param([string]$Reason, [string]$Why = '') $script:Closed.Add($Reason); $script:LeaseBatch = $null }
$LeaseBatchIdleSec = [int]$env:IDLE_SEC; $LeaseBatchMinRemainingSec = 0; $script:LeaseRenewStaleSec = 120
$script:QuietLease = $null; $script:LeaseBatch = $null
if ($env:ALIAS_STATIC) {
    # r2 (pass 1 A3): the CALLING scope aliases every clock helper to a static clock; an alias outranks a function in command lookup.
    function Get-FixedTestTime { 0.0 }; function Get-FixedTestTicks { [long]0 }; function Get-FixedTestFreq { [long]1 }
    Set-Alias -Name Get-AgentMonotonicSec -Value Get-FixedTestTime
    Set-Alias -Name Get-AgentMonotonicTicks -Value Get-FixedTestTicks
    Set-Alias -Name Get-AgentMonotonicFrequency -Value Get-FixedTestFreq
}
$lease = [pscustomobject]@{ id = 'L1'; activeAt = (Get-Date); active = [pscustomobject]@{ held = 'h'; until = 0 } }
$null = Open-LeaseBatch -Token 't' -Lease $lease -JobId 'j'
$script:WallStepSec = [double]$env:STEP_SEC
Start-Sleep -Milliseconds ([int]$env:SLEEP_MS)
Update-LeaseBatchHold
[Console]::Out.WriteLine((@{ closed = @($script:Closed) } | ConvertTo-Json -Compress))
"""
    BATCH_NAMES = CLOCK_NAMES + ["Open-LeaseBatch", "Update-LeaseBatchHold"]

    def test_a_forward_step_never_releases_a_parked_lease_as_idle_early(self) -> None:
        # +1 h right after the park, 60 s idle bound, checked at once: the lease has been idle for ~0 s. A local-time idle read 3600 s and released it.
        r = run_ps(self.BATCH_NAMES, self.BATCH, env_extra={"IDLE_SEC": "60", "STEP_SEC": "3600", "SLEEP_MS": "0"})
        self.assertEqual(r["closed"], [], "a +1 h wall step released a lease idle for 0 s")

    def test_a_dst_fall_back_never_keeps_an_idle_parked_lease_an_hour_past_its_bound(self) -> None:
        # -1 h (a DST fall-back) after the park, 1 s idle bound, checked 1.5 s later: it is past the bound. A local-time idle read -3598.5 s and kept it.
        r = run_ps(self.BATCH_NAMES, self.BATCH, env_extra={"IDLE_SEC": "1", "STEP_SEC": "-3600", "SLEEP_MS": "1500"})
        self.assertEqual(r["closed"], ["idle"], "a -1 h wall step kept a lease idle past its bound")

    def test_r2_a3_a_caller_alias_never_freezes_the_idle_clock(self) -> None:
        # r2 (pass 1 A3's input): the caller aliases Get-AgentMonotonicSec to Get-FixedTestTime (0.0) and the tick helpers to a static clock.
        # 1 s idle bound, checked 1.5 s later: the lease is idle past its bound. A bare-name read took the alias, read 0 s idle and kept it.
        r = run_ps(self.BATCH_NAMES, self.BATCH, env_extra={"IDLE_SEC": "1", "STEP_SEC": "0", "SLEEP_MS": "1500", "ALIAS_STATIC": "1"})
        self.assertEqual(r["closed"], ["idle"], "a caller-scope alias of the clock helpers froze the batch idle clock")

    # ---------------------------------------------------------------- a lease request's pending age (Update-QuietLeaseRequest; the abandonment bound reads the same helper)
    PENDING = r"""
$lease = [pscustomobject]@{ proc = [pscustomobject]@{ HasExited = $false }; outEof = $true; active = $null; requested = (Get-Date); requestedMono = (Get-AgentMonotonicSec); requestedTicks = [long][System.Diagnostics.Stopwatch]::GetTimestamp() }
$script:WallStepSec = [double]$env:STEP_SEC
$u = Update-QuietLeaseRequest -Lease $lease
$pend = if (Get-Command Get-QuietLeasePendingSec -ErrorAction SilentlyContinue) { Get-QuietLeasePendingSec -Lease $lease } else { $null }
[Console]::Out.WriteLine((@{ state = $u.state; why = $u.why; pendingSec = $pend } | ConvertTo-Json -Compress))
"""
    PENDING_NAMES = CLOCK_NAMES + ["Update-QuietLeaseRequest", "Get-QuietLeasePendingSec", "Get-QuietLeasePendingTicks"]

    def test_a_wall_step_never_moves_a_pending_lease_requests_age(self) -> None:
        # The request has been pending ~0 s. A local-time age read +3600 s (abandoned at once, the slot request dropped) or -3600 s (an hour more pending).
        for step in ("3600", "-3600"):
            with self.subTest(step=step):
                r = run_ps(self.PENDING_NAMES, self.PENDING, env_extra={"STEP_SEC": step})
                self.assertEqual(r["state"], "pending")
                self.assertEqual(r["why"], "pending 0s", f"a {step} s wall step moved the pending age")
                self.assertIsNotNone(r["pendingSec"], "the agent defines Get-QuietLeasePendingSec (the one pending-age reading)")
                self.assertLess(abs(r["pendingSec"]), 5.0)

    # ---------------------------------------------------------------- r2 (pass 1 A4): the pending age's origin is read right after Process.Start
    START = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:MLV_CASE_DIR; $HeavySlotFeed = $env:MLV_CASE_DIR
$slotHolders = $env:MLV_CASE_DIR; $script:QuietLeaseLabel = 'mono-test'; $script:AgentProcessStartUtc = 'x'; $LeasePendingMaxSec = 1
function Resolve-HeavySlotPython { return $HeavySlotPython }
function Write-JsonFileAtomic { param($Path, $InputObject) [pscustomobject]@{ ok = $true } }
# the synchronous identity lookup stalls for IDENTITY_MS (A4's input: 20 s; 2 s here)
function Get-ProcessIdentity { param([int]$ProcessId) [Threading.Thread]::Sleep([int]$env:IDENTITY_MS); [pscustomobject]@{ exists = $true } }
function Stop-ProcessAfterStartFailure { param($Process) try { $Process.Kill($true) } catch { }; 'stopped' }
$l = Start-QuietLeaseRequest -JobId 'j-pend' -Minutes 1 -AdmitTimeoutSec 1
$pend = Get-QuietLeasePendingSec -Lease $l
try { $l.proc.Kill($true) } catch { }
[Console]::Out.WriteLine((@{ ok = [bool]$l.ok; pendingSec = $pend } | ConvertTo-Json -Compress))
"""
    START_NAMES = CLOCK_NAMES + ["Start-QuietLeaseRequest", "Get-QuietLeasePendingSec", "Get-QuietLeasePendingTicks"]

    def test_r2_a4_a_slow_identity_lookup_counts_toward_the_pending_age(self) -> None:
        # The wrapper started, then the identity lookup took 2 s. Its pending age is at least those 2 s: the origin was read before the lookup.
        # b0a3bed4 read it after the lookup (pending ~0 s), so a wrapper got the lookup's time on top of its admit bound.
        with tempfile.TemporaryDirectory() as d:
            fake = Path(d) / "fake_lease.py"
            fake.write_text("import time\ntime.sleep(30)\n", encoding="utf-8")
            r = run_ps(self.START_NAMES, self.START, timeout=90, env_extra={"FAKE_PY": sys.executable, "FAKE_SCRIPT": str(fake), "IDENTITY_MS": "2000"})
        self.assertTrue(r["ok"], r)
        self.assertGreaterEqual(r["pendingSec"], 1.9, f"the identity lookup's 2 s were not counted as pending time: {r}")

    # ---------------------------------------------------------------- the heavy-slot status probe's 30 s bound (Invoke-HeavySlotStatus)
    STATUS = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:FAKE_DIR; $HeavySlotFeed = $env:FAKE_DIR
# the step lands during the wait: at the first heartbeat (after the first 5 s slice)
function Write-AgentHeartbeat { param([string]$Activity = '') $script:WallStepSec = [double]$env:STEP_SEC }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-HeavySlotStatus
[Console]::Out.WriteLine((@{ ok = [bool]$r.ok; error = $r.error; lines = @($r.lines); elapsedSec = $sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""
    STATUS_NAMES = CLOCK_NAMES + ["Resolve-HeavySlotPython", "Invoke-HeavySlotStatus"]

    def run_status(self, sleep_sec: int, step: str) -> dict:
        with tempfile.TemporaryDirectory() as d:
            fake = Path(d) / "fake_heavy_slot.py"
            fake.write_text(f"import time\ntime.sleep({sleep_sec})\nprint('slot 1: free')\n", encoding="utf-8")
            return run_ps(self.STATUS_NAMES, self.STATUS, timeout=150,
                          env_extra={"FAKE_PY": sys.executable, "FAKE_SCRIPT": str(fake), "FAKE_DIR": d, "STEP_SEC": step})

    def test_a_forward_step_never_kills_a_healthy_status_call_early(self) -> None:
        # +2 h at the first heartbeat; the call answers after 7 s, inside its 30 s bound. A local-time deadline read it 2 h late and killed it at 5 s.
        r = self.run_status(7, "7200")
        self.assertTrue(r["ok"], f"a +2 h wall step killed a 7 s status call: {r}")
        self.assertEqual(r["lines"], ["slot 1: free"])

    def test_a_dst_fall_back_never_lets_a_stuck_status_call_run_past_30_s(self) -> None:
        # -1 h at the first heartbeat; the call would answer after 45 s. It is killed at its 30 s bound (within one 5 s slice). A local-time
        # deadline moved an hour later and waited the whole 45 s for an answer past the bound.
        r = self.run_status(45, "-3600")
        self.assertFalse(r["ok"], f"a -1 h wall step let the status call run past 30 s: {r}")
        self.assertEqual(r["error"], "status timed out after 30 s")
        self.assertLess(r["elapsedSec"], 40.0)

    # ---------------------------------------------------------------- r3 pass 3 A1: an answer first seen at or after the 30 s bound
    STATUS_LATE = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:FAKE_DIR; $HeavySlotFeed = $env:FAKE_DIR
function Write-AgentHeartbeat { param([string]$Activity = '') }
# a virtual clock: the start tick reads 0, every later reading LATE_TICKS (the exit is first seen there)
$script:TickReads = 0
function Get-AgentMonotonicFrequency { return [long]$env:FREQ }
function Get-AgentMonotonicTicks { $script:TickReads++; if ($script:TickReads -eq 1) { return [long]0 }; return [long]$env:LATE_TICKS }
$r = Invoke-HeavySlotStatus
[Console]::Out.WriteLine((@{ ok = [bool]$r.ok; error = $r.error; lines = @($r.lines) } | ConvertTo-Json -Compress))
"""

    def test_r3_pass3_a1_a_status_answer_first_seen_at_its_bound_is_a_timeout(self) -> None:
        # A1's input, as a sweep at the bound: the probe answers "slot 1: free" at once (inside the first 5 s slice) and the first reading
        # after the exit is 30 s - 1 tick, 30 s or 30 s + 1 tick (two frequencies). Below the bound the answer stands; at or past it it is a
        # timeout (unknown occupancy). f2c9bde4 never read the clock after the exit and took every one as an answer.
        with tempfile.TemporaryDirectory() as d:
            fake = Path(d) / "fake_heavy_slot.py"
            fake.write_text("print('slot 1: free')\n", encoding="utf-8")
            got = []
            for freq in (10_000_000, 3_579_545):
                for off in (-1, 0, 1):
                    r = run_ps(["Resolve-HeavySlotPython", "Invoke-HeavySlotStatus"], self.STATUS_LATE, timeout=90,
                               env_extra={"FAKE_PY": sys.executable, "FAKE_SCRIPT": str(fake), "FAKE_DIR": d, "FREQ": str(freq), "LATE_TICKS": str(30 * freq + off)})
                    got.append(((freq, off), r["ok"], r["error"]))
        want = [((f, o), o < 0, None if o < 0 else "status timed out after 30 s") for f in (10_000_000, 3_579_545) for o in (-1, 0, 1)]
        self.assertEqual(got, want)

    # ---------------------------------------------------------------- an adopted child's deadline (Invoke-AdoptStartedJob)
    ADOPT = r"""
$PollSeconds = 0; $StageExemptMaxSec = 7200
$script:Calls = [System.Collections.Generic.List[string]]::new()
$script:Looks = 0; $script:Seq = @($env:SEQ -split ',' | ForEach-Object { $_ -eq '1' })
if ($env:INIT_STEP) { $script:WallStepSec = [double]$env:INIT_STEP }
if ($env:PAUSE_AT_DATE_CALL) {
    # r2 pass 2 A1's input: the agent is paused for PAUSE_MS inside its Nth wall read (a real stall: the read returns the time AFTER the pause).
    $script:DateCalls = 0
    function Get-Date { $script:DateCalls++; if ($script:DateCalls -eq [int]$env:PAUSE_AT_DATE_CALL) { [Threading.Thread]::Sleep([int]$env:PAUSE_MS) }; [DateTime]::Now.AddSeconds($script:WallStepSec) }
}
if ($env:SUSPEND_MS) {
    # r2 (pass 1 A2's input): the agent is suspended for SUSPEND_MS right before its FIRST monotonic reading (a real stall, so the wall moves too).
    $script:Suspended = $false
    function Get-AgentMonotonicSec { if (-not $script:Suspended) { $script:Suspended = $true; [Threading.Thread]::Sleep([int]$env:SUSPEND_MS) }; [System.Diagnostics.Stopwatch]::GetTimestamp() / [double][System.Diagnostics.Stopwatch]::Frequency }
    function Get-AgentMonotonicTicks { if (-not $script:Suspended) { $script:Suspended = $true; [Threading.Thread]::Sleep([int]$env:SUSPEND_MS) }; [long][System.Diagnostics.Stopwatch]::GetTimestamp() }
}
$script:Sw = [Diagnostics.Stopwatch]::StartNew()
function Set-AgentKeepAwake { param([bool]$Enable) return $true }
function Write-AgentHeartbeat { param($Activity) }
function Start-Sleep { param([int]$Milliseconds, [int]$Seconds) [Threading.Thread]::Sleep([Math]::Min(100, $Milliseconds)) }
function Test-ProcessIdentityMatch {
    param([int]$ProcessId, [string]$ExpectedStartUtc, $ExpectedStartEpochMs, [string]$ExpectedImagePath)
    # the step lands after the first look, while the agent waits on the child
    if ($script:Looks -eq 0) { $script:WallStepSec = [double]$env:STEP_SEC }
    if ($script:Sw.Elapsed.TotalSeconds -gt 8) { throw 'SENTINEL: still waiting on the child 8 s in' }
    $m = if ($script:Looks -lt $script:Seq.Count) { $script:Seq[$script:Looks] } else { $true }
    $script:Looks++
    return [pscustomobject]@{ matches = $m; identity = $null; reason = 'stub' }
}
function Stop-ProcessTree { param([int]$RootProcessId, [string]$RootStartUtc, $RootStartEpochMs, [string]$RootImagePath) $script:Calls.Add('kill'); $script:KilledAt = $script:Sw.Elapsed.TotalSeconds; return @($RootProcessId) }
function Get-RecoveredAdmission { param($Admission) return $null }
function Publish-JobResult { param([string]$JobId, $Result) $script:Published = $Result; return 'r.json' }
function Move-JobArtifacts { param($JobId, $JobPath, $DestinationDirectory) }
function Complete-StartedMarker { param($MarkerPath, $Status, $ResultPath) }
$fx = $env:FAKE_DIR
# r3 (pass 3 A4, A5): the child is AGE_SEC old at recovery; the marker carries the launching agent's tick anchor (the QPC every process of
# the boot reads) unless ANCHOR=0, a marker written by an agent that predates the anchor.
$ageSec = if ($env:AGE_SEC) { [double]$env:AGE_SEC } else { 0.0 }
$marker = [pscustomobject]@{ jobId = 'j-adopt'; childPid = 4242; childStartUtc = $null; childStartEpochMs = 1; childImagePath = 'C:\pwsh.exe'
    startedUtc = $(if ($env:STARTED_UTC) { $env:STARTED_UTC } else { [DateTime]::UtcNow.AddSeconds(-$ageSec).ToString('o') }); timeoutSec = [int]$env:TIMEOUT_SEC; admission = $null; errFile = (Join-Path $fx 'adopt.err'); outFile = (Join-Path $fx 'adopt.out'); sourceInboxPath = '' }
if ($env:ANCHOR -ne '0') {
    $anchorFreq = if ($env:BAD_FREQ) { [long][System.Diagnostics.Stopwatch]::Frequency + 1 } else { [long][System.Diagnostics.Stopwatch]::Frequency }
    $marker | Add-Member -NotePropertyName monoFrequency -NotePropertyValue $anchorFreq
    $marker | Add-Member -NotePropertyName startMonoTicks -NotePropertyValue ([long][System.Diagnostics.Stopwatch]::GetTimestamp() - [long]($ageSec * [System.Diagnostics.Stopwatch]::Frequency))
}
if ($env:BAD_TICKS) {
    # r4b (pass 5 A4's input): a malformed anchor value that a [long] cast reads as tick zero ('' and $false), a zero tick, or a digit string
    $badTick = switch ($env:BAD_TICKS) { 'empty' { '' } 'false' { $false } 'digits0' { '0' } 'zero' { [long]0 } 'text' { [string][System.Diagnostics.Stopwatch]::GetTimestamp() }
        'array' { , [object[]]@([long][System.Diagnostics.Stopwatch]::GetTimestamp()) } 'future' { [long][System.Diagnostics.Stopwatch]::GetTimestamp() + [long](1000 * [System.Diagnostics.Stopwatch]::Frequency) } }
    $marker | Add-Member -NotePropertyName startMonoTicks -NotePropertyValue $badTick -Force
}
if ($env:ARRAY_FIELD) {
    # r4b (pass 6 A1's input): a one-element array where a whole number belongs; the anchor it would give is 10 s older than the stored instant
    $oldTick = [long][System.Diagnostics.Stopwatch]::GetTimestamp() - [long](10 * [System.Diagnostics.Stopwatch]::Frequency)
    $tickValue = $oldTick
    if ($env:ARRAY_FIELD -eq 'ticks') { $tickValue = [object[]]@($oldTick) }
    $marker | Add-Member -NotePropertyName startMonoTicks -NotePropertyValue $tickValue -Force
    if ($env:ARRAY_FIELD -eq 'freq') { $marker | Add-Member -NotePropertyName monoFrequency -NotePropertyValue ([object[]]@([long][System.Diagnostics.Stopwatch]::Frequency)) -Force }
}
if ($env:LAUNCHING_OLD) {
    # r5 (pass 7 A3's input): the launch-preparation anchor, 10 s older than the stored instant (a launching agent's, read before the launch)
    $marker | Add-Member -NotePropertyName launchingMonoTicks -NotePropertyValue ([long][System.Diagnostics.Stopwatch]::GetTimestamp() - [long](10 * [System.Diagnostics.Stopwatch]::Frequency)) -Force
}
if ($env:OLD_START) { $marker | Add-Member -NotePropertyName startMonoTicks -NotePropertyValue ([long][System.Diagnostics.Stopwatch]::GetTimestamp() - [long](10 * [System.Diagnostics.Stopwatch]::Frequency)) -Force }
if ($env:NO_START) { $marker.PSObject.Properties.Remove('startMonoTicks') }
if ($env:MARKER_HOST -ne '<absent>') {
    # r6 (sol r5 B2's input): the host the marker names; r9: this host unless the row says otherwise, as every shipped launching write names it
    $hostValue = $env:COMPUTERNAME
    if ($env:MARKER_HOST) { $hostValue = switch ($env:MARKER_HOST) { '<empty>' { '' } '<null>' { $null } default { $env:MARKER_HOST } } }
    $marker | Add-Member -NotePropertyName host -NotePropertyValue $hostValue
}
# r7: the boot this agent runs in, and the boot the marker names (the same one unless MARKER_BOOT says otherwise)
$script:AgentBootId = if ($env:AGENT_BOOT -eq 'none') { $null } else { [long]32 }
if ($env:MARKER_BOOT -ne 'absent') {
    $bootValue = switch ($env:MARKER_BOOT) { 'other' { [long]31 } 'null' { $null } 'text' { '32' } 'array' { , [object[]]@([long]32) } default { [long]32 } }
    $marker | Add-Member -NotePropertyName bootId -NotePropertyValue $bootValue
}
$outcome = 'adopted'
try { Invoke-AdoptStartedJob -Marker $marker -MarkerPath (Join-Path $fx 'm.json') -Match ([pscustomobject]@{ matches = $true }) }
catch { $outcome = if ($_.Exception.Message -like 'SENTINEL*') { 'held-past-deadline' } else { 'threw: ' + $_.Exception.Message } }
[Console]::Out.WriteLine((@{ outcome = $outcome; killed = $script:Calls.Contains('kill'); killedAtSec = $script:KilledAt; elapsedSec = $script:Sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""
    ADOPT_NAMES = CLOCK_NAMES + ["ConvertTo-UtcDateTime", "Invoke-AdoptStartedJob"]

    def run_adopt(self, timeout_sec: str, step: str, seq: str, **extra: str) -> dict:
        with tempfile.TemporaryDirectory() as d:
            return run_ps(self.ADOPT_NAMES, self.ADOPT, env_extra={"FAKE_DIR": d, "TIMEOUT_SEC": timeout_sec, "STEP_SEC": step, "SEQ": seq, **extra})

    def test_r2_a2_distinguished_a_forward_step_ends_an_unanchored_adopted_wait_at_the_stored_instant(self) -> None:
        # r2 (pass 1 A2) DISTINGUISHED, r3: now the transition edge only. A marker with NO monotonic anchor (written by an agent that predates
        # r3) keeps the base's wait exactly: a fresh wall read against the stored startedUtc at every poll, so a +2 h forward step ends the wait
        # at the stored instant (the child is killed), as the base did.
        r = self.run_adopt("3600", "7200", "1,1,0,0", ANCHOR="0")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), f"a +2 h wall step did not end the unanchored adopted wait at the stored instant: {r}")
        self.assertLess(r["elapsedSec"], 6.0)

    def test_r3_pass3_a4_a_transient_forward_reading_never_kills_an_adopted_child_early(self) -> None:
        # r3 pass 3 A4's input, scaled: adopted with 3 s left on its marker's anchor; the wall reads +2 s at recovery (the one sample
        # f2c9bde4 took) and is correct again by the first look; the child never exits. It is killed at its 3 s bound, never before.
        # f2c9bde4 took 3 - 2 = 1 s as the monotonic bound from that one sample and killed the child at about 1 s.
        r = self.run_adopt("3", "0", "1", INIT_STEP="2")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a transient forward wall reading killed the adopted child early: {r}")
        self.assertLess(r["killedAtSec"], 4.2, r)

    def test_r3_pass3_a5_a_persistent_backward_correction_never_grants_a_second_budget(self) -> None:
        # r3 pass 3 A5's input, scaled: a 3 s child already 2 s old at recovery, the wall reading -3600 s throughout; the child never exits.
        # It is killed 1 s after recovery (its own 3 s budget counted from its start tick). f2c9bde4 clamped the one-sample remainder to the
        # WHOLE budget counted from the recovery and killed it at about 3 s (5 s of life).
        r = self.run_adopt("3", "-3600", "1", INIT_STEP="-3600", AGE_SEC="2")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertLess(r["killedAtSec"], 1.9, f"a persistent backward correction gave the adopted child more than its budget: {r}")

    def test_r3_a_forward_step_never_kills_an_anchored_adopted_child_before_its_bound(self) -> None:
        # r3: with the marker's anchor no wall reading enters the bound. +2 h after the first look, 3600 s budget, the child leaves at the
        # third look: it is never killed. f2c9bde4 ended the wait at the (stepped) stored instant and killed it.
        r = self.run_adopt("3600", "7200", "1,1,0,0")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", False), f"a +2 h wall step killed an anchored adopted child early: {r}")

    def test_r3_pass4_a2_an_unrepresentable_deadline_reads_as_passed_with_an_anchor(self) -> None:
        # r3 pass 4 A2's input: a matching anchored marker whose startedUtc + timeoutSec cannot be represented (9999-12-31T23:59:58Z + 3 s).
        # The deadline reads as passed (AGENT-LAUNCH-MARKER-MINVALUE-GUARD-1): the child is killed at once. 566b9d76 let the anchor revive it
        # and waited the whole 3 s budget.
        r = self.run_adopt("3", "0", "1", STARTED_UTC="9999-12-31T23:59:58.0000000Z")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertLess(r["killedAtSec"], 1.0, f"an anchor revived an unrepresentable adopted deadline: {r}")

    def test_r3_an_anchor_from_another_clock_falls_back_to_the_stored_instant(self) -> None:
        # r3: an anchor whose frequency is not this boot's is not used (the base's wall wait): a +2 h step ends it at the stored instant.
        r = self.run_adopt("3600", "7200", "1,1,0,0", BAD_FREQ="1")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)

    def test_a_dst_fall_back_never_holds_an_adopted_child_past_its_bound(self) -> None:
        # Adopted with 2 s left; -1 h after the first look; the child never exits. It is killed at its 2 s bound. A wall-clock deadline moved an
        # hour later and was still waiting 8 s in.
        r = self.run_adopt("2", "-3600", "1")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), f"a -1 h wall step held an adopted child past its bound: {r}")
        self.assertLess(r["elapsedSec"], 6.0)

    def test_r2_a2_a_suspension_before_the_monotonic_start_is_not_given_back_to_the_child(self) -> None:
        # r2 (pass 1 A2's input): adopted with 3 s left, the agent suspended for 2 s right before its first monotonic reading, the child never
        # exits. It is killed by its 3 s bound plus one 0.25 s slice. b0a3bed4 read the wall first and the monotonic start after the
        # suspension, so the child got the 2 s back (killed at ~5 s).
        r = self.run_adopt("3", "0", "1", SUSPEND_MS="2000")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertLess(r["killedAtSec"], 3.9, f"a suspension before the monotonic start was given back to the adopted child: {r}")

    def test_r2_pass2_a1_a_pause_inside_a_poll_never_kills_an_adopted_child_early(self) -> None:
        # r2 pass 2 A1's input, scaled: adopted with 3 s left on stable clocks, the agent paused 1.5 s inside the first poll's wall read (the
        # third Get-Date of the adopt: keep-awake stamp, the one wall sample, the poll), the child never exits. It is killed at its stored
        # deadline (3 s), never before. 36286393 converted that late wall remainder with the poll's EARLIER tick read and latched a deadline
        # 1.5 s early.
        r = self.run_adopt("3", "0", "1", PAUSE_AT_DATE_CALL="3", PAUSE_MS="1500")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a pause inside a poll killed the adopted child before its stored deadline: {r}")
        self.assertLess(r["killedAtSec"], 4.2, r)

    def test_r2_a2_a_transient_backward_correction_at_the_first_sample_never_lends_an_hour(self) -> None:
        # r2 (pass 1 A2's variant): the wall reads -3600 s at the first sample only (a transient correction gone by the first look). Adopted
        # with 2 s left, the child never exits: it is killed by its bound (the remainder is clamped to the budget and re-read at every poll).
        r = self.run_adopt("2", "0", "1", INIT_STEP="-3600")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), f"a transient -1 h correction lent the adopted child an hour: {r}")
        self.assertLess(r["elapsedSec"], 6.0)

    def test_r4b_pass5_a4_a_malformed_anchor_falls_back_to_the_stored_instant(self) -> None:
        # r4b pass 5 A4's input, scaled: a matching marker, 3 s budget, monoFrequency this boot's, startMonoTicks '' or $false (or a zero tick,
        # or the digit string '0'); the child never exits. No usable anchor: the wait is the base's, toward the stored instant (killed at ~3 s).
        # b66b13b4 cast each to tick zero, read the deadline as long passed and killed the child at once. A digit string of a real tick is
        # also no anchor (the launching agent writes a [long]); it reaches the same stored instant, so it is the control row.
        for bad in ("empty", "false", "zero", "digits0", "text"):
            with self.subTest(bad=bad):
                r = self.run_adopt("3", "0", "1", BAD_TICKS=bad)
                self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
                self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a malformed anchor ({bad}) killed the adopted child before its stored deadline: {r}")
                self.assertLess(r["killedAtSec"], 4.2, r)

    def test_r4b_pass6_a1_a_one_element_array_is_no_anchor(self) -> None:
        # r4b pass 6 A1's input, scaled: monoFrequency (or startMonoTicks) is a one-element array, the anchor 10 s older than the stored instant,
        # 3 s budget. It is no anchor: the wait is the base's, toward the stored instant (killed at ~3 s). b4a95da1 took the frequency from an
        # if-expression, which unrolled [freq] to the whole number, accepted the 10 s old anchor and killed the child at once.
        for field in ("freq", "ticks"):
            with self.subTest(field=field):
                r = self.run_adopt("3", "0", "1", ARRAY_FIELD=field)
                self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
                self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a one-element array {field} was taken as an anchor: {r}")
                self.assertLess(r["killedAtSec"], 4.2, r)

    def test_r5_pass7_a3_a_present_unusable_start_anchor_never_falls_through_to_the_launching_anchor(self) -> None:
        # r5 (pass 7 A3's input, scaled): a launched marker, 3 s budget, startMonoTicks present but unusable (a one-element array, '', a zero
        # tick, a digit string, a tick in the future) and launchingMonoTicks 10 s old. The launching anchor is only for a marker with NO launched
        # write: here the wait is the base's, toward the stored instant (killed at ~3 s). 9ad4aba1 skipped the bad start tick, took the 10 s old
        # launching tick and killed the child at once.
        for bad in ("array", "empty", "zero", "digits0", "future"):
            with self.subTest(bad=bad):
                r = self.run_adopt("3", "0", "1", BAD_TICKS=bad, LAUNCHING_OLD="1")
                self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
                self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a present unusable startMonoTicks ({bad}) fell through to the launching anchor: {r}")
                self.assertLess(r["killedAtSec"], 4.2, r)

    def test_r5_pass7_a3_controls_the_launching_anchor_still_serves_a_marker_without_a_start_tick(self) -> None:
        # Controls for the row above. A launching marker with NO startMonoTicks counts from its launching tick (10 s old: killed at once), and a
        # usable startMonoTicks wins over an older launching tick (killed at its own 3 s bound).
        r = self.run_adopt("3", "0", "1", LAUNCHING_OLD="1", NO_START="1")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertLess(r["killedAtSec"], 1.0, f"a launching marker's own anchor was not used: {r}")
        r = self.run_adopt("3", "0", "1", LAUNCHING_OLD="1")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
        self.assertGreaterEqual(r["killedAtSec"], 2.9, f"an older launching tick outranked a usable start tick: {r}")
        self.assertLess(r["killedAtSec"], 4.2, r)

    # ---------------------------------------------------------------- r5 pass 7 A1: the launched-marker write retries inside the job's budget
    MARKER_BUDGET = r"""
$script:OwnMarkerWriteIds = [System.Collections.Generic.HashSet[string]]::new()
function Read-JsonFile { param($Path) $null }
function Set-OwnPendingMarkerTmp { param($Path, $Tmp) }
function Clear-OwnPendingMarkerTmp { param($Path) }
$capped = (Get-Command Write-StartedMarkerVerified).Parameters.ContainsKey('DeadlineTicks')
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in ($env:CASES | ConvertFrom-Json)) {
    # a virtual clock: every attempt (a write held open, its readback unreadable) costs ATTEMPT ticks; a sleep costs its milliseconds, rounded up
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:AttemptTicks = [long]$c.attempt
    $script:Events = [System.Collections.Generic.List[object]]::new()
    function Get-AgentMonotonicTicks { return [long]$script:VT }
    function Get-AgentMonotonicFrequency { return [long]$script:VF }
    function Write-JsonFileAtomic { param($Path, $InputObject) $script:Events.Add(@{ k = 'attempt'; at = [long]$script:VT }); $script:VT += $script:AttemptTicks; [pscustomobject]@{ ok = $false; error = 'held open'; tmp = $null } }
    function Start-Sleep { param([int]$Milliseconds, [int]$Seconds) $script:Events.Add(@{ k = 'sleep'; at = [long]$script:VT; ms = $Milliseconds }); $script:VT += [long][Math]::Ceiling($Milliseconds * [double]$script:VF / 1000.0) }
    $deadline = [long]$script:VT + [long]$c.left
    if ($capped) { $ok = Write-StartedMarkerVerified -Path 'm.json' -Marker ([pscustomobject]@{ phase = 'launched' }) -DeadlineTicks $deadline -Frequency $script:VF }
    else { $ok = Write-StartedMarkerVerified -Path 'm.json' -Marker ([pscustomobject]@{ phase = 'launched' }) }
    $out.Add(@{ ok = [bool]$ok; deadline = $deadline; events = @($script:Events) })
}
$script:VF = [long]10000000; $script:VT = [long]5; $script:AttemptTicks = [long]0; $script:Events = [System.Collections.Generic.List[object]]::new()
$null = Write-StartedMarkerVerified -Path 'm.json' -Marker ([pscustomobject]@{ phase = 'launching' })
[Console]::Out.WriteLine((@{ capped = $capped; cases = @($out); uncapped = @($script:Events) } | ConvertTo-Json -Compress -Depth 6))
"""

    def test_r5_pass7_a1_the_launched_marker_retries_never_wait_past_the_job_deadline(self) -> None:
        # r5 (pass 7 A1's input as a sweep): the launched write is held open (no attempt verifies), with LEFT of the job's budget when it starts
        # (0 to 5 s across every 100 ms retry edge) and each attempt costing 0, 40 or 150 ms, at two frequencies. No retry sleep ends past the
        # deadline and no attempt starts at or after it; a budget that holds all ten attempts gets all ten. 9ad4aba1 slept 100 ms after each of
        # ten attempts whatever was left (up to 3 s past the bound before the monitor's first deadline check).
        cases = []
        for f in (10_000_000, 3_579_545):
            for left_ms in (0, 1, 50, 99, 100, 101, 150, 250, 999, 1000, 2999, 3000, 3001, 5000):
                for attempt_ms in (0, 40, 150):
                    cases.append({"f": f, "left": left_ms * f // 1000, "attempt": attempt_ms * f // 1000})
        r = run_ps(["Write-StartedMarkerVerified"], self.MARKER_BUDGET, timeout=120, env_extra={"CASES": json.dumps(cases)})
        self.assertEqual(len(r["cases"]), len(cases))
        late = []
        for c, got in zip(cases, r["cases"]):
            deadline = got["deadline"]
            events = got["events"]
            self.assertFalse(got["ok"])
            for e in events:
                if e["k"] == "attempt" and e["at"] >= deadline:
                    late.append((c, "attempt at/after the deadline", e))
                if e["k"] == "sleep" and Fraction(e["at"]) + Fraction(e["ms"] * c["f"], 1000) > deadline:
                    late.append((c, "sleep ends past the deadline", e))
            attempts = sum(1 for e in events if e["k"] == "attempt")
            if Fraction(c["left"]) >= 10 * (Fraction(c["attempt"]) + Fraction(100 * c["f"], 1000)):
                self.assertEqual(attempts, 10, f"a budget that holds every retry lost some: {c} {events}")
        self.assertEqual(late, [], f"{len(late)} of {len(cases)} cases waited or wrote past the job deadline (capped={r['capped']}); first: {late[:3]}")
        # no deadline (the recovery writers): the ten attempts and their sleeps are unchanged
        self.assertEqual(sum(1 for e in r["uncapped"] if e["k"] == "attempt"), 10)
        self.assertEqual(sum(1 for e in r["uncapped"] if e["k"] == "sleep"), 10)

    # ---------------------------------------------------------------- r4b pass 5 A3: a status budget spent before the first wait
    STATUS_SPENT = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:FAKE_DIR; $HeavySlotFeed = $env:FAKE_DIR
function Write-AgentHeartbeat { param([string]$Activity = '') }
# a virtual clock: the start tick reads 0; every later reading is SPENT_TICKS (what Process.Start and the stream attachment took) plus real time
$script:TickReads = 0; $script:Real = [Diagnostics.Stopwatch]::StartNew()
function Get-AgentMonotonicFrequency { return [long]10000000 }
function Get-AgentMonotonicTicks { $script:TickReads++; if ($script:TickReads -eq 1) { return [long]0 }; return [long]$env:SPENT_TICKS + [long]($script:Real.Elapsed.TotalSeconds * 10000000) }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-HeavySlotStatus
[Console]::Out.WriteLine((@{ ok = [bool]$r.ok; error = $r.error; lines = @($r.lines); elapsedSec = $sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""

    def test_r4b_pass5_a3_a_spent_status_budget_never_starts_another_wait(self) -> None:
        # r4b pass 5 A3's input as a sweep: the start returns control SPENT s into the 30 s bound (0 to 40 s), the child answers at once or
        # stalls for 20 s. A stalled probe is killed within what was left plus one scheduling margin; an answer inside the bound stands.
        # b66b13b4 always began a whole 5 s slice first, so a probe with 2 s left (or none) ran on for 5 s past its bound.
        with tempfile.TemporaryDirectory() as d:
            fast = Path(d) / "fast_heavy_slot.py"
            fast.write_text("print('slot 1: free')\n", encoding="utf-8")
            slow = Path(d) / "slow_heavy_slot.py"
            slow.write_text("import time\ntime.sleep(20)\nprint('slot 1: free')\n", encoding="utf-8")
            for spent, child in ((0.0, "fast"), (25.0, "fast"), (25.0, "slow"), (28.0, "slow"), (29.0, "slow"), (29.9, "slow"),
                                 (30.0, "slow"), (30.1, "slow"), (40.0, "slow")):
                with self.subTest(spent=spent, child=child):
                    r = run_ps(["Resolve-HeavySlotPython", "Invoke-HeavySlotStatus"], self.STATUS_SPENT, timeout=90,
                               env_extra={"FAKE_PY": sys.executable, "FAKE_SCRIPT": str(fast if child == "fast" else slow), "FAKE_DIR": d,
                                          "SPENT_TICKS": str(int(spent * 10_000_000))})
                    if child == "fast":
                        self.assertTrue(r["ok"], r)
                        self.assertEqual(r["lines"], ["slot 1: free"])
                    else:
                        self.assertFalse(r["ok"], r)
                        self.assertEqual(r["error"], "status timed out after 30 s")
                        self.assertLess(r["elapsedSec"], max(0.0, 30.0 - spent) + 1.5, f"a status wait began after its budget was spent: {r}")


@unittest.skipUnless(PWSH and sys.platform == "win32", "needs Windows pwsh")
class TickBoundarySweepTests(unittest.TestCase):
    """r2 (pass 1 A1): every cadence and bound is decided in integer ticks, checked against an exact rational oracle (Fraction) at the bound
    and one tick either side, for start ticks that make a double difference round below the bound and for 1 kHz to 1 GHz frequencies."""

    IDLE_SAMPLE = VCLOCK + r"""
function Resolve-HeavySlotMode { 'status' }
function Invoke-HeavySlotStatus { param($HeartbeatActivity) @{ ok = $true; lines = @() } }
function Read-HeavySlotFeedMetrics { $null }
function Get-HeavySlotVerdict { param($Status, $Feed, $Label) [pscustomobject]@{ state = 'clear' } }
$script:Samples = 0
function Add-GateProbeRecord { param($JobId, $Verdict, $WaitedSec, $Phase, $WaitState) $script:Samples++ }
$cases = Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json
$out = [System.Collections.Generic.List[bool]]::new()
foreach ($c in $cases) {
    $GateIdleSampleSec = [int]$c.s; $script:VF = [long]$c.f
    $script:GateLastIdleSampleTicks = $null; $script:GateLastIdleSampleMono = [double]::NegativeInfinity
    $script:VT = [long]$c.t0; $script:Samples = 0
    Invoke-GateIdleSample
    $script:VT = [long]$c.t0 + [long]$c.d
    Invoke-GateIdleSample
    $out.Add($script:Samples -eq 2)
}
[Console]::Out.WriteLine((@{ decisions = @($out) } | ConvertTo-Json -Compress))
"""

    BATCH_IDLE = VCLOCK + r"""
function Get-LeaseBatchAdmission { param($Batch, [bool]$Reused) 'adm' }
function Get-QuietLeaseRemainingSec { param($Lease) 9999 }
function Get-QuietLeaseRenewOkGapSec { param($Lease) 0 }
function Invoke-QuietLeaseRenewTick { }
function Update-QuietLeaseRequest { param($Lease) [pscustomobject]@{ state = 'active'; why = 'stub' } }
$script:Closed = $false
function Close-LeaseBatch { param([string]$Reason, [string]$Why = '') $script:Closed = ($Reason -eq 'idle'); $script:LeaseBatch = $null }
$LeaseBatchMinRemainingSec = 0; $script:LeaseRenewStaleSec = 120
$cases = Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json
$out = [System.Collections.Generic.List[bool]]::new()
foreach ($c in $cases) {
    $LeaseBatchIdleSec = [int]$c.s; $script:VF = [long]$c.f; $script:VT = [long]$c.t0; $script:Closed = $false
    $script:QuietLease = $null; $script:LeaseBatch = $null
    $lease = [pscustomobject]@{ id = 'L1'; activeAt = (Get-Date); active = [pscustomobject]@{ held = 'h'; until = 0 } }
    $null = Open-LeaseBatch -Token 't' -Lease $lease -JobId 'j'
    $script:VT = [long]$c.t0 + [long]$c.d
    Update-LeaseBatchHold
    $out.Add($script:Closed)
}
[Console]::Out.WriteLine((@{ decisions = @($out) } | ConvertTo-Json -Compress))
"""

    def run_sweep(self, names: list[str], body: str) -> tuple[list[dict], list[bool]]:
        cases = sweep_cases()
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            r = run_ps(names, body, timeout=300, env_extra={"CASES_FILE": str(cf)})
        self.assertEqual(len(r["decisions"]), len(cases))
        return cases, r["decisions"]

    def test_r2_a1_idle_sample_cadence_is_exact_at_the_tick_boundary(self) -> None:
        # Sample again iff the elapsed time has reached GateIdleSampleSec: Fraction(d, f) >= s. A double difference read 29.999999999996 s at
        # the 30 s tick (start 327679999997 at 10 MHz) and skipped the sample.
        cases, got = self.run_sweep(CLOCK_NAMES + ["Invoke-GateIdleSample"], self.IDLE_SAMPLE)
        wrong = [(c, g) for c, g in zip(cases, got) if g != (Fraction(c["d"], c["f"]) >= c["s"])]
        self.assertEqual(wrong[:6], [], f"{len(wrong)} of {len(cases)} idle-sample boundary points wrong")

    def test_r2_a1_batch_idle_release_is_exact_at_the_tick_boundary(self) -> None:
        # Release iff the lease has been idle MORE than LeaseBatchIdleSec: Fraction(d, f) > s (one tick past the bound, never at or before it).
        cases, got = self.run_sweep(CLOCK_NAMES + ["Open-LeaseBatch", "Update-LeaseBatchHold"], self.BATCH_IDLE)
        wrong = [(c, g) for c, g in zip(cases, got) if g != (Fraction(c["d"], c["f"]) > c["s"])]
        self.assertEqual(wrong[:6], [], f"{len(wrong)} of {len(cases)} batch-idle boundary points wrong")


@unittest.skipUnless(PWSH and sys.platform == "win32", "needs Windows pwsh")
class RetryCooldownSweepTests(unittest.TestCase):
    """r2 (pass 1 A6): a failed lease request waits LeaseRetrySec from the END of the failed start, whatever the start took."""

    LEASE_WAIT = VCLOCK + r"""
$cancel = $env:MLV_CASE_DIR
$script:GateVersion = 'g'; $script:GateHour = $null; $script:GateLoopSleepMs = 1000; $GateProbeSec = 30; $script:QuietLeaseWaitLogSec = 60
$script:LeasePendingGraceSec = 10; $LeaseMaxMinutes = 30; $script:QuietLeaseWaiting = $null
function Use-LeaseBatchForJob { param($JobId, $Metadata) $null }
function Get-LeaseBatchToken { param($JobId) $null }
function Get-QuietLeaseMinutes { param($TimeoutSec) 1 }
function Get-JobNotAfterVerdict { param($Metadata, $Sidecar) [pscustomobject]@{ state = 'none'; notAfterUtc = $null; source = 'meta' } }
function Read-JobNotAfterSidecar { param($JobId) $null }
function Get-QueueAgeSeconds { param($Job, $Metadata) 0 }
function Get-QuietLeaseAdmitTimeout { param($Verdict) [pscustomobject]@{ ok = $true; sec = 60; source = 'pending-max' } }
function Invoke-ExemptJobsDuringWait { param($WaitingJobId, $WaitedSec) $null }
function Get-LeaseWaitHeatField { '' }
function Update-LeaseSlotSnapshots { }
function Write-AgentHeartbeat { param($Activity) }
function Get-LeaseSlotSnapshotWaitMs { param($MaxMs) 1000 }
function Stop-QuietLease { param($Lease, $Why) $null }
function Start-Sleep { param([int]$Milliseconds, [int]$Seconds) $script:VT += [long]([double]$Milliseconds * [double]$script:VF / 1000.0) }
function Start-QuietLeaseRequest {
    param($JobId, $Minutes, $AdmitTimeoutSec, $AdmitTimeoutSource)
    $script:Starts.Add($script:VT); $script:VT += $script:StartTicks; $script:Ends.Add($script:VT)
    if ($script:Starts.Count -ge 2) { $null = New-Item -ItemType File -Path (Join-Path $cancel "$JobId.cancel") -Force }
    [pscustomobject]@{ ok = $false; proc = $null; why = 'heavy-slot executable unavailable' }
}
$cases = Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in $cases) {
    $LeaseRetrySec = [int]$c.retry; $script:VF = [long]$c.f; $script:VT = [long]100 * $script:VF
    $script:StartTicks = [long]$c.startTicks
    $script:Starts = [System.Collections.Generic.List[long]]::new(); $script:Ends = [System.Collections.Generic.List[long]]::new()
    $cf = Join-Path $cancel 'j-retry.cancel'; if (Test-Path -LiteralPath $cf) { [System.IO.File]::Delete($cf) }
    $null = Wait-QuietLeaseAdmission -JobId 'j-retry' -Job ([pscustomobject]@{ FullName = 'x' }) -Metadata ([pscustomobject]@{ timeoutSec = 60; maxQueueAgeSec = 0 })
    $out.Add(@($script:Starts[1] - $script:Ends[0]))
}
[Console]::Out.WriteLine((@{ cooldownTicks = @($out | ForEach-Object { $_[0] }) } | ConvertTo-Json -Compress))
"""
    NAMES = CLOCK_NAMES + ["Wait-QuietLeaseAdmission"]

    def test_r2_a6_a_slow_failed_start_never_cuts_the_retry_cooldown(self) -> None:
        # A6's input (LeaseRetrySec 120, first loop at 100 s, the failed start returns at 103 s) and a sweep of the start's duration (0 to 30 s)
        # and the retry bound (1, 30, 120 s) at two frequencies: the next request is never sooner than LeaseRetrySec after the failed start ENDED.
        # b0a3bed4 scheduled it from the loop-top sample, 120 s after 100 s: a cooldown of 117 s.
        cases = [{"retry": retry, "f": f, "startTicks": int(Fraction(start_ms, 1000) * f), "startMs": start_ms}
                 for retry in (1, 30, 120) for f in (10_000_000, 3_579_545) for start_ms in (0, 500, 3000, 10000, 30000)]
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            r = run_ps(self.NAMES, self.LEASE_WAIT, timeout=300, env_extra={"CASES_FILE": str(cf)})
        got = r["cooldownTicks"]
        self.assertEqual(len(got), len(cases))
        wrong = [(c, g) for c, g in zip(cases, got) if Fraction(g, c["f"]) < c["retry"]]
        self.assertEqual(wrong[:6], [], f"{len(wrong)} of {len(cases)} retry cooldowns shorter than LeaseRetrySec (case, cooldown ticks)")


@unittest.skipUnless(PWSH and sys.platform == "win32", "needs Windows pwsh")
class JobMonitorSweepTests(unittest.TestCase):
    """r6 (key3 r5 B1, TB-01): the agent's REAL Invoke-QueuedJob, its launch and disk steps stubbed, judged by when the job's root exited."""

    # A light job (no gate, no lease). Every step the monitor runs is a stub that can cost time; the root process is $script:Proc.
    JOB = r"""
$PollSeconds = 1; $psExe = 'unit'; $Root = $env:MLV_CASE_DIR; $GateExemptJobPattern = 'x'; $script:GateVersion = 'g'
$logs = $Root; $cancel = $Root; $running = $Root; $inbox = $Root; $processed = $Root; $outbox = $Root
$script:LeaseBatch = $null; $script:QuietLease = $null; $script:HeavySlotHolder = $null; $script:ExemptDuringWaitOf = $null; $script:Admission = $null
function Get-JobMetadata { param($JobId) [pscustomobject]@{ timeoutSec = $script:TimeoutSec; maxQueueAgeSec = 0 } }
function Get-QueueAgeSeconds { param($Job, $Metadata) 0 }
function Get-JobNotAfterVerdict { param($Metadata, $Sidecar) [pscustomobject]@{ state = 'none' } }
function Read-JobNotAfterSidecar { param($JobId) $null }
function Test-LeaseBatchCloseJobId { param($JobId) $false }
function Get-GateExemptClass { param($JobId) 'light' }
function Sync-LeaseBatchForJob { param($JobId, $Light, $Mode) }
function Get-AgentHeatRule { [pscustomobject]@{ rows = 1 } }
function Get-LeaseBatchToken { param($JobId) $null }
function New-LaunchingMarker { param($JobId, $Job, $Metadata, $OutFile, $ErrFile, $StartedUtc, $TimeoutSec) [pscustomobject]@{ jobId = $JobId; heartbeatGeneration = 0; childStartUtc = $null; childStartEpochMs = 1; childImagePath = 'x' } }
function Set-LaunchedMarkerFields { param($Marker, $Identity) }
function Set-LeaseCoverageAtLaunch { param($JobId, $Admission, $Lease, $TimeoutSec) }
function Set-AgentKeepAwake { param($Enable) $true }
function Update-LeaseSlotSnapshots { }
function Get-LeaseSlotSnapshotWaitMs { param($MaxMs) $MaxMs }
function Get-LeaseBatchJobStop { param($Admission, $Lease) $null }
function Stop-VerifiedProcessIdentities { param($Identities) @() }
function Get-LiveProcessKeys { @{} }
function Complete-WindowlessRedirectedProcess { param($Launch) }
function Complete-LeaseBatchJob { param($JobId, $ExitCode, $StartedUtc) $script:BatchExit = $ExitCode }
function Publish-JobResult { param($JobId, $Result) $script:Result = $Result; 'r.json' }
function Complete-StartedMarker { param($MarkerPath, $Status, $ResultPath) }
function Move-JobArtifacts { param($JobId, $JobPath, $DestinationDirectory) }
function Start-WindowlessRedirectedProcess { param($FilePath, $ArgumentList, $OutFile, $ErrFile, $WorkingDirectory) [pscustomobject]@{ Process = (& $script:NewProc) } }
$job = [pscustomobject]@{ BaseName = 'j-mon.job'; FullName = 'j-mon.job.ps1' }
"""

    SWEEP = VCLOCK + JOB + r"""
# The slice work: each kind costs WORK ticks each time it runs (post-launch identity lookup, first launched write, its per-slice retry, walk, renew, heartbeat).
$script:VT = [long]0
function Add-Work([string]$Kind) { if ($script:Kind -eq $Kind) { $script:VT += $script:Work } }
function Get-ProcessIdentity { param($ProcessId) Add-Work 'identity'; [pscustomobject]@{ exists = $true; processId = $ProcessId } }
function Write-StartedMarkerVerified { param($Path, $Marker, $DeadlineTicks, $Frequency) $script:Writes++; if ($script:Writes -eq 1) { Add-Work 'marker-first' } else { Add-Work 'marker-retry' }; return ($script:Kind -ne 'marker-retry') }
function Get-DescendantProcessIdentities { param($ParentProcessId, $OnEach) if ($null -ne $OnEach) { if ($script:VT -ge $script:Bound) { $script:LateWalks++ }; Add-Work 'walk' } }
function Get-LeaseSlotSnapshotWaitMs { param($MaxMs) Add-Work 'snapshot'; $MaxMs }
function Invoke-QuietLeaseRenewTick { Add-Work 'renew' }
function Write-AgentHeartbeat { param($Activity) Add-Work 'heartbeat' }
function Stop-ProcessTree { param($RootProcessId, $RootStartUtc, $RootStartEpochMs, $RootImagePath) if ($null -eq $script:KillAt) { $script:KillAt = $script:VT }; @() }
$script:NewProc = {
    $p = [pscustomobject]@{ Id = 4242; ExitCode = 7 }
    # r9: GAP ticks pass between a HasExited look's answer and whatever the monitor does next (its clock read); the exit can fall in it
    $p | Add-Member -MemberType ScriptProperty -Name HasExited -Value { $seen = $script:VT -ge $script:ExitAt; $script:VT += $script:Gap; $seen }
    # r9: the kernel's exit time, on the wall clock only, in 100 ns units, rounded DOWN to COARSE ticks (the system clock's granularity); local, as .NET gives it
    $p | Add-Member -MemberType ScriptProperty -Name ExitTime -Value {
        $at = if ($script:Coarse -gt 0) { $script:ExitAt - ($script:ExitAt % $script:Coarse) } else { $script:ExitAt }
        [DateTime]::new((ConvertTo-UtcTicks $at (Get-StepAt $script:ExitAt)), [DateTimeKind]::Utc).ToLocalTime() }
    $p | Add-Member -MemberType ScriptMethod -Name Dispose -Value { }
    # wakes at the exit or after ms; a zero-length look costs 0.2 ms, so a loop with under 1 ms left still reaches its bound
    $p | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($ms)
        $cost = if ($ms -gt 0) { [long][Math]::Floor($ms * [double]$script:VF / 1000.0) } else { [long]($script:VF / 5000) }
        if ($ms -gt 0 -and ($script:VT + $cost) -gt $script:Bound) { $script:LateWaits++ }
        if ($script:VT -lt $script:ExitAt) { $script:VT = [Math]::Min($script:VT + $cost, [Math]::Max($script:VT, $script:ExitAt)) }
        return ($script:VT -ge $script:ExitAt) }
    $p
}
# r9: the virtual UTC clock beside the virtual ticks. A wall step (STEP seconds) lands at one instant: just before the exit, between the exit and its stamp, or after the stamp.
$script:Gap = [long]0; $script:Coarse = [long]0; $script:Step = [long]0; $script:Bound = [long]::MaxValue; $script:LateWalks = 0; $script:LateWaits = 0
$script:StepWhen = ''; $script:Wide = [long]0; $script:RealWalk = $null
function ConvertTo-UtcTicks([long]$Ticks, [long]$StepSec = 0) { [long]639000000000000000 + [long][Math]::Floor([decimal]$Ticks * 10000000 / [decimal]$script:VF) + $StepSec * 10000000 }
function Get-StepAt([long]$Ticks) { $at = switch ($script:StepWhen) { 'before-exit' { $script:ExitAt } 'before-stamp' { $script:ExitAt + 1 } default { $script:ExitAt + $script:Lag + $script:Wide + 1 } }; if ($Ticks -ge $at) { $script:Step } else { 0 } }
function Get-AgentUtcNowTicks { ConvertTo-UtcTicks $script:VT (Get-StepAt $script:VT) }
# the exit stamp: taken on its own thread LAG ticks after the exit; STAMP 'none' = the type did not load
function New-RenewExitStamp { param($Process)
    if ($script:StampMode -eq 'none') { return $null }
    $s = [pscustomobject]@{ }
    $s | Add-Member -MemberType ScriptProperty -Name Stamped -Value { if ($script:VT -lt ($script:ExitAt + $script:Lag)) { $script:VT += [long]($script:VF / 5000) }; $script:VT -ge ($script:ExitAt + $script:Lag) }   # a look that is too early costs 0.2 ms
    $s | Add-Member -MemberType ScriptProperty -Name ExitMonoTicks -Value { [long]($script:ExitAt + $script:Lag + $script:Wide) }
    $s | Add-Member -MemberType ScriptProperty -Name PairMonoTicks -Value { [long]($script:ExitAt + $script:Lag) }
    $s | Add-Member -MemberType ScriptProperty -Name ExitUtc -Value { $at = $script:ExitAt + $script:Lag + $script:Wide; [DateTime]::new((ConvertTo-UtcTicks $at (Get-StepAt $at)), [DateTimeKind]::Utc) }   # WIDE: the thread lost the CPU between the pair's first tick and its wall reading
    $s
}
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    $script:TimeoutSec = [int]$c.s; $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:Kind = [string]$c.kind; $script:Work = [long]$c.work
    $script:StampMode = [string]$c.stamp; $script:Lag = [long]$c.lag; $script:Writes = 0; $script:Result = $null; $script:KillAt = $null; $script:BatchExit = $null
    $script:Gap = [long]$c.gap; $script:Coarse = [long]$c.coarse; $script:Step = [long]$c.step; $script:StepWhen = [string]$c.stepWhen; $script:Wide = [long]$c.wide; $script:LateWalks = 0; $script:LateWaits = 0
    $start = $script:VT; $script:Bound = $start + [long]$c.s * [long]$c.f
    $script:ExitAt = $start + [long]$c.exit
    $null = Invoke-QueuedJob -Job $job
    $out.Add(@{ exit = $script:Result.exitCode; timedOut = [bool]$script:Result.timedOut; batch = $script:BatchExit; killAfter = $(if ($null -ne $script:KillAt) { $script:KillAt - $start } else { $null }); lateWalks = $script:LateWalks; lateWaits = $script:LateWaits })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""
    KINDS = ("identity", "marker-first", "marker-retry", "walk", "renew", "heartbeat", "snapshot")
    WORKS_MS = (0, 40, 700, 1000, 2999, 3000, 5000)
    S = 3

    def cases(self, stamp: str, lags: tuple[int, ...] = (0,), works: tuple[int, ...] = WORKS_MS, **extra: int | str) -> list[dict]:
        out = []
        for f in (10_000_000, 3_579_545):
            bound = self.S * f
            for kind in self.KINDS:
                for work_ms in works:
                    for off in (-2 * f, -f // 2, -f // 1000, -1, 0, 1, f // 2, 60 * f):
                        for lag in lags:
                            out.append({"f": f, "s": self.S, "kind": kind, "work": work_ms * f // 1000, "exit": bound + off, "stamp": stamp, "lag": lag, **extra})
        return out

    def sweep(self, cases: list[dict]) -> list[dict]:
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(["Invoke-QueuedJob", "Get-JobExitTicks"], self.SWEEP, timeout=600, env_extra={"CASES_FILE": str(cf)})["got"]
        self.assertEqual(len(got), len(cases))
        return got

    def test_r6_key3_b1_the_job_verdict_follows_the_exit_instant_whatever_the_slice_work_costs(self) -> None:
        # key3's B1 as a sweep: a 3 s budget, the root exits rc 7 from 2 s before the bound to 57 s after it (bound -1, 0 and +1 tick included),
        # and one step of the monitor (each in turn) costs 0 to 5 s, across the bound. The exact oracle is the exit instant alone: exit < bound is the real
        # exit code, exit >= bound is a timeout. 82746979 published 124 for an in-budget exit whenever the slice work carried the look past the bound.
        cases = self.cases("exact")
        got = self.sweep(cases)
        wrong = []
        for c, g in zip(cases, got):
            in_time = Fraction(c["exit"], c["f"]) < c["s"]
            want = (7, False, 7) if in_time else (124, True, 124)
            if (g["exit"], g["timedOut"], g["batch"]) != want:
                wrong.append((c, g))
        self.assertEqual(wrong[:4], [], f"{len(wrong)} of {len(cases)} verdicts do not follow the exit instant")
        # and a root still live at the bound is stopped within one run of the slice work after it (plus the loop's and the stamp's 0.2 ms looks), never a slice later
        late = [(c, g) for c, g in zip(cases, got) if g["killAfter"] is not None and g["killAfter"] > c["s"] * c["f"] + c["work"] + 2 * (c["f"] // 5000)]
        self.assertEqual(late[:4], [], f"{len(late)} timeouts were decided more than one slice's work past the bound")

    def test_r6_key3_b1_a_late_or_missing_stamp_never_lets_a_late_exit_succeed(self) -> None:
        # The safe side. A stamp taken after the exit (0, 1 tick, 5 ms later) or no stamp at all may charge the gap to the job, but no exit at or past the
        # bound is ever a success, and an exit the monitor saw in time (no slice work) keeps its code with no stamp at all.
        cases = self.cases("exact", lags=(1, 50_000)) + self.cases("none")
        got = self.sweep(cases)
        late_ok = [(c, g) for c, g in zip(cases, got) if c["exit"] >= c["s"] * c["f"] and (g["exit"], g["timedOut"]) != (124, True)]
        self.assertEqual(late_ok[:4], [], f"{len(late_ok)} late exits succeeded")
        early_lost = [(c, g) for c, g in zip(cases, got) if c["work"] == 0 and c["exit"] <= c["s"] * c["f"] - c["f"] // 2 and (g["exit"], g["timedOut"]) != (7, False)]
        self.assertEqual(early_lost[:4], [], f"{len(early_lost)} exits seen in time lost their code")

    def test_r9_a1_an_in_time_exit_keeps_its_code_however_late_it_is_seen_or_stamped(self) -> None:
        # opus key3 A1 as a sweep, judged by the exit instant alone. A1: the stamp lands LAG after the exit (1 tick, 2 ms, 50 ms), so an exit 1 ms or 1 tick
        # before the bound is stamped past it. A1b: GAP passes between the HasExited look and the clock read, and the exit falls in it. A1c: no stamp at all, under a
        # step that carries the look past the bound. STEP: the wall clock steps an hour after the stamp, which must not matter. af270733 published 124 for these; the
        # base published the job's own code.
        ms = 10_000   # ticks at 10 MHz; at 3.58 MHz the same count is about 2.8 times longer
        cases = []
        for gap in (0, 6 * ms // 10, 3 * ms):
            cases += self.cases("exact", lags=(1, 2 * ms), works=(0, 700, 2999), gap=gap) + self.cases("none", works=(0, 700, 2999, 5000), gap=gap)
        cases += self.cases("exact", lags=(50 * ms,), works=(5000,))
        for step in (-3600, 3600):
            cases += self.cases("exact", lags=(2 * ms,), works=(0, 5000), step=step)
        got = self.sweep(cases)
        wrong = []
        for c, g in zip(cases, got):
            want = (7, False, 7) if c["exit"] < c["s"] * c["f"] else (124, True, 124)
            if (g["exit"], g["timedOut"], g["batch"]) != want:
                wrong.append((c, g))
        self.assertEqual(wrong[:4], [], f"{len(wrong)} of {len(cases)} verdicts do not follow the exit instant")

    def test_r9_adversary_a1_a_wall_step_or_a_wide_pair_does_not_flip_the_verdict(self) -> None:
        # The r9 adversary pass's A1 as a sweep. The wall clock steps an hour either way just before the exit, between the exit and its stamp, or after the stamp (with no
        # stamp: before the monitor's own pair), or the stamp's pair is 10 ms or 250 ms wide. a95c4f4c held the result only between the last live look and the stamp, so a
        # step between the exit and the stamp, and a wide pair, put it on the wrong side of the bound.
        ms, cases = 10_000, []
        for step in (-3600, 3600):
            for when in ("before-exit", "before-stamp", "after-stamp"):
                cases += self.cases("exact", lags=(2 * ms, 50 * ms), works=(700, 5000), step=step, stepWhen=when)
                cases += self.cases("none", works=(700, 5000), step=step, stepWhen=when)
        for wide in (10 * ms, 250 * ms):
            cases += self.cases("exact", lags=(2 * ms, 50 * ms), works=(700, 5000), wide=wide)
        got = self.sweep(cases)
        wrong = [(c, g) for c, g in zip(cases, got) if (g["exit"], g["timedOut"]) != ((7, False) if c["exit"] < c["s"] * c["f"] else (124, True))]
        self.assertEqual(wrong[:4], [], f"{len(wrong)} of {len(cases)} verdicts do not follow the exit instant")

    WALK = r"""
$script:VT = [long]0; function Get-AgentMonotonicTicks { $script:VT }
function Add-AgentLogLine { param($Line) }
function Get-Row([int]$ProcessId, [int]$Parent) { [pscustomobject]@{ ProcessId = $ProcessId; ParentProcessId = $Parent; CreationDate = [DateTime]::new(639000000000000000 + $ProcessId, [DateTimeKind]::Utc); ExecutablePath = 'x'; CommandLine = 'x' } }
# 1 has the children 2 and 3, 2 has 4, 4 has 5; every process query costs QUERY ticks and every renew tick RENEW
$rows = @((Get-Row 2 1), (Get-Row 3 1), (Get-Row 4 2), (Get-Row 5 4))
function Get-CimInstance { [CmdletBinding()] param([Parameter(Position = 0)][string]$ClassName, [string]$Filter)
    if ($script:VT -ge $script:Bound) { $script:Late++ }
    $script:VT += $script:Query; $field, $n = $Filter -split '='; $rows | Where-Object { $_.$field -eq [int]$n } }
$out = foreach ($bound in 0..60) { foreach ($cost in @(@(1, 0), @(3, 2), @(1, 20), @(20, 1))) {
    $script:VT = [long]0; $script:Bound = $bound; $script:Late = 0; $script:LateTicks = 0; $script:Query = $cost[0]; $script:Renew = $cost[1]
    $tick = { if ($script:VT -ge $script:Bound) { $script:LateTicks++ }; $script:VT += $script:Renew }
    $found = @(Get-DescendantProcessIdentities -ParentProcessId 1 -OnEach $tick -DeadlineTicks $bound | ForEach-Object { $_.processId })
    @{ bound = $bound; late = $script:Late; lateTicks = $script:LateTicks; found = $found; end = $script:VT }
} }
$script:VT = [long]0; $script:Bound = [long]::MaxValue; $script:Query = 1
$all = @(Get-DescendantProcessIdentities -ParentProcessId 1 | ForEach-Object { $_.processId })
[Console]::Out.WriteLine((@{ got = @($out); all = $all } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r9_adversary_a3_no_query_and_no_renew_tick_of_the_monitors_walk_starts_on_a_spent_budget(self) -> None:
        # The r9 adversary pass's A3 on the REAL walk: the deadline is swept over every point of a walk of four processes, with cheap and dear queries and renew ticks. a95c4f4c
        # checked the clock before the walk only, so a renew tick or a query that crossed the bound was followed by more of them. A cleanup walk (no deadline) finds all.
        r = run_ps(["Get-DescendantProcessIdentities", "Get-ProcessIdentity", "ConvertTo-ProcessIdentity"], self.WALK)
        late = [g for g in r["got"] if g["late"] or g["lateTicks"]]
        self.assertEqual(late[:4], [], f"{len(late)} of {len(r['got'])} walks started a query or a renew tick at or after the bound")
        self.assertEqual(sorted(r["all"]), [2, 3, 4, 5])
        self.assertTrue(any(sorted(g["found"]) == [2, 3, 4, 5] for g in r["got"]) and any(not g["found"] for g in r["got"]), "the sweep crosses the end of the walk")

    def test_r9_adversary_a4_the_process_list_is_read_before_the_last_cancel_and_queue_age_checks(self) -> None:
        # The r9 adversary pass's A4: the before-launch list was read after them, so a query that took 3 s launched a job whose queue age ran out, or whose cancel arrived,
        # while it ran. The job here has 10 s of queue age left at 9 s; the query costs 0 or 3 s.
        body = VCLOCK + self.JOB + r"""
$script:Age = 0; $script:Launched = 0; $script:Expired = 0
function Get-AgentUtcNowTicks { [long]639000000000000000 }
function Get-JobMetadata { param($JobId) [pscustomobject]@{ timeoutSec = 3; maxQueueAgeSec = 10 } }
function Get-QueueAgeSeconds { param($Job, $Metadata) $script:Age }
function Get-LiveProcessKeys { $script:Age += $script:Cost; if ($script:CancelDuring) { [IO.File]::WriteAllText((Join-Path $cancel 'j-mon.cancel'), 'x') }; @{} }
function Invoke-QueueExpiredJob { param($Job, $Metadata, $QueueAgeSec, $Admission) $script:Expired++ }
function Publish-GateUnlaunchedResult { param($Job, $Metadata, $Admission, $QueueAgeSec) $script:Label = $Admission.label }
function Complete-AdmissionWaitMarker { param($JobId, $Status) }
function Exit-HeavySlot { }
function New-LeaseReleaseRecord { param($Phase, $Release) $null }
function Start-WindowlessRedirectedProcess { $script:Launched++; throw 'launched' }
function Get-ProcessIdentity { param($ProcessId) }
$out = foreach ($c in @(@(0, $false), @(3, $false), @(0, $true))) {
    $script:Age = 9; $script:Cost = $c[0]; $script:CancelDuring = $c[1]; $script:Launched = 0; $script:Expired = 0; $script:Label = ''
    $null = Invoke-QueuedJob -Job $job
    @{ launched = $script:Launched; expired = $script:Expired; label = $script:Label }
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""
        got = run_ps(["Invoke-QueuedJob", "Get-JobExitTicks"], body)["got"]
        self.assertEqual(got, [{"launched": 1, "expired": 0, "label": ""}, {"launched": 0, "expired": 1, "label": ""}, {"launched": 0, "expired": 0, "label": "cancelled-in-gate"}])

    def test_r9_a1_a_coarse_exit_time_costs_at_most_one_clock_tick_and_never_an_in_time_exit(self) -> None:
        # The known limit. Windows records the exit on the system clock, rounded down to its tick (up to 15.625 ms). So an in-time exit is never lost, and a late
        # exit can keep its code only when it fell less than one such tick past the bound (the base kept the code of every late exit it saw).
        cases = []
        for f in (10_000_000, 3_579_545):
            for coarse in (f // 1000, f // 64):
                for stamp in ("exact", "none"):
                    for off in (-2 * coarse, -coarse, -coarse // 2, -1, 0, 1, coarse // 2, coarse - 1, coarse, coarse + 1, 2 * coarse, f):
                        cases.append({"f": f, "s": self.S, "kind": "walk", "work": 5 * f, "exit": self.S * f + off, "stamp": stamp, "lag": 2 * coarse, "coarse": coarse})
        got = self.sweep(cases)
        lost = [(c, g) for c, g in zip(cases, got) if c["exit"] < c["s"] * c["f"] and (g["exit"], g["timedOut"]) != (7, False)]
        self.assertEqual(lost[:4], [], f"{len(lost)} in-time exits lost their code")
        late = [(c, g) for c, g in zip(cases, got) if c["exit"] >= c["s"] * c["f"] + c["coarse"] and (g["exit"], g["timedOut"]) != (124, True)]
        self.assertEqual(late[:4], [], f"{len(late)} exits a whole clock tick or more past the bound succeeded")

    def test_r9_a2_a3_no_wait_and_no_walk_starts_on_a_spent_budget(self) -> None:
        # sol r8 A2: the snapshot helper runs between the remainder read and the wait (2 ms with 1 ms left; swept 0 to 5 s), so the wait ended past the bound.
        # sol r8 A3: a marker retry that ends past the bound was followed by a whole new walk. Every step's cost is swept across the bound: no slice wait ends past
        # the bound and no monitor walk starts at or after it. (A walk already running at the bound still runs to its end.)
        cases = [c for c in self.cases("exact", works=(0, 1, 2, 40, 700, 999, 1000, 2998, 2999, 3000, 3001, 5000)) if c["exit"] > c["s"] * c["f"]]
        got = self.sweep(cases)
        waits = [(c, g) for c, g in zip(cases, got) if g["lateWaits"]]
        self.assertEqual(waits[:4], [], f"{len(waits)} of {len(cases)} cases waited past the bound")
        walks = [(c, g) for c, g in zip(cases, got) if g["lateWalks"]]
        self.assertEqual(walks[:4], [], f"{len(walks)} of {len(cases)} cases started a walk at or after the bound")

    REAL = JOB + r"""
# A real root process, the agent's real stamp type and the real clock; only the walk stalls, until STALL_SEC after the launch.
$null = Initialize-RenewExitStamp
if ($env:NO_STAMP) { function New-RenewExitStamp { param($Process) $null } }   # r9 (opus key3 A1c): no stamp at all, so the kernel's own exit time decides
$script:TimeoutSec = [int]$env:TIMEOUT_SEC; $script:Sw = $null
function Get-ProcessIdentity { param($ProcessId) [pscustomobject]@{ exists = $true; processId = $ProcessId } }
function Write-StartedMarkerVerified { param($Path, $Marker, $DeadlineTicks, $Frequency) $true }
function Get-DescendantProcessIdentities { param($ParentProcessId, $OnEach) if ($null -ne $OnEach) { while ($script:Sw.Elapsed.TotalSeconds -lt [double]$env:STALL_SEC) { [Threading.Thread]::Sleep(20) } } }
function Invoke-QuietLeaseRenewTick { }
function Write-AgentHeartbeat { param($Activity) }
function Stop-ProcessTree { param($RootProcessId, $RootStartUtc, $RootStartEpochMs, $RootImagePath) @() }
$script:NewProc = {
    $si = [System.Diagnostics.ProcessStartInfo]::new($env:FAKE_PY); $si.UseShellExecute = $false; $si.CreateNoWindow = $true
    foreach ($a in @('-I', '-c', "import sys, time; time.sleep($($env:CHILD_SEC)); sys.exit(7)")) { [void]$si.ArgumentList.Add($a) }
    $script:Sw = [Diagnostics.Stopwatch]::StartNew()
    [System.Diagnostics.Process]::Start($si)
}
$null = Invoke-QueuedJob -Job $job
[Console]::Out.WriteLine((@{ exit = $script:Result.exitCode; timedOut = [bool]$script:Result.timedOut } | ConvertTo-Json -Compress))
"""

    def test_r6_key3_b1_a_real_exit_during_a_stalled_walk_is_judged_by_its_own_stamp(self) -> None:
        # key3's repro on a real process: exit 7 about 1 s into a 10 s budget, a walk that returns at 11 s: the real code. The control exits at about 4 s of
        # a 2 s budget under a walk that returns at 6 s: a timeout. 82746979 published 124 for both.
        # r9: the same two with no stamp at all: Windows' own exit time decides, and af270733 published 124 for the first.
        names = CLOCK_NAMES + ["Invoke-QueuedJob", "New-RenewExitStamp", "Initialize-RenewExitStamp", "Get-AgentUtcNowTicks", "Get-JobExitTicks"]
        rows = [("10", "1", "11", ""), ("2", "4", "6", ""), ("10", "1", "11", "1"), ("2", "4", "6", "1")]
        got = side_by_side(lambda budget, child, stall, no_stamp: run_ps(names, self.REAL, timeout=90, env_extra={
            "FAKE_PY": sys.executable, "TIMEOUT_SEC": budget, "CHILD_SEC": child, "STALL_SEC": stall, "NO_STAMP": no_stamp}), rows)
        for (budget, child, _, no_stamp), want, r in zip(rows, ((7, False), (124, True)) * 2, got):
            with self.subTest(budget=budget, child=child, no_stamp=bool(no_stamp)):
                self.assertEqual((r["exit"], r["timedOut"]), want, r)

    # r7 (pass 9 A4): the agent's REAL Stop-ProcessTree, Stop-VerifiedProcessIdentities and identity match over a small virtual process table. The root is
    # pid 4242, its descendant 5001 outlives it, and 6001 is a stranger that only a walk of the EXITED root's bare pid finds.
    CLEANUP = "$realStopVerified = ${function:Stop-VerifiedProcessIdentities}; $realStopTree = ${function:Stop-ProcessTree}\n" + SWEEP[:SWEEP.index("$out = ")] + r"""
${function:Stop-VerifiedProcessIdentities} = $realStopVerified; ${function:Stop-ProcessTree} = $realStopTree
function Get-Row([int]$ProcessId) { [pscustomobject]@{ exists = $true; processId = $ProcessId; startUtc = $null; startEpochMs = $(if ($ProcessId -eq 4242) { 1 } else { 1000000 + $ProcessId }); imagePath = 'x' } }
# one identity look of the cleanup costs LOOK ticks (the launch's own look is free); a stopped process stays visible for 1 ms
function Get-ProcessIdentity { param($ProcessId)
    if ($script:VT -ge $script:StopAt) { $script:VT += $script:LookCost }
    $gone = if ($script:Stopped.ContainsKey([int]$ProcessId)) { $script:VT -ge ($script:Stopped[[int]$ProcessId] + $script:VF / 1000) } elseif ($ProcessId -eq 4242) { $script:VT -ge $script:ExitAt } else { $false }
    if ($gone) { [pscustomobject]@{ exists = $false; processId = $ProcessId; startUtc = $null; startEpochMs = $null; imagePath = $null } } else { Get-Row $ProcessId } }
function Get-DescendantProcessIdentities { param($ParentProcessId, $OnEach) if ($script:VT -ge $script:ExitAt) { Get-Row 6001 } else { Get-Row 5001 } }
function Stop-Process { [CmdletBinding()] param([int]$Id, [switch]$Force) $script:Kills.Add($Id); if (-not $script:Stopped.ContainsKey($Id)) { $script:Stopped[$Id] = $script:VT }; if ($Id -eq 4242) { $script:ExitAt = [Math]::Min($script:ExitAt, $script:VT) } }
function Open-ProcessForStop { param($ProcessId) $h = [pscustomobject]@{ Id = [int]$ProcessId; HasExited = $false }
    $h | Add-Member -MemberType ScriptMethod -Name Kill -Value { Stop-Process -Id $this.Id }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { }; $h }
# a cancel or a lease stop is decided at the first look at or after StopAt; the root exits OFF after that look
function Test-StopNow([string]$Mode) { if ($script:Mode -ne $Mode -or $script:VT -lt $script:StopAt) { return $false }; $script:ExitAt = $script:VT + $script:Off; return $true }
function Get-LeaseBatchJobStop { param($Admission, $Lease) if (Test-StopNow 'lease') { [pscustomobject]@{ reason = 'unit'; why = 'unit' } } }
function Close-LeaseBatch { param($Reason, $Why) }
$realTestPath = Get-Command Microsoft.PowerShell.Management\Test-Path
function Test-Path { param($LiteralPath, $PathType, [Parameter(Position = 0)]$Path) if ("$LiteralPath" -like '*.cancel') { return (Test-StopNow 'cancel') }; if ($LiteralPath) { & $realTestPath -LiteralPath $LiteralPath } else { & $realTestPath $Path } }
$script:TimeoutSec = 3; $script:Kind = 'none'; $script:Work = [long]0; $script:StampMode = 'exact'; $script:Lag = [long]0
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:Mode = [string]$c.mode; $script:LookCost = [long]$c.look; $script:Writes = 0; $script:Result = $null
    $script:Stopped = @{}; $script:Kills = [System.Collections.Generic.List[int]]::new()
    $script:StopAt = $script:VT + [long]$c.stop; $script:Off = [long]$c.off; $script:ExitAt = if ($script:Mode -eq 'bound') { $script:StopAt + $script:Off } else { [long]::MaxValue }
    $null = Invoke-QueuedJob -Job $job
    $out.Add(@{ exit = $script:Result.exitCode; timedOut = [bool]$script:Result.timedOut; kills = @($script:Kills); reported = @($script:Result.killedProcessIds) })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r7_pass9_a4_tracked_descendants_are_stopped_even_when_the_root_exits_during_the_cleanup(self) -> None:
        # pass 9 A4's input as a sweep: the monitor decides to stop a job whose root is live (its bound, a cancel, or its batch lease's stop), and the root
        # exits OFF after that decision (1 tick to never), before or after the cleanup's own identity look (each costs LOOK). The descendant the monitor
        # tracked is always stopped, each pid is reported once, and a stranger found only under the exited root's bare pid is never touched.
        # 6be54cde stopped nothing when the root was gone at that look.
        cases = [{"f": f, "mode": mode, "stop": (3 if mode == "bound" else 1) * f, "off": off, "look": look * f // 1000}
                 for f in (10_000_000, 3_579_545) for mode in ("bound", "cancel", "lease")
                 for off in (1, f // 10_000, f // 1000, f // 100, f // 20, 60 * f) for look in (0, 1, 9, 100)]
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(["Invoke-QueuedJob", "Get-JobExitTicks", "Stop-ProcessTree", "Stop-VerifiedProcessIdentities", "Stop-IdentifiedProcess", "Test-ProcessIdentityMatch",
                          "Test-EpochMillisClose"], self.CLEANUP,
                         timeout=300, env_extra={"CASES_FILE": str(cf)})["got"]
        self.assertEqual(len(got), len(cases))
        for c, g in zip(cases, got):
            self.assertEqual((g["exit"], g["timedOut"]), {"bound": (124, True), "cancel": (130, False), "lease": (124, False)}[c["mode"]], (c, g))
            self.assertNotIn(6001, g["kills"], (c, g))
            self.assertEqual(len(g["reported"]), len(set(g["reported"])), (c, g))
        left = [(c, g) for c, g in zip(cases, got) if 5001 not in g["kills"] or 5001 not in g["reported"]]
        self.assertEqual(left[:4], [], f"{len(left)} of {len(cases)} stops left the tracked descendant running")

    REUSED = r"""
function Get-ProcessIdentity { param($ProcessId) [pscustomobject]@{ exists = $true; processId = $ProcessId; startUtc = $null; startEpochMs = [long]1797940800000 + $(if ($ProcessId -eq 5001) { $script:Delta } else { 0 }); imagePath = 'x' } }
function Get-DescendantProcessIdentities { param($ParentProcessId, $OnEach) $script:Tracked }
function Stop-Process { [CmdletBinding()] param([int]$Id, [switch]$Force) $script:Kills.Add($Id) }
function Open-ProcessForStop { param($ProcessId) $h = [pscustomobject]@{ Id = [int]$ProcessId; HasExited = $false }
    $h | Add-Member -MemberType ScriptMethod -Name Kill -Value { $script:Kills.Add($this.Id) }; $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { }; $h }
$script:Tracked = [pscustomobject]@{ exists = $true; processId = 5001; startUtc = $null; startEpochMs = [long]1797940800000; imagePath = 'x' }
$out = [System.Collections.Generic.List[object]]::new()
foreach ($d in @($env:DELTAS -split ',')) {
    $script:Delta = [long]$d; $script:Kills = [System.Collections.Generic.List[int]]::new(); $reported = @(Stop-VerifiedProcessIdentities -Identities @($script:Tracked)); $a = @($script:Kills)
    $script:Kills = [System.Collections.Generic.List[int]]::new(); $null = Stop-ProcessTree -RootProcessId 4242 -RootStartEpochMs 1797940800000 -RootImagePath 'x'; $out.Add(@{ tracked = $a; reported = $reported; tree = @($script:Kills) })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r7_pass10_a3_a_descendant_pid_reused_before_the_cleanups_look_is_not_stopped(self) -> None:
        # pass 10 A3's input as a sweep: between the walk that saw descendant 5001 and the cleanup's look, its pid went to another process of the same image,
        # DELTA ms younger (or older). Both readings come from the same source, so only an equal start is the same process. The 2 s tolerance (a marker's
        # contract, unchanged for the root) let the cleanup stop a process that started up to 2 s after the descendant it replaced.
        deltas = [-2001, -2000, -1, 0, 1, 15, 1500, 2000, 2001, 60_000]
        got = run_ps(["Stop-ProcessTree", "Stop-VerifiedProcessIdentities", "Stop-IdentifiedProcess", "Test-ProcessIdentityMatch", "Test-EpochMillisClose"], self.REUSED,
                     env_extra={"DELTAS": ",".join(map(str, deltas))})["got"]
        self.assertEqual([(d, g["tracked"], g["reported"], g["tree"]) for d, g in zip(deltas, got)],
                         [(d, [5001] if d == 0 else [], [5001] if d == 0 else [], [5001, 4242] if d == 0 else [4242]) for d in deltas])

    # r9 (opus key3 A4): a virtual process TABLE behind the agent's REAL identity read, walk and stops. Each row is one process: its pid, its recorded parent pid and
    # its start. A pid can pass to another process; Windows never gives it away while someone holds a handle to its last owner (PINS).
    PROCS = r"""
function New-Proc([string]$Name, [int]$ProcessId, [int]$Parent, [long]$StartMs, [bool]$Alive = $true) { $r = [pscustomobject]@{ name = $Name; pid = $ProcessId; parent = $Parent; start = $StartMs; alive = $Alive }; $script:Table.Add($r); $r }
function Test-ProcAlive($Row) { $Row.alive }
function Get-ProcAt([int]$ProcessId) { $script:Table | Where-Object { $_.pid -eq $ProcessId -and (Test-ProcAlive $_) } | Select-Object -First 1 }
# after the SwapAfter-th process query, child 5001 exits and its pid goes to the stranger F (whose own child is G), at once or when the last handle to it closes
function Invoke-Swap { $script:Swapped = $true; $script:Own.alive = $false; if ([int]$script:Pins[5001] -eq 0) { $script:F.alive = $true; $script:G.alive = $true } }
function Get-CimInstance { [CmdletBinding()] param([Parameter(Position = 0)][string]$ClassName, [string]$Filter, [string[]]$Property)
    $rows = @($script:Table | Where-Object { Test-ProcAlive $_ })
    if ($Filter -match '^ProcessId=(\d+)$') { $n = [int]$Matches[1]; $rows = @($rows | Where-Object { $_.pid -eq $n }) }
    elseif ($Filter -match '^ParentProcessId=(\d+)$') { $n = [int]$Matches[1]; $rows = @($rows | Where-Object { $_.parent -eq $n }) }
    elseif ($Filter) { throw "unexpected filter $Filter" }
    $out = @($rows | ForEach-Object { [pscustomobject]@{ ProcessId = $_.pid; ParentProcessId = $_.parent; CreationDate = $(if (-not $script:NoStart) { [DateTimeOffset]::FromUnixTimeMilliseconds($_.start).UtcDateTime }); ExecutablePath = 'x'; CommandLine = 'x' } })
    $script:Queries++
    if (-not $script:Swapped -and $script:Queries -eq $script:SwapAfter) { Invoke-Swap }
    $out }
function Stop-Row($Row) { $script:Kills.Add($Row.name); $Row.alive = $false }
function Stop-Process { [CmdletBinding()] param([int]$Id, [switch]$Force) $r = Get-ProcAt $Id; if ($null -eq $r) { throw 'no such process' }; Stop-Row $r }
function Open-ProcessForStop { param($ProcessId)
    $r = Get-ProcAt $ProcessId; if ($null -eq $r) { return $null }
    $script:Pins[[int]$ProcessId] = 1 + [int]$script:Pins[[int]$ProcessId]
    $h = [pscustomobject]@{ Row = $r; StartTime = [DateTimeOffset]::FromUnixTimeMilliseconds($r.start).LocalDateTime }
    $h | Add-Member -MemberType ScriptProperty -Name HasExited -Value { -not (Test-ProcAlive $this.Row) }
    $h | Add-Member -MemberType ScriptMethod -Name Kill -Value { Stop-Row $this.Row }
    $h | Add-Member -MemberType ScriptMethod -Name Dispose -Value { $script:Pins[$this.Row.pid]--; if ($script:Swapped -and $this.Row.pid -eq 5001 -and $script:Pins[5001] -eq 0 -and -not $script:F.alive) { $script:F.alive = $true; $script:G.alive = $true } }
    $h }
"""
    PROC_NAMES = ["Get-ProcessIdentity", "ConvertTo-ProcessIdentity", "Get-DescendantProcessIdentities", "Stop-ProcessTree", "Stop-VerifiedProcessIdentities",
                  "Stop-IdentifiedProcess", "Test-ProcessIdentityMatch", "Test-EpochMillisClose"]
    SWAP = PROCS + r"""
$out = [System.Collections.Generic.List[object]]::new()
foreach ($path in @('tracked', 'tree')) { foreach ($k in 0..14) {
    $script:Table = [System.Collections.Generic.List[object]]::new(); $script:Kills = [System.Collections.Generic.List[string]]::new(); $script:Pins = @{}; $script:Queries = 0; $script:Swapped = $false; $script:SwapAfter = $k
    $null = New-Proc 'root' 4242 1 1797940800000; $script:Own = New-Proc 'own' 5001 4242 1797940801000; $null = New-Proc 'grandchild' 5003 5001 1797940802000
    $script:F = New-Proc 'F' 5001 999 1797940801001 $false; $script:G = New-Proc 'G' 5009 5001 1797940803000 $false
    $row = [pscustomobject]@{ exists = $true; processId = 5001; startUtc = $null; startEpochMs = [long]1797940801000; imagePath = 'x' }
    if ($k -eq 0) { Invoke-Swap }
    $reported = @(if ($path -eq 'tracked') { Stop-VerifiedProcessIdentities -Identities @($row) } else { Stop-ProcessTree -RootProcessId 4242 -RootStartEpochMs 1797940800000 -RootImagePath 'x' })
    $out.Add(@{ path = $path; k = $k; swapped = $script:Swapped; kills = @($script:Kills); reported = $reported; pinned = [int]$script:Pins[5001] })
} }
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r9_a4_a_pid_that_changes_hands_at_any_point_of_a_stop_costs_no_stranger_its_life(self) -> None:
        # opus key3 A4a and A4c as a sweep: child 5001 exits and its pid goes to a stranger F (with a child G of its own) after the k-th process query of a stop: before
        # it, between the listing and the re-read, inside the walk, and between the identity look and the stop. F and G are never stopped, and a pid is
        # reported only when the job's own process was the one stopped. af270733 stopped F after k = 1 (tracked), and inside the walk and before the stop (tree).
        got = run_ps(self.PROC_NAMES, self.SWAP)["got"]
        self.assertEqual(len(got), 30)
        pid = {"root": 4242, "own": 5001, "grandchild": 5003}
        bad = [g for g in got if {"F", "G"} & set(g["kills"])]
        self.assertEqual(bad[:4], [], f"{len(bad)} of {len(got)} points stopped a stranger")
        for g in got:
            self.assertEqual(sorted(g["reported"]), sorted(pid[n] for n in g["kills"]), g)
            self.assertEqual(g["pinned"], 0, f"a handle was left open: {g}")
            if g["path"] == "tree":
                self.assertIn("root", g["kills"], g)
            if not g["swapped"]:
                self.assertEqual(sorted(g["kills"]), ["own"] if g["path"] == "tracked" else ["grandchild", "own", "root"], g)
        self.assertTrue(any(g["swapped"] for g in got if g["path"] == "tracked" and g["k"]) and any(not g["swapped"] for g in got), "the sweep crosses the end of each stop")

    NO_START = PROCS + r"""
$script:NoStart = $true
$out = foreach ($case in @('own', 'reused')) {
    $script:Table = [System.Collections.Generic.List[object]]::new(); $script:Kills = [System.Collections.Generic.List[string]]::new(); $script:Pins = @{}; $script:Swapped = $true
    $script:F = [pscustomobject]@{ alive = $true }
    $null = New-Proc 'root' 4242 1 1797940800000; $own = New-Proc 'own' 5001 4242 1797940801000
    $tracked = @(Get-DescendantProcessIdentities -ParentProcessId 4242)
    if ($case -eq 'reused') { $own.alive = $false; $null = New-Proc 'F' 5001 999 1797940801001 }
    $reported = @(Stop-VerifiedProcessIdentities -Identities $tracked) + @(Stop-ProcessTree -RootProcessId 4242 -RootImagePath 'x')
    @{ case = $case; start = $tracked[0].startEpochMs; kills = @($script:Kills); reported = $reported; pinned = [int]$script:Pins[5001] + [int]$script:Pins[4242] }
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r9_adversary_a5_a_process_listed_without_a_creation_time_is_stopped_by_the_start_its_handle_gives(self) -> None:
        # The r9 adversary pass's A5: every Win32_Process row comes back with no creation time. a95c4f4c never stopped such a process, so a child holding the job's output
        # pipe stayed alive. Its start is read through a held handle, so the job's own child and its root are stopped, and a process that took the child's pid is not.
        got = run_ps(self.PROC_NAMES, self.NO_START)["got"]
        self.assertEqual(got, [{"case": "own", "start": 1797940801000, "kills": ["own", "root"], "reported": [5001, 4242], "pinned": 0},
                               {"case": "reused", "start": 1797940801000, "kills": ["root"], "reported": [4242], "pinned": 0}])

    # r9 (opus key3 A4b): the REAL monitor over the table. 5001 is a stranger that was alive before the launch and records parent 4242, the pid the job's root then gets.
    STALE = ("$real = @{}; foreach ($n in @(" + ", ".join(f"'{n}'" for n in PROC_NAMES + ["Get-LiveProcessKeys"]) + ")) { $f = Get-Item \"function:$n\" -ErrorAction SilentlyContinue; if ($f) { $real[$n] = $f.ScriptBlock } }\n"
             + CLEANUP[CLEANUP.index("$script:VT = [long]0; $script:VF"):CLEANUP.index("$out = ")] + r"""
foreach ($n in $real.Keys) { Set-Item "function:$n" $real[$n] }
""" + PROCS + r"""
function Test-ProcAlive($Row) { if ($Row.pid -eq 4242) { $script:Launched -and $Row.alive -and $script:VT -lt $script:ExitAt } else { $Row.alive } }
function Stop-Row($Row) { $script:Kills.Add($Row.name); $Row.alive = $false; if ($Row.pid -eq 4242) { $script:ExitAt = [Math]::Min($script:ExitAt, $script:VT) } }
$realCim = ${function:Get-CimInstance}
function Get-CimInstance { [CmdletBinding()] param([Parameter(Position = 0)][string]$ClassName, [string]$Filter, [string[]]$Property) if (-not $script:Launched -and $script:CimDown) { throw 'the process table is unreadable' }; & $realCim -Filter $Filter }
$newRoot = $script:NewProc
$script:NewProc = { $script:Launched = $true; $null = New-Proc 'own' 5002 4242 1797940801000; $null = New-Proc 'grandchild' 5003 5002 1797940802000; $null = New-Proc 'stranger-late-child' 5005 5001 1797940802500; & $newRoot }
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:Mode = [string]$c.mode; $script:LookCost = 0; $script:Writes = 0; $script:Result = $null; $script:CimDown = [bool]$c.cimDown
    $script:Table = [System.Collections.Generic.List[object]]::new(); $script:Kills = [System.Collections.Generic.List[string]]::new(); $script:Pins = @{}; $script:Queries = 0; $script:Swapped = $false; $script:SwapAfter = -1; $script:Launched = $false
    $null = New-Proc 'root' 4242 1 1; $null = New-Proc 'stranger' 5001 4242 1797000000000; $null = New-Proc 'stranger-child' 5004 5001 1797000001000
    $script:StopAt = $script:VT + [long]$c.stop; $script:Off = [long]$c.off; $script:ExitAt = if ($script:Mode -in @('bound', 'exit')) { $script:StopAt + $script:Off } else { [long]::MaxValue }
    $null = Invoke-QueuedJob -Job $job
    $out.Add(@{ exit = $script:Result.exitCode; kills = @($script:Kills); reported = @($script:Result.killedProcessIds) })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
""")

    def run_stale(self, cases: list[dict]) -> list[dict]:
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(["Invoke-QueuedJob", "Get-JobExitTicks", "Get-LiveProcessKeys"] + self.PROC_NAMES, self.STALE, timeout=300, env_extra={"CASES_FILE": str(cf)})["got"]
        self.assertEqual(len(got), len(cases))
        return got

    def test_r9_a4_a_process_alive_before_the_launch_is_never_taken_for_the_jobs_own(self) -> None:
        # A4b as a sweep: every way a job ends (its bound, a cancel, its batch lease's stop, its own exit), the root exiting OFF after the decision (1 tick to never). The
        # stranger that records the root's pid as its parent, its older child and the child it starts during the job are never stopped; the job's own child and
        # grandchild always are. af270733 tracked the stranger at the first walk and stopped it on every one of these paths.
        cases = [{"f": f, "mode": mode, "stop": {"bound": 3, "exit": 2}.get(mode, 1) * f, "off": off}
                 for f in (10_000_000, 3_579_545) for mode in ("bound", "cancel", "lease", "exit") for off in ((0,) if mode == "exit" else (1, f // 100, 60 * f))]
        got = self.run_stale(cases)
        bad = [(c, g) for c, g in zip(cases, got) if any(n.startswith("stranger") for n in g["kills"])]
        self.assertEqual(bad[:4], [], f"{len(bad)} of {len(cases)} jobs stopped a process that was alive before the launch")
        for c, g in zip(cases, got):
            self.assertEqual(g["exit"], {"bound": 124, "cancel": 130, "lease": 124, "exit": 7}[c["mode"]], (c, g))
            self.assertTrue({"own", "grandchild"} <= set(g["kills"]) and {5002, 5003} <= set(g["reported"]), (c, g))

    def test_r9_a4_an_unreadable_process_table_at_launch_adds_no_stop_the_base_did_not_have(self) -> None:
        # With no list of what was alive before the launch, a tracked process cannot be told from a stranger. The stops this card added (tracked descendants after a
        # cancel, a lease stop or a timeout whose root has already gone) then do not run, so nothing is stopped there, as on the base; the job still runs.
        cases = [{"f": 10_000_000, "mode": mode, "stop": (3 if mode == "bound" else 1) * 10_000_000, "off": 0, "cimDown": True} for mode in ("cancel", "lease")]
        # The control: a root the monitor saw exit, exactly at the bound. The base cleaned up after such an exit, so this does too (124 instead of the base's own code).
        cases.append({"f": 10_000_000, "mode": "bound", "stop": 30_000_000, "off": 0, "cimDown": True})
        *stopped, seen = self.run_stale(cases)
        for c, g in zip(cases, stopped):
            self.assertEqual((g["exit"], g["kills"]), ({"cancel": 130, "lease": 124}[c["mode"]], []), (c, g))
        self.assertEqual(seen["exit"], 124, seen)
        self.assertLessEqual({"own", "grandchild"}, set(seen["kills"]), seen)

    REAL_STOP = r"""
$kids = @(1, 2 | ForEach-Object { $si = [System.Diagnostics.ProcessStartInfo]::new($env:FAKE_PY); $si.UseShellExecute = $false; $si.CreateNoWindow = $true
    foreach ($a in @('-I', '-c', 'import time; time.sleep(60)')) { [void]$si.ArgumentList.Add($a) }; [System.Diagnostics.Process]::Start($si) })
try {
    $rows = @($kids | ForEach-Object { Get-ProcessIdentity -ProcessId $_.Id })
    $keys = Get-LiveProcessKeys
    $known = @($rows | Where-Object { $keys.ContainsKey("$($_.processId):$($_.startEpochMs)") }).Count
    $rows[1].startEpochMs = $rows[1].startEpochMs - 1
    $reported = @(Stop-VerifiedProcessIdentities -Identities $rows)
    $first = $kids[0].WaitForExit(10000); $second = $kids[1].HasExited
    [Console]::Out.WriteLine((@{ known = $known; reportedFirstOnly = ($reported.Count -eq 1 -and $reported[0] -eq $kids[0].Id); firstExited = $first; secondExited = $second; again = @(Stop-VerifiedProcessIdentities -Identities @($rows[0])).Count } | ConvertTo-Json -Compress))
}
finally { foreach ($k in $kids) { try { $k.Kill() } catch { }; $k.Dispose() } }
"""

    def test_r9_a4_the_real_handle_stop_ends_the_verified_process_only(self) -> None:
        # The real helpers on two real child processes: the one whose recorded start matches is stopped through its handle and reported; the one recorded 1 ms off is
        # left running; a process already gone is not reported again; and both are in the before-launch list under the key the walk looks up.
        r = run_ps(self.PROC_NAMES + ["Get-LiveProcessKeys", "Open-ProcessForStop"], self.REAL_STOP, env_extra={"FAKE_PY": sys.executable})
        self.assertEqual(r, {"known": 2, "reportedFirstOnly": True, "firstExited": True, "secondExited": False, "again": 0})

    # r7 (pass 10 A1): the agent's REAL launch helper and stamp type on a real job process; the helper stalls after the process exists, in its pipe setup.
    LAUNCH_STALL = "$realStart = ${function:Start-WindowlessRedirectedProcess}.ToString()\n" + REAL[:REAL.index("$script:NewProc = {")] + r"""
$psExe = (Get-Command pwsh).Source; $job.FullName = Join-Path $Root 'j-mon.job.ps1'
[IO.File]::WriteAllText($job.FullName, "[Threading.Thread]::Sleep([int](1000 * $($env:CHILD_SEC))); exit 7")
$pipe = 'OutCopy = $process.StandardOutput.BaseStream.CopyToAsync($outStream)'
if (-not $realStart.Contains($pipe)) { throw 'the launch helper no longer has the pipe setup this case stalls' }
${function:Start-WindowlessRedirectedProcess} = [scriptblock]::Create($realStart.Replace($pipe, 'OutCopy = $([Threading.Thread]::Sleep([int](1000 * [double]$env:STALL_SEC)); $process.StandardOutput.BaseStream.CopyToAsync($outStream))'))
$script:Sw = [Diagnostics.Stopwatch]::StartNew()
$null = Invoke-QueuedJob -Job $job
[Console]::Out.WriteLine((@{ exit = $script:Result.exitCode; timedOut = [bool]$script:Result.timedOut; elapsedSec = $script:Sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""

    def test_r7_pass10_a1_an_exit_during_a_stalled_launch_helper_is_judged_by_its_own_stamp(self) -> None:
        # pass 10 A1's input, scaled: the job exits 7 well inside a 10 s budget while the launch helper is still setting up the pipes; the helper returns at
        # about 13 s: the real code. The control exits at 5 s or later of a 3 s budget under a helper that returns at 8 s: a timeout. 6be54cde attached the
        # stamp only after the helper returned, so it published 124 for both.
        names = CLOCK_NAMES + ["Invoke-QueuedJob", "New-RenewExitStamp", "Initialize-RenewExitStamp", "Get-AgentUtcNowTicks", "Get-JobExitTicks", "Start-WindowlessRedirectedProcess",
                               "Stop-ProcessAfterStartFailure"]
        rows = [("10", "0.2", "13"), ("3", "5", "8")]
        got = side_by_side(lambda budget, child, stall: run_ps(names, self.LAUNCH_STALL, timeout=90, env_extra={
            "TIMEOUT_SEC": budget, "CHILD_SEC": child, "STALL_SEC": stall}), rows)
        for (budget, child, stall), want, r in zip(rows, ((7, False), (124, True)), got):
            with self.subTest(budget=budget, child=child):
                self.assertGreater(r["elapsedSec"], float(stall) - 0.1, r)
                self.assertEqual((r["exit"], r["timedOut"]), want, r)


@unittest.skipUnless(PWSH and sys.platform == "win32", "needs Windows pwsh")
class DeadlineReachTests(unittest.TestCase):
    """r6 (sol r5 B1-B3): the caller's deadline reaches the rename retries, the heartbeat retries and the status answer's drain, and an adopt anchor counts
    only on the host that wrote it."""

    # The agent's real marker write on a virtual clock: a real reader (no delete sharing) denies the replacing rename until the Nth retry sleep.
    RENAME = VCLOCK + r"""
$script:OwnMarkerWriteIds = [System.Collections.Generic.HashSet[string]]::new(); $script:OwnPendingMarkerTmp = @{}
$dir = $env:MLV_CASE_DIR
function Start-Sleep { param([int]$Milliseconds, [int]$Seconds)
    $script:Sleeps.Add(@{ at = $script:VT; ms = $Milliseconds }); $script:VT += [long][Math]::Ceiling($Milliseconds * [double]$script:VF / 1000.0)
    if ($script:Sleeps.Count -eq $script:Release -and $null -ne $script:Reader) { $script:Reader.Dispose(); $script:Reader = $null } }
# the tmp write costs WRITE ticks
function Set-Content { [CmdletBinding()] param([Parameter(ValueFromPipeline = $true)]$InputObject, $Encoding, $LiteralPath) process { $script:VT += $script:WriteTicks; [IO.File]::WriteAllText($LiteralPath, [string]$InputObject) } }
$out = [System.Collections.Generic.List[object]]::new(); $n = 0
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    $n++; $path = Join-Path $dir "m$n.json"; [IO.File]::WriteAllText($path, '{"writeId":"old"}')
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:WriteTicks = [long]$c.write; $script:Release = [int]$c.release; $script:Sleeps = [System.Collections.Generic.List[object]]::new()
    $script:Reader = if ($script:Release -ne 0) { [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite') } else { $null }
    $deadline = $script:VT + [long]$c.left
    $marker = [pscustomobject]@{ phase = 'launched' }
    try { $ok = if ($c.capped) { Write-StartedMarkerVerified -Path $path -Marker $marker -DeadlineTicks $deadline -Frequency $script:VF } else { Write-StartedMarkerVerified -Path $path -Marker $marker } }
    finally { if ($null -ne $script:Reader) { $script:Reader.Dispose(); $script:Reader = $null } }
    $landed = ([IO.File]::ReadAllText($path) -notmatch '"old"')
    $out.Add(@{ ok = [bool]$ok; landed = $landed; at = $script:VT; deadline = $deadline; sleeps = @($script:Sleeps); tmps = @(Get-ChildItem -LiteralPath $dir -Filter "m$n.json.*.tmp").Count })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 5))
"""
    RENAME_NAMES = ["Write-StartedMarkerVerified", "Write-JsonFileAtomic", "Move-FileChecked", "Read-JsonFile", "Set-OwnPendingMarkerTmp", "Clear-OwnPendingMarkerTmp"]

    def test_r6_sol_b1_no_rename_starts_at_or_after_the_job_deadline(self) -> None:
        # sol's inputs (50 ms left, one or two sharing violations) as a sweep: 0 to 1000 ms left across the 100 ms retry edges, the reader letting go after the
        # 0th to 3rd retry sleep or never, the tmp write costing 0 or 60 ms. A rename that landed, landed before the deadline; no retry sleep ends past it;
        # a write that did not land keeps its tmp as the record. 82746979 landed one at 100 and 200 ms with 50 ms left.
        cases = [{"capped": True, "f": f, "left": left * f // 1000, "release": rel, "write": w * f // 1000}
                 for f in (10_000_000, 3_579_545) for left in (0, 1, 50, 99, 100, 101, 150, 200, 201, 250, 1000) for rel in (0, 1, 2, 3, -1) for w in (0, 60)]
        # no deadline: today's retries exactly (ten attempts of three renames, a sleep after each: 30), and a reader that lets go is still outlasted
        cases += [{"capped": False, "f": 10_000_000, "left": 0, "release": rel, "write": 0} for rel in (-1, 0, 2)]
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(self.RENAME_NAMES, self.RENAME, timeout=300, env_extra={"CASES_FILE": str(cf), "MLV_SWAP_CLOCK": "1"})["got"]
        self.assertEqual(len(got), len(cases))
        bad = []
        for c, g in zip(cases, got):
            if not c["capped"]:
                continue
            self.assertEqual(g["ok"], g["landed"], (c, g))
            if g["landed"] and g["at"] >= g["deadline"]:
                bad.append(("landed at or after the deadline", c, g["at"] - g["deadline"]))
            bad += [("a retry sleep ends past the deadline", c, s) for s in g["sleeps"] if Fraction(s["at"]) + Fraction(s["ms"] * c["f"], 1000) > g["deadline"]]
            if c["release"] == 0 and c["write"] < c["left"]:
                self.assertTrue(g["landed"], f"a free marker with budget left was not written: {c} {g}")
            if not g["landed"] and c["left"] > 0:
                self.assertEqual(g["tmps"], 1, f"the unrenamed write's tmp is its record: {c} {g}")
        self.assertEqual(bad[:4], [], f"{len(bad)} violations in {len(cases)} cases")
        free = [(g["landed"], len(g["sleeps"])) for c, g in zip(cases, got) if not c["capped"]]
        self.assertEqual(free, [(False, 30), (True, 0), (True, 2)], "a caller with no deadline keeps its retries")

    HEARTBEAT = VCLOCK + r"""
$heartbeat = Join-Path $env:MLV_CASE_DIR 'agent.heartbeat'; $script:HeartbeatGeneration = 0; $script:AgentProcessStartUtc = 'x'; $script:AgentImagePath = 'x'
$script:LastHeartbeatWriteWarningTicks = $null
function Start-Sleep { param([int]$Milliseconds, [int]$Seconds) $script:Sleeps.Add(@{ at = $script:VT; ms = $Milliseconds }); $script:VT += [long][Math]::Ceiling($Milliseconds * [double]$script:VF / 1000.0) }
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    [IO.File]::WriteAllText($heartbeat, 'old')
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:Sleeps = [System.Collections.Generic.List[object]]::new()
    $deadline = $script:VT + [long]$c.left
    $held = if ($c.held) { [IO.File]::Open($heartbeat, 'Open', 'Read', 'None') } else { $null }
    try { if ($c.capped) { Write-AgentHeartbeat -Activity 'unit' -DeadlineTicks $deadline -Frequency $script:VF } else { Write-AgentHeartbeat -Activity 'unit' } }
    finally { if ($null -ne $held) { $held.Dispose() } }
    $out.Add(@{ deadline = $deadline; sleeps = @($script:Sleeps); written = ([IO.File]::ReadAllText($heartbeat) -like 'alive*') })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 5))
"""

    def test_r6_sol_b3_heartbeat_retries_stay_inside_the_callers_bound(self) -> None:
        # sol's input (0.5 ms left, the heartbeat file held) as a sweep over the budget left, across every 125 ms retry edge. No retry sleep ends past the bound,
        # a free file with budget left is written, and a caller with no bound keeps its seven sleeps. 82746979 slept 7 x 125 ms whatever was left.
        cases = [{"capped": True, "held": held, "f": f, "left": us * f // 1_000_000} for f in (10_000_000, 3_579_545) for held in (True, False)
                 for us in (0, 500, 1000, 124_000, 125_000, 126_000, 250_000, 874_000, 875_000, 876_000, 30_000_000)]
        cases += [{"capped": False, "held": True, "f": 10_000_000, "left": 0}, {"capped": False, "held": False, "f": 10_000_000, "left": 0}]
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(["Write-AgentHeartbeat", "Write-AsciiFileWithRetry"], self.HEARTBEAT, timeout=120, env_extra={"CASES_FILE": str(cf)})["got"]
        self.assertEqual(len(got), len(cases))
        late = [(c, s) for c, g in zip(cases, got) if c["capped"] for s in g["sleeps"] if Fraction(s["at"]) + Fraction(s["ms"] * c["f"], 1000) > g["deadline"]]
        self.assertEqual(late[:4], [], f"{len(late)} heartbeat retry sleeps end past the bound")
        for c, g in zip(cases, got):
            if not c["held"]:
                self.assertEqual(g["written"], not c["capped"] or c["left"] > 0, (c, g))
        self.assertEqual([len(g["sleeps"]) for g in got[-2:]], [7, 0])

    # Invoke-HeavySlotStatus on real processes; the clock reads SPENT seconds into the bound plus real time (0 at the start tick).
    DRAIN = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:MLV_CASE_DIR; $HeavySlotFeed = $env:MLV_CASE_DIR
$script:Beats = 0; $script:Uncapped = 0
function Write-AgentHeartbeat { param([string]$Activity = '', $DeadlineTicks, $Frequency) $script:Beats++; if ($null -eq $DeadlineTicks -or $Frequency -ne 10000000) { $script:Uncapped++ } }
$script:TickReads = 0; $script:Real = [Diagnostics.Stopwatch]::StartNew()
function Get-AgentMonotonicFrequency { return [long]10000000 }
function Get-AgentMonotonicTicks { $script:TickReads++; if ($script:TickReads -eq 1) { return [long]0 }; return [long]([double]$env:SPENT * 10000000) + [long]($script:Real.Elapsed.TotalSeconds * 10000000) }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-HeavySlotStatus
[Console]::Out.WriteLine((@{ ok = [bool]$r.ok; error = $r.error; lines = @($r.lines); elapsedSec = $sw.Elapsed.TotalSeconds; beats = $script:Beats; uncapped = $script:Uncapped } | ConvertTo-Json -Compress))
"""

    def run_drain(self, spent: float, hold_sec: int, pipe: str, rc: int = 0) -> dict:
        # the root prints its answer and exits at once; a child it started keeps the named pipe open for HOLD seconds
        other = "stderr" if pipe == "stdout" else "stdout"
        script = ("import subprocess, sys\nprint('slot 1: free', flush=True)\n"
                  f"subprocess.Popen([sys.executable, '-I', '-c', 'import time; time.sleep({hold_sec})'], {pipe}=sys.{pipe}, {other}=subprocess.DEVNULL, stdin=subprocess.DEVNULL)\n"
                  f"sys.exit({rc})\n")
        with tempfile.TemporaryDirectory() as d:
            fake = Path(d) / "fake_heavy_slot.py"
            fake.write_text(script, encoding="utf-8")
            return run_ps(["Resolve-HeavySlotPython", "Invoke-HeavySlotStatus"], self.DRAIN, timeout=90,
                          env_extra={"FAKE_PY": sys.executable, "FAKE_SCRIPT": str(fake), "SPENT": str(spent)})

    def test_r6_sol_b3_an_answer_complete_only_after_the_bound_is_unknown(self) -> None:
        # sol's input, scaled: the root exits in time, a child holds its stdout open 12 s; the bound falls 0, 2 or 4 s in. It is the typed timeout at the bound.
        # 82746979 blocked on the drain and returned ok=true at 12 s.
        points = (26.0, 28.0, 30.0)
        for spent, r in zip(points, side_by_side(self.run_drain, [(spent, 12, "stdout") for spent in points])):
            with self.subTest(spent=spent):
                self.assertEqual((r["ok"], r["error"]), (False, "status timed out after 30 s"), r)
                self.assertLess(r["elapsedSec"], 30.0 - spent + 5.0, r)
                self.assertEqual(r["uncapped"], 0, "a probe heartbeat ran without the bound")

    def test_r6_sol_b3_controls_an_answer_complete_inside_the_bound_stands(self) -> None:
        # a stdout held 6 s of the 30 s is an answer (with a heartbeat between the slices); a stderr held open delays neither a good answer nor a refusal's code
        r, good, refused = side_by_side(self.run_drain, [(0.0, 6, "stdout"), (0.0, 12, "stderr"), (0.0, 12, "stderr", 3)])
        self.assertEqual((r["ok"], r["lines"]), (True, ["slot 1: free"]), r)
        self.assertGreaterEqual(r["beats"], 1, r)
        r = good
        self.assertEqual((r["ok"], r["lines"]), (True, ["slot 1: free"]), r)
        self.assertLess(r["elapsedSec"], 9.0, r)
        r = refused
        self.assertFalse(r["ok"], r)
        self.assertTrue(r["error"].startswith("status exit 3: "), r)
        self.assertLess(r["elapsedSec"], 10.0, r)

    def test_r6_sol_b2_an_anchor_from_another_host_is_refused(self) -> None:
        # sol's input, scaled: a matching child, 3 s budget, this boot's frequency, an in-range tick 10 s old, and the marker's host. Another host's name (or one
        # that cannot be read as a name) refuses the tick, for startMonoTicks and for launchingMonoTicks: the wait is toward the stored instant (killed at ~3 s).
        # 82746979 took the tick and killed the child at once. This host's name, in any case, keeps the anchor (killed at once: 10 s > 3 s). r9 (sol r8 A6): a
        # marker that names NO host proves nothing about whose tick it holds, so it is refused too; af270733 took it as this host's.
        run = WallStepBehaviourTests("run_adopt").run_adopt
        this = os.environ["COMPUTERNAME"]
        rows = [("OTHER-HOST", "", True), ("OTHER-HOST", "1", True), ("<empty>", "", True), ("<null>", "", True), (this, "", False), (this.lower(), "1", False),
                ("<absent>", "", True), ("<absent>", "1", True)]
        got = side_by_side(lambda host, no_start, _: run("3", "0", "1", MARKER_HOST=host, OLD_START="1", LAUNCHING_OLD="1", NO_START=no_start), rows)
        for (host, no_start, refused), r in zip(rows, got):
            with self.subTest(host="this" if host.upper() == this.upper() else host, launching=bool(no_start)):
                self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
                if refused:
                    self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a tick from another host's clock was taken as an anchor: {r}")
                    self.assertLess(r["killedAtSec"], 4.2, r)
                else:
                    self.assertLess(r["killedAtSec"], 1.0, f"this host's own anchor was not used: {r}")

    def test_r7_an_anchor_from_another_boot_is_refused(self) -> None:
        # r6's reboot row and pass 10 A4, scaled: a tick means something only in the boot that read it, and after a reboot an old tick can be in range (10 s old
        # here, 3 s budget) while a child still matches (a marker with no recorded start, or a launching marker whose identity recovery just filled in). A marker
        # that names another boot, or no readable one, or an agent that cannot read its own, waits toward the stored instant (killed at ~3 s), for startMonoTicks
        # and for launchingMonoTicks. 6be54cde took the tick and killed the child at once. This boot's own marker keeps its anchor.
        run = WallStepBehaviourTests("run_adopt").run_adopt
        rows = [("other", "", "", True), ("other", "1", "", True), ("absent", "", "", True), ("null", "", "", True), ("text", "", "", True), ("array", "", "", True),
                ("null", "", "none", True), ("same", "", "none", True), ("same", "", "", False), ("same", "1", "", False)]
        got = side_by_side(lambda boot, no_start, agent, _: run("3", "0", "1", MARKER_BOOT=boot, AGENT_BOOT=agent, OLD_START="1", LAUNCHING_OLD="1", NO_START=no_start), rows)
        for (boot, no_start, agent, refused), r in zip(rows, got):
            with self.subTest(boot=boot, launching=bool(no_start), agent=agent):
                self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), r)
                if refused:
                    self.assertGreaterEqual(r["killedAtSec"], 2.9, f"a tick from another boot was taken as an anchor: {r}")
                    self.assertLess(r["killedAtSec"], 4.2, r)
                else:
                    self.assertLess(r["killedAtSec"], 1.0, f"this boot's own anchor was not used: {r}")

    READBACK = VCLOCK + r"""
$script:OwnMarkerWriteIds = [System.Collections.Generic.HashSet[string]]::new()
function Set-OwnPendingMarkerTmp { param($Path, $Tmp) }
function Clear-OwnPendingMarkerTmp { param($Path) }
function Start-Sleep { param([int]$Milliseconds, [int]$Seconds) $script:VT += [long][Math]::Ceiling($Milliseconds * [double]$script:VF / 1000.0) }
# the write costs WRITE ticks and lands (or is refused); the readback costs READ ticks and sees what landed
function Write-JsonFileAtomic { param($Path, $InputObject, $DeadlineTicks, $Frequency) $script:VT += $script:Write; if ($script:Lands) { $script:Disk = [string]$InputObject.writeId }; [pscustomobject]@{ ok = $script:Lands; error = 'refused'; tmp = $null } }
function Read-JsonFile { param($Path) $script:Reads.Add([long]$script:VT); $script:VT += $script:Read; [pscustomobject]@{ writeId = $script:Disk } }
$out = [System.Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -LiteralPath $env:CASES_FILE -Raw | ConvertFrom-Json)) {
    $script:VF = [long]$c.f; $script:VT = [long]1000000007; $script:Write = [long]$c.write; $script:Read = [long]$c.read; $script:Lands = [bool]$c.lands; $script:Disk = 'old'
    $script:Reads = [System.Collections.Generic.List[long]]::new(); $deadline = $script:VT + [long]$c.left; $marker = [pscustomobject]@{ phase = 'launched' }
    $ok = if ($c.capped) { Write-StartedMarkerVerified -Path 'm.json' -Marker $marker -DeadlineTicks $deadline -Frequency $script:VF } else { Write-StartedMarkerVerified -Path 'm.json' -Marker $marker }
    $out.Add(@{ ok = [bool]$ok; deadline = $deadline; reads = @($script:Reads) })
}
[Console]::Out.WriteLine((@{ got = @($out) } | ConvertTo-Json -Compress -Depth 4))
"""

    def test_r7_pass9_a2_no_readback_starts_at_or_after_the_job_deadline(self) -> None:
        # pass 9 A2's input (50 ms left, a 200 ms write, a 300 ms readback) as a sweep: the budget left and the write's cost each cross the other, the write
        # lands or is refused. No readback starts at or after the deadline, and a landed write with budget left is still verified. 6be54cde started one at
        # deadline + 150 ms. One synchronous step already in progress still runs to its end; no caller can cut it short.
        cases = [{"capped": True, "f": f, "left": left * f // 1000 + tick, "write": write * f // 1000, "read": read * f // 1000, "lands": lands}
                 for f in (10_000_000, 3_579_545) for left in (1, 50, 100, 200, 300, 1000) for tick in (-1, 0, 1) for write in (0, 50, 200, 1000)
                 for read in (0, 300) for lands in (True, False)]
        cases += [{"capped": False, "f": 10_000_000, "left": 0, "write": 2_000_000, "read": 3_000_000, "lands": lands} for lands in (True, False)]
        with tempfile.TemporaryDirectory() as d:
            cf = Path(d) / "cases.json"
            cf.write_text(json.dumps(cases), encoding="utf-8")
            got = run_ps(["Write-StartedMarkerVerified"], self.READBACK, timeout=120, env_extra={"CASES_FILE": str(cf)})["got"]
        self.assertEqual(len(got), len(cases))
        late = [(c, g) for c, g in zip(cases, got) if c["capped"] and any(at >= g["deadline"] for at in g["reads"])]
        self.assertEqual(late[:4], [], f"{len(late)} of {len(cases)} capped writes started a readback at or after the deadline")
        for c, g in zip(cases, got):
            if c["capped"]:
                self.assertEqual(g["ok"], c["lands"] and c["write"] < c["left"], (c, g))
        self.assertEqual([(g["ok"], len(g["reads"])) for g in got[-2:]], [(True, 1), (False, 10)], "a caller with no deadline keeps its readbacks")


# Every Get-Date of the agent that is NOT a pure log stamp ((Get-Date).ToString(..) / (Get-Date).ToUniversalTime().ToString(..)), by the
# function it is in and its statement text (comments stripped). Each is a stored-instant read, a renew-gap wall reading (BACHELOR-LEASE-
# RENEW-MARGIN-1 pairs these with the monotonic clock, larger wins), or a label; none feeds an in-process interval. A new one fails the
# census until it is added here with its reason, so a local-time interval read cannot come back unseen (r2, pass 1 A9).
GET_DATE_ALLOWLIST = {
    ("Get-QueueAgeSeconds", "$ageSec = ((Get-Date).ToUniversalTime() - $submitUtc).TotalSeconds"),  # stored instant, UTC
    ("Invoke-AdoptStartedJob", "elseif ((Get-Date).ToUniversalTime() -ge $deadline) { break }"),  # stored instant, UTC, compared directly (r3: a marker with no monotonic anchor only)
    ("Write-LeaseSlotSnapshotLine", "$now = Get-Date"),  # unused label variable
    ("Add-GateProbeRecord", "$now = (Get-Date).ToUniversalTime()"),  # record stamp and hour key
    ("Start-HeavySlotCli", "$startedWall = Get-Date"),  # renew gap (wall half)
    ("Start-HeavySlotCli", "return [pscustomobject]@{ ok = $true; proc = $p; out = $p.StandardOutput.ReadToEndAsync(); err = $p.StandardError.ReadToEndAsync(); started = $startedWall; startedMono = $startedMono; startedWallKnown = $startedWallKnown; startedAfter = (Get-Date); exitStamp = (New-RenewExitStamp -Process $p); why = $null }"),  # renew gap
    ("Start-QuietLeaseRequest", "identity = (Get-ProcessIdentity -ProcessId $p.Id); recordFile = $recordFile; requested = (Get-Date); requestedTicks = $requestedTicks"),  # pending-age fallback only (UTC)
    ("Update-QuietLeaseRequest", "$Lease.activeAt = Get-Date"),  # renew gap / receipt stamp
    ("Register-QuietLeaseRenewOk", "$nowWall = Get-Date"),  # renew gap
    ("Get-QuietLeaseRenewOkGapSec", "$nowWall = Get-Date"),  # renew gap
    ("Update-QuietLeaseRenew", "$now = Get-Date"),  # renew gap
    ("Confirm-QuietLeaseHeldForLaunch", "$preLaunchStart = Get-Date"),  # renew gap
    ("Confirm-QuietLeaseHeldForLaunch", "$l.lastRenewStart = Get-Date"),  # renew gap
    ("Write-LeaseBatchReceipt", "$now = (Get-Date).ToUniversalTime()"),  # receipt stamp; heldSec fallback (UTC)
}
STAMP = re.compile(r"\(Get-Date\)(?:\.ToUniversalTime\(\))?\.ToString\(", re.IGNORECASE)
# r2 pass 2 A6: a local wall read in any spelling (PowerShell names are case-insensitive) and the .NET local-time properties.
WALL_READ = re.compile(r"get-date|\[(?:System\.)?DateTime(?:Offset)?\]::Now\b", re.IGNORECASE)

# The seconds helper is read (through the function drive) only where its value pairs with a wall reading (renew gaps) or is reported.
SECONDS_READERS = {"Start-HeavySlotCli", "Update-QuietLeaseRequest", "Register-QuietLeaseRenewOk", "Get-QuietLeaseRenewOkGapSec",
                   "Update-QuietLeaseRenew", "Confirm-QuietLeaseHeldForLaunch", "Write-LeaseBatchReceipt"}


def strip_comments(text: str) -> str:
    return "\n".join(l.split(" # ")[0] if not l.lstrip().startswith("#") else "" for l in text.splitlines())


def get_date_census(code: str) -> list[tuple[str, str]]:
    fn = "<script>"
    out = []
    for line in code.splitlines():
        m = re.match(r"^function (\S+) \{", line)
        if m:
            fn = m.group(1)
        # a stamp counts as a read when its own line parses text back into an instant (a stamp turned back into a clock reading)
        if WALL_READ.search(line) and (WALL_READ.search(STAMP.sub("", line)) or re.search(r"parse", line, re.IGNORECASE)):
            out.append((fn, line.strip()))
    return out


# r4 (r3 pass 3 A10, pass 4 A3): a wall value can reach an interval without a Get-Date on the line that uses it (a stamp parsed back on the
# next line, the UTC clock, a computed command name). Two guards close that: (1) in each function, a variable the function reads from the
# monotonic ticks is never assigned a wall-tainted value, where taint is a wall term or a variable assigned one earlier in the same function
# (to a fixpoint); (2) no call operator runs a computed command name anywhere in the agent.
WALL_TERM = re.compile(r"get-date|\bDateTime(?:Offset)?\b|UtcNow|::Now\b|\bParse(?:Exact)?\(|ToUnixTime|UnixEpoch|\.(?:Start|Exit)Time\b"
                       r"|LastWriteTime|&\s*\(\s*['\"(]|&\s*\"", re.IGNORECASE)
COMPUTED_COMMAND = re.compile(r"&\s*\(\s*['\"(]|&\s*\"", re.IGNORECASE)
ASSIGN = re.compile(r"^\s*(?:\[\w+\])?\$(?:script:)?(\w+)\s*=(?!=)\s*(.*)$", re.IGNORECASE)
TICK_READ = re.compile(r"^(?:\[long\])?\(?\s*&\s*\$\{function:Get-AgentMonotonicTicks\}", re.IGNORECASE)


def tick_taint_hits(code: str) -> list[tuple[str, str]]:
    funcs: dict[str, list[tuple[str, str, str]]] = {}
    fn = "<script>"
    for line in code.splitlines():
        m = re.match(r"^function (\S+) \{", line)
        if m:
            fn = m.group(1)
        for stmt in line.split(";"):
            a = ASSIGN.match(stmt)
            if a:
                funcs.setdefault(fn, []).append((a.group(1).lower(), a.group(2), stmt.strip()))
    out = []
    for fn, assigns in funcs.items():
        ticks = {v for v, rhs, _ in assigns if TICK_READ.match(rhs)}
        if not ticks:
            continue
        tainted: set[str] = set()
        changed = True
        while changed:
            changed = False
            for v, rhs, _ in assigns:
                if v not in tainted and (WALL_TERM.search(rhs) or any(re.search(rf"\$(?:script:)?{re.escape(t)}\b", rhs, re.IGNORECASE) for t in tainted)):
                    tainted.add(v)
                    changed = True
        for v, rhs, stmt in assigns:
            if v in ticks and not TICK_READ.match(rhs) and (WALL_TERM.search(rhs) or any(re.search(rf"\$(?:script:)?{re.escape(t)}\b", rhs, re.IGNORECASE) for t in tainted)):
                out.append((fn, stmt))
    return out


def guard_hits(code: str) -> list[tuple[str, str]]:
    """Every statement the static census refuses: a non-stamp wall read that is not on the allowlist, a wall-tainted value written into a
    variable its function reads from the monotonic ticks, or a computed command name."""
    hits = [s for s in get_date_census(code) if s not in GET_DATE_ALLOWLIST]
    hits += [s for s in tick_taint_hits(code) if s not in hits]
    fn = "<script>"
    for line in code.splitlines():
        m = re.match(r"^function (\S+) \{", line)
        if m:
            fn = m.group(1)
        if COMPUTED_COMMAND.search(line):
            for stmt in line.split(";"):
                if COMPUTED_COMMAND.search(stmt) and (fn, stmt.strip()) not in hits:
                    hits.append((fn, stmt.strip()))
    return hits


def clock_calls(code: str) -> list[tuple[str, str, str]]:
    """Every call of a clock helper: (function, helper, how) with how = drive | bare."""
    fn = "<script>"
    out = []
    for line in code.splitlines():
        m = re.match(r"^function (\S+) \{", line)
        if m:
            fn = m.group(1)
        for c in re.finditer(r"Get-AgentMonotonic(?:Sec|Ticks|Frequency)\b", line):
            before = line[: c.start()]
            if re.search(r"^function\s+$", before):
                continue
            out.append((fn, c.group(0), "drive" if before.endswith("${function:") else "bare"))
    return out


class StaticGuardTests(unittest.TestCase):
    """No local-time Get-Date in an interval or deadline expression of the agent. Log stamps and stored instants keep the wall clock."""

    def code(self) -> str:
        return strip_comments(AGENT.read_text(encoding="utf-8"))

    def function(self, name: str) -> str:
        code = self.code()
        i = code.index(f"function {name} {{")
        j = code.find("\nfunction ", i + 1)
        return code[i:j if j > 0 else len(code)]

    def test_no_local_time_get_date_in_an_interval_or_deadline(self) -> None:
        code = self.code()
        bad = {
            "a local-time difference": r"\(Get-Date\)(?!\.ToUniversalTime)\s*-\s*[\$(]|-\s*\(Get-Date\)(?!\.ToUniversalTime)",
            "a local-time comparison": r"\(Get-Date\)(?!\.ToUniversalTime)\s*-(?:ge|gt|le|lt)\b|-(?:ge|gt|le|lt)\s*\(Get-Date\)(?!\.ToUniversalTime)",
            "a local-time deadline": r"\(Get-Date\)\.Add(?:Seconds|Milliseconds|Minutes|Hours)\(",
            "a [DateTime]::MinValue interval start": r"\$lastLog\s*=\s*\[DateTime\]::MinValue",
            "a local-time idle anchor": r"lastActivity\s*=\s*Get-Date",
            "a local-time tick read": r"\(Get-Date\)\.Ticks",
        }
        for what, pat in bad.items():
            with self.subTest(what=what):
                hits = [m.group(0) for m in re.finditer(pat, code)]
                self.assertEqual(hits, [], f"{what} in {AGENT.name}: {hits}")

    def test_r2_a9_every_non_stamp_get_date_is_censused(self) -> None:
        # r2 (pass 1 A9): a census, not a pattern list: a Get-Date that is not a pure log stamp must be on the allowlist above.
        extra = [s for s in get_date_census(self.code()) if s not in GET_DATE_ALLOWLIST]
        self.assertEqual(extra, [], f"Get-Date reads not in the census (an interval must read the monotonic ticks): {extra}")

    def test_r2_a9_the_census_catches_the_adversarys_substitution(self) -> None:
        # A9's input: Invoke-GateIdleSample's clock assignment replaced by $now = (Get-Date).Ticks / 10000000.0. The r1 patterns saw nothing.
        code = self.code()
        body = self.function("Invoke-GateIdleSample")
        line = next(l for l in body.splitlines() if l.strip().startswith("$now = "))
        mutated = code.replace(line, "    $now = (Get-Date).Ticks / 10000000.0", 1)
        self.assertNotEqual(mutated, code)
        extra = [s for s in get_date_census(mutated) if s not in GET_DATE_ALLOWLIST]
        self.assertEqual(extra, [("Invoke-GateIdleSample", "$now = (Get-Date).Ticks / 10000000.0")])
        # r2 pass 2 A6's inputs: a lower-case cmdlet name, the .NET local clock, and a stamp parsed back into an instant, each appended after
        # the idle-sample clock assignment.
        for bad in ("$now = (get-date).Ticks", "$now = [DateTime]::Now.Ticks", "$now = ([datetime]::Parse((Get-Date).ToString('s'))).Ticks"):
            with self.subTest(bad=bad):
                mutated = code.replace(line, line + "\n    " + bad, 1)
                extra = [s for s in get_date_census(mutated) if s not in GET_DATE_ALLOWLIST]
                self.assertEqual(extra, [("Invoke-GateIdleSample", bad)])

    def test_r4_the_census_sees_a_wall_value_carried_to_another_line(self) -> None:
        # r3 pass 3 A10's input: a stamp written on one line and parsed back into ticks on the NEXT line (the line census saw only the stamp),
        # and r3 pass 4 A3's input: the wall clock reached through a computed command name. Each is appended after the idle-sample clock
        # assignment; the census must refuse the line that turns a wall value into an interval reading.
        code = self.code()
        body = self.function("Invoke-GateIdleSample")
        line = next(l for l in body.splitlines() if l.strip().startswith("$now = "))
        clean = guard_hits(code)
        self.assertEqual(clean, [], f"the live agent already fails the census: {clean}")
        for bad, want in (
            ('$stamp = (Get-Date).ToString("o")\n    $now = [DateTimeOffset]::Parse($stamp).Ticks', "$now = [DateTimeOffset]::Parse($stamp).Ticks"),
            ("$stamp = (Get-Date).ToString('o')\n    $now = [datetime]::ParseExact($stamp, 'o', $null).Ticks", "$now = [datetime]::ParseExact($stamp, 'o', $null).Ticks"),
            ("$now = (& ('Get-' + 'Date')).Ticks", "$now = (& ('Get-' + 'Date')).Ticks"),
            ("$now = (& \"Get-$('Date')\").Ticks", "$now = (& \"Get-$('Date')\").Ticks"),
            ("$now = [DateTime]::UtcNow.Ticks", "$now = [DateTime]::UtcNow.Ticks"),
            ("$now = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()", "$now = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()"),
            # carried through two plain variables: no wall term on the line that writes the tick variable
            ("$w0 = [DateTime]::UtcNow\n    $w1 = $w0.Ticks\n    $now = $w1 + 0", "$now = $w1 + 0"),
        ):
            with self.subTest(bad=bad):
                mutated = code.replace(line, line + "\n    " + bad, 1)
                self.assertNotEqual(mutated, code)
                self.assertIn(("Invoke-GateIdleSample", want), guard_hits(mutated))

    def test_r2_a3_every_clock_helper_call_goes_through_the_function_drive(self) -> None:
        # r2 (pass 1 A3): an alias outranks a function in command lookup, so a bare-name clock read can be hijacked by the caller's session.
        calls = clock_calls(self.code())
        self.assertGreater(len(calls), 30)
        bare = [c for c in calls if c[2] == "bare"]
        self.assertEqual(bare, [], f"bare-name clock helper calls: {bare}")

    def test_r2_a1_seconds_are_read_only_by_renew_gap_and_report_sites(self) -> None:
        # r2 (pass 1 A1): every in-process interval compares integer ticks; the seconds helper stays only where its value pairs with a wall
        # reading (the renew-gap helpers, larger gap wins) or is reported (heldSec).
        readers = {fn for fn, helper, _ in clock_calls(self.code()) if helper == "Get-AgentMonotonicSec"}
        self.assertEqual(readers - SECONDS_READERS, set(), "an interval reads the seconds helper instead of the ticks")
        self.assertNotIn("[double]::NegativeInfinity", self.code())

    def test_the_waits_and_deadlines_read_the_monotonic_ticks(self) -> None:
        for fn in ("Wait-HeavySlotAdmission", "Wait-QuietLeaseAdmission"):
            with self.subTest(fn=fn):
                body = self.function(fn)
                # the frequency first, then the start tick (A1: a stall in the frequency read is not charged to the wait)
                self.assertLess(body.index("$freq = [long](& ${function:Get-AgentMonotonicFrequency})"), body.index("$t0 = & ${function:Get-AgentMonotonicTicks}"))
                self.assertIn("$now = & ${function:Get-AgentMonotonicTicks}", body)
                self.assertNotIn("Get-Date) -", body)
                # r2 (A6): no re-try or cadence is scheduled from the loop-top sample
                self.assertEqual(re.findall(r"\$next\w+At\s*=\s*\(?\s*\$now\b", body), [])
        wq = self.function("Wait-QuietLeaseAdmission")
        self.assertIn("(& ${function:Get-QuietLeasePendingTicks} -Lease $lease -Freq $freq) -gt [long][Math]::Ceiling(([double]$lease.admitTimeoutSec + [double]$script:LeasePendingGraceSec) * [double]$freq)", wq)
        self.assertIn("$idleTicks -gt [long][Math]::Ceiling([double]$LeaseBatchIdleSec * [double]$idleFreq)", self.function("Update-LeaseBatchHold"))

    def test_r2_a4_elapsed_origins_are_read_right_before_the_start(self) -> None:
        # r2 pass 1 A4 and pass 2 A3: each elapsed origin is read immediately BEFORE the child is started, so all of its running time counts.
        sq = self.function("Start-QuietLeaseRequest").replace("\r\n", "\n")
        self.assertRegex(sq, r"\$requestedTicks = & \$\{function:Get-AgentMonotonicTicks\}\n\s*\$p = \[System\.Diagnostics\.Process\]::Start\(\$si\)")
        hs = self.function("Invoke-HeavySlotStatus").replace("\r\n", "\n")
        self.assertIn("$statusStartTicks = & ${function:Get-AgentMonotonicTicks}\n        $p = [System.Diagnostics.Process]::Start($si)", hs)
        qj = self.function("Invoke-QueuedJob").replace("\r\n", "\n")
        self.assertRegex(qj, r"\$jobStartTicks = & \$\{function:Get-AgentMonotonicTicks\}\n\s*try \{\n\s*\$launch = Start-WindowlessRedirectedProcess")
        self.assertLess(qj.index("$jobFreq = [long](& ${function:Get-AgentMonotonicFrequency})"), qj.index("$jobStartTicks = "))
        # r2 pass 2 A2, r3 pass 3 A2: an exit first seen at or after the bound is not a success. r3: the exit is looked at FIRST and the clock
        # read AFTER the look (f2c9bde4 read the clock first, so an exit landing between that read and the HasExited look counted as in time),
        # and a loop that ended on the exit reads the clock once more before the verdict.
        self.assertIn("while (-not ($exitSeen = $jobProcess.HasExited) -and -not ($deadlineHit = ((& ${function:Get-AgentMonotonicTicks}) -ge $deadlineTicks))) {", qj)
        self.assertIn("if ($exitSeen -and -not $exitTimed) { $deadlineHit = ((& ${function:Get-AgentMonotonicTicks}) -ge $deadlineTicks) }", qj)
        self.assertLess(qj.index("if ($exitSeen -and -not $exitTimed) { $deadlineHit = "), qj.index("if ($cancelled) {"))
        self.assertIn("elseif ($exitSeen -and -not $deadlineHit) {", qj)
        self.assertNotIn("elseif ($jobProcess.HasExited -and -not $deadlineHit) {", qj)
        # r3 pass 3 A1: the status probe reads the clock again after the exit is seen, before it takes the answer
        # r4b pass 5 A3: the budget left is read before each wait and caps it
        self.assertLess(hs.index("$statusFreq = [long](& ${function:Get-AgentMonotonicFrequency})"), hs.index("$statusStartTicks = & ${function:Get-AgentMonotonicTicks}"))
        self.assertLess(hs.index("if ($statusLeftTicks -le 0) {"), hs.index("if ($p.WaitForExit($statusWaitMs)) { break }"))
        self.assertLess(hs.index("if ($p.WaitForExit($statusWaitMs)) { break }"), hs.rindex("if (((& ${function:Get-AgentMonotonicTicks}) - $statusStartTicks) -ge $statusBoundTicks) {"))
        self.assertLess(hs.rindex("if (((& ${function:Get-AgentMonotonicTicks}) - $statusStartTicks) -ge $statusBoundTicks) {"), hs.index("$lines = @($outTask.Result"))
        ad = self.function("Invoke-AdoptStartedJob")
        # r3 pass 3 A4, A5: no wall sample feeds the adopted bound; it is the marker's own tick anchor plus the budget
        self.assertNotIn("$adoptLeftSec", ad)
        self.assertIn("$adoptDeadlineTicks = $adoptAnchorTicks + [long][Math]::Ceiling($adoptCapSec * [double]$adoptFreq)", ad)
        self.assertIn("if ((& ${function:Get-AgentMonotonicTicks}) -ge $adoptDeadlineTicks) { break }", ad)
        self.assertNotIn("adoptWallEndTicks", ad)

    def test_r3_a4_a5_the_launch_writes_the_adopt_anchor(self) -> None:
        # r3 pass 3 A4, A5: the launching marker carries monoFrequency + launchingMonoTicks (frequency first), and the launched write carries the
        # job's own start tick (the monitor's $jobStartTicks), set before the ONE launched write.
        code = self.code()
        i = code.index('launchingUtc           = (Get-Date).ToUniversalTime().ToString("o")')
        seg = code[i:i + 600]
        self.assertLess(seg.index("monoFrequency          = [long](& ${function:Get-AgentMonotonicFrequency})"), seg.index("launchingMonoTicks     = [long](& ${function:Get-AgentMonotonicTicks})"))
        qj = self.function("Invoke-QueuedJob")
        add = "$marker | Add-Member -NotePropertyName startMonoTicks -NotePropertyValue ([long]$jobStartTicks) -Force"
        self.assertIn(add, qj)
        self.assertIn("$marker | Add-Member -NotePropertyName monoFrequency -NotePropertyValue ([long]$jobFreq) -Force", qj)
        self.assertLess(qj.index(add), qj.index("$launchedPersisted = Write-StartedMarkerVerified -Path $markerPath -Marker $marker"))

    def test_r5_pass7_a1_both_launched_writes_are_capped_by_the_job_deadline(self) -> None:
        # r5 (pass 7 A1): the job's deadline is known before the first launched write, and both launched writes (the first and the per-slice
        # retry) are capped by it, so the write's retries never run the job past its bound before the monitor's first deadline check.
        qj = self.function("Invoke-QueuedJob")
        capped = "Write-StartedMarkerVerified -Path $markerPath -Marker $marker -DeadlineTicks $deadlineTicks -Frequency $jobFreq"
        self.assertEqual(qj.count(capped), 2, "both launched writes carry the job deadline")
        self.assertEqual(qj.count("Write-StartedMarkerVerified -Path $markerPath -Marker $marker"), 2)
        self.assertLess(qj.index("$deadlineTicks = $jobStartTicks + $jobBoundTicks"), qj.index(capped))

    def test_r6_every_wait_inside_a_budget_hands_its_deadline_down(self) -> None:
        # r6 (sol r5 B1, B3 and their siblings): each budgeted caller passes its own deadline to the heartbeat and the marker write, and the marker write
        # passes it down to the rename.
        for fn, call, count in (
            ("Invoke-HeavySlotStatus", "Write-AgentHeartbeat -Activity $HeartbeatActivity -DeadlineTicks $statusDeadlineTicks -Frequency $statusFreq", 2),
            ("Invoke-AdoptStartedJob", 'Write-AgentHeartbeat -Activity "adopt job=$jobId" -DeadlineTicks $adoptDeadlineTicks -Frequency $adoptFreq', 1),
            ("Invoke-QueuedJob", 'Write-AgentHeartbeat -Activity "job=$jobId" -DeadlineTicks $deadlineTicks -Frequency $jobFreq', 1),
            ("Write-StartedMarkerVerified", "Write-JsonFileAtomic -Path $Path -InputObject $Marker -DeadlineTicks $DeadlineTicks -Frequency $Frequency", 1),
            ("Write-JsonFileAtomic", "-Attempts 3 -DelayMs 100 -DeadlineTicks $DeadlineTicks -Frequency $Frequency", 1),
        ):
            with self.subTest(fn=fn):
                self.assertEqual(self.function(fn).count(call), count)
        # the exit stamp is attached inside the launch try, before the lease-coverage read that follows it
        qj = self.function("Invoke-QueuedJob")
        self.assertLess(qj.index("$jobExitStamp = New-RenewExitStamp -Process $launch.Process"), qj.index("Set-LeaseCoverageAtLaunch -JobId"))

    def test_r4b_pass5_a1_a2_the_job_monitor_keeps_a_seen_exit_and_walks_only_after_one(self) -> None:
        # r4b pass 5 A2: the slice wait's own answer is kept, and an exit it saw is timed by a clock read made straight after it, with nothing
        # between (b66b13b4 dropped it and looked again at the loop top, so a HasExited look and the loop's work ran before the timing read,
        # and an exit at 0.999 s of a 1 s budget read as a timeout). The loop-top look keeps its own read after it.
        qj = self.function("Invoke-QueuedJob").replace("\r\n", "\n")
        self.assertNotIn("[void]$jobProcess.WaitForExit($remainingMs)", qj)
        self.assertRegex(qj, r"if \(\$jobProcess\.WaitForExit\(\$remainingMs\)\) \{\n\s*\$deadlineHit = \(\(& \$\{function:Get-AgentMonotonicTicks\}\) -ge \$deadlineTicks\)\n"
                             r"\s*\$exitSeen = \$true\n\s*\$exitTimed = \$true\n\s*break\n")
        self.assertIn("if ($exitSeen -and -not $exitTimed) { $deadlineHit = ((& ${function:Get-AgentMonotonicTicks}) -ge $deadlineTicks) }", qj)
        # r4b pass 5 A1: in the timeout branch the walk by bare pid runs only after an exit the monitor itself saw (the base's exited path).
        # A root still live at the verdict that exits during Stop-ProcessTree's identity query gets the base's timeout cleanup only: b66b13b4
        # re-read HasExited there and walked the exited pid, so a stale process whose ParentProcessId named that pid was stopped.
        t = qj[qj.index("$timedOut = $true"):]
        t = t[:t.index("timed out after ${effectiveTimeoutSec}s")]
        self.assertIn("if ($exitSeen) {", t)
        self.assertNotIn("HasExited", t)

    def test_r4b_pass6_a2_a3_no_wait_ends_past_its_bound_or_starts_after_it(self) -> None:
        # r4b pass 6 A2, A3: the three budget waits (status probe, adopted child, job monitor) read what is left right before the wait, start
        # none once it is spent, and convert it to whole milliseconds rounded DOWN (b4a95da1 rounded up, or to nearest, with a 1 ms floor, so
        # 1.2 ms left waited 2 ms and a spent budget still slept 1 ms).
        hs = self.function("Invoke-HeavySlotStatus").replace("\r\n", "\n")
        self.assertIn("$statusWaitMs = [int][Math]::Min(5000.0, [Math]::Floor($statusLeftTicks * 1000.0 / [double]$statusFreq))", hs)
        ad = self.function("Invoke-AdoptStartedJob").replace("\r\n", "\n")
        self.assertRegex(ad, r"\$adoptLeftTicks = \$adoptDeadlineTicks - \(& \$\{function:Get-AgentMonotonicTicks\}\)\n\s*if \(\$adoptLeftTicks -le 0\) \{ break \}\n"
                             r"\s*\$adoptSleepMs = \[int\]\[Math\]::Min\(\[double\]\$waitSliceMs, \[Math\]::Floor\(\$adoptLeftTicks \* 1000\.0 / \[double\]\$adoptFreq\)\)")
        self.assertIn("if ($adoptSleepMs -gt 0) { Start-Sleep -Milliseconds $adoptSleepMs }", ad)
        self.assertNotIn("$adoptFreqValue = if (", ad)
        qj = self.function("Invoke-QueuedJob").replace("\r\n", "\n")
        # r9 (sol r8 A2): the snapshot helper's cap comes first, then what is left, then the wait
        self.assertRegex(qj, r"\$sliceCapMs = Get-LeaseSlotSnapshotWaitMs -MaxMs \$waitSliceMs *\n\s*\$slicePair = @\{[^\n]*\}\n\s*\$sliceTicks = & \$\{function:Get-AgentMonotonicTicks\}\n"
                             r"\s*\$remainingTicks = \$deadlineTicks - \$sliceTicks\n\s*if \(\$remainingTicks -le 0\) \{ continue \}\n"
                             r"\s*\$remainingMs = \[int\]\[Math\]::Min\(\[double\]\$sliceCapMs, \[Math\]::Floor\(\$remainingTicks \* 1000\.0 / \[double\]\$jobFreq\)\)\n"
                             r"\s*if \(\$jobProcess\.WaitForExit\(\$remainingMs\)\) \{")
        for body in (hs, ad, qj):
            self.assertNotRegex(body, r"Max\(1, \[(?:int\]\[)?Math\]::Min\([^\n]*(?:Ticks|statusLeft|adoptLeft)")

    def test_r4b_pass6_the_wait_conversion_rounds_down_against_an_exact_oracle(self) -> None:
        # The conversion the three waits use, [int][Math]::Min(cap, [Math]::Floor(left * 1000.0 / freq)), checked against Fraction for left ticks
        # around every whole-millisecond edge (and the 5 s cap) at four frequencies: never above the exact milliseconds left, never more than
        # one below them, and zero when under 1 ms is left (pass 6 A2's 12000 ticks at 10 MHz is 1 ms, not 2).
        cases = []
        for f in (10_000_000, 3_579_545, 1_000_000_000, 1000):
            for ms in (0, 1, 2, 30, 4999, 5000, 5001):
                edge = ms * f // 1000
                for off in (-1, 0, 1):
                    left = edge + off
                    if left > 0:
                        cases.append((left, f))
        cases.append((12000, 10_000_000))
        body = "\n".join(f"[Console]::Out.WriteLine(([int][Math]::Min(5000.0, [Math]::Floor([long]{l} * 1000.0 / [double][long]{f}))))" for l, f in cases)
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", body], capture_output=True, text=True, timeout=60)
        got = [int(x) for x in p.stdout.split()]
        self.assertEqual(len(got), len(cases), p.stderr)
        for (left, f), ms in zip(cases, got):
            exact = Fraction(left * 1000, f)
            with self.subTest(left=left, f=f):
                self.assertLessEqual(ms, min(Fraction(5000), exact))
                self.assertGreater(ms, min(Fraction(5000), exact) - 1)
                if exact < 1:
                    self.assertEqual(ms, 0)
        self.assertEqual(got[-1], 1)

    def test_the_monotonic_helpers_read_the_stopwatch(self) -> None:
        for name in CLOCK_NAMES:
            with self.subTest(name=name):
                body = self.function(name)
                self.assertIn("[System.Diagnostics.Stopwatch]::", body)
                self.assertNotIn("Get-Date", body)
                self.assertNotIn("UtcNow", body)


if __name__ == "__main__":
    unittest.main()
