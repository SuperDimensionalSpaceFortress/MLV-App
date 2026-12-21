"""BACHELOR-LEASE-MONOTONIC-CLOCK-1: the venue agent's intervals and deadlines read a monotonic clock.

tools/profiling/bachelor/ultra-magnus-agent.ps1 measured lease, wait and deadline intervals with local-time Get-Date. Across a DST
fall-back (local time steps back one hour) or any wall-clock step, such an interval is wrong by the step: a wait ends early or runs an
hour long, and a parked lease looks idle or fresh when it is not. The fix reuses the agent's own Stopwatch helper Get-AgentMonotonicSec
(the VENUE-NIGHTLY-MONOTONIC-DEADLINE-1 / #842 pattern: elapsed time on a Stopwatch; a stored wall instant is read against the wall
clock once, as what is left).

The behavioural rows lift the agent's REAL functions from its AST into a pwsh process whose Get-Date is shadowed by a function that
returns local time shifted by WallStepSec (a function outranks a cmdlet in command lookup, so every bare Get-Date the lifted code makes
reads the stepped clock). Each row steps the clock by +/- one hour (or two) between the start and the check, the way a DST change or an
NTP correction lands, and asserts the outcome real elapsed time gives. MLV_MONO_AGENT points the rows at another agent copy (the RED run
uses fork/master's). The static guard fails if a local-time Get-Date is used in an interval or deadline expression again.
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
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
AGENT = Path(os.environ.get("MLV_MONO_AGENT") or (REPO / "tools" / "profiling" / "bachelor" / "ultra-magnus-agent.ps1"))
PWSH = shutil.which("pwsh")

PRELUDE = r"""
$ErrorActionPreference = 'Stop'
$tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:MLV_MONO_AGENT, [ref]$tokens, [ref]$errs)
if ($errs.Count -ne 0) { throw "agent does not parse: $($errs.Count) errors" }
$optional = @('Get-QuietLeasePendingSec')
foreach ($n in @(__NAMES__)) {
    $f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq $n }, $true)
    if ($null -ne $f) { . ([scriptblock]::Create($f.Extent.Text)) } elseif ($n -notin $optional) { throw "agent defines $n" }
}
# The wall-clock step: every bare Get-Date the lifted code makes is local time shifted by this many seconds.
$script:WallStepSec = 0.0
function Get-Date { [DateTime]::Now.AddSeconds($script:WallStepSec) }
function Add-AgentLogLine { param([string]$Message) }
"""


def run_ps(names: list[str], body: str, timeout: int = 120, env_extra: dict[str, str] | None = None) -> dict:
    script = PRELUDE.replace("__NAMES__", ", ".join(f"'{n}'" for n in names)) + body
    env = dict(os.environ, MLV_MONO_AGENT=str(AGENT), **(env_extra or {}))
    with tempfile.TemporaryDirectory() as d:
        ps1 = Path(d) / "case.ps1"
        ps1.write_text(script, encoding="utf-8-sig")
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(ps1)], capture_output=True, text=True, timeout=timeout, env=env)
    if p.returncode != 0:
        raise AssertionError(f"pwsh exit {p.returncode}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    lines = [l for l in p.stdout.splitlines() if l.strip().startswith("{")]
    if not lines:
        raise AssertionError(f"no JSON from pwsh\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}")
    return json.loads(lines[-1])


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
$lease = [pscustomobject]@{ id = 'L1'; activeAt = (Get-Date); active = [pscustomobject]@{ held = 'h'; until = 0 } }
$null = Open-LeaseBatch -Token 't' -Lease $lease -JobId 'j'
$script:WallStepSec = [double]$env:STEP_SEC
Start-Sleep -Milliseconds ([int]$env:SLEEP_MS)
Update-LeaseBatchHold
[Console]::Out.WriteLine((@{ closed = @($script:Closed) } | ConvertTo-Json -Compress))
"""
    BATCH_NAMES = ["Get-AgentMonotonicSec", "Open-LeaseBatch", "Update-LeaseBatchHold"]

    def test_a_forward_step_never_releases_a_parked_lease_as_idle_early(self) -> None:
        # +1 h right after the park, 60 s idle bound, checked at once: the lease has been idle for ~0 s. A local-time idle read 3600 s and released it.
        r = run_ps(self.BATCH_NAMES, self.BATCH, env_extra={"IDLE_SEC": "60", "STEP_SEC": "3600", "SLEEP_MS": "0"})
        self.assertEqual(r["closed"], [], "a +1 h wall step released a lease idle for 0 s")

    def test_a_dst_fall_back_never_keeps_an_idle_parked_lease_an_hour_past_its_bound(self) -> None:
        # -1 h (a DST fall-back) after the park, 1 s idle bound, checked 1.5 s later: it is past the bound. A local-time idle read -3598.5 s and kept it.
        r = run_ps(self.BATCH_NAMES, self.BATCH, env_extra={"IDLE_SEC": "1", "STEP_SEC": "-3600", "SLEEP_MS": "1500"})
        self.assertEqual(r["closed"], ["idle"], "a -1 h wall step kept a lease idle past its bound")

    # ---------------------------------------------------------------- a lease request's pending age (Update-QuietLeaseRequest; the abandonment bound reads the same helper)
    PENDING = r"""
$lease = [pscustomobject]@{ proc = [pscustomobject]@{ HasExited = $false }; outEof = $true; active = $null; requested = (Get-Date); requestedMono = (Get-AgentMonotonicSec) }
$script:WallStepSec = [double]$env:STEP_SEC
$u = Update-QuietLeaseRequest -Lease $lease
$pend = if (Get-Command Get-QuietLeasePendingSec -ErrorAction SilentlyContinue) { Get-QuietLeasePendingSec -Lease $lease } else { $null }
[Console]::Out.WriteLine((@{ state = $u.state; why = $u.why; pendingSec = $pend } | ConvertTo-Json -Compress))
"""
    PENDING_NAMES = ["Get-AgentMonotonicSec", "Update-QuietLeaseRequest", "Get-QuietLeasePendingSec"]

    def test_a_wall_step_never_moves_a_pending_lease_requests_age(self) -> None:
        # The request has been pending ~0 s. A local-time age read +3600 s (abandoned at once, the slot request dropped) or -3600 s (an hour more pending).
        for step in ("3600", "-3600"):
            with self.subTest(step=step):
                r = run_ps(self.PENDING_NAMES, self.PENDING, env_extra={"STEP_SEC": step})
                self.assertEqual(r["state"], "pending")
                self.assertEqual(r["why"], "pending 0s", f"a {step} s wall step moved the pending age")
                self.assertIsNotNone(r["pendingSec"], "the agent defines Get-QuietLeasePendingSec (the one pending-age reading)")
                self.assertLess(abs(r["pendingSec"]), 5.0)

    # ---------------------------------------------------------------- the heavy-slot status probe's 30 s bound (Invoke-HeavySlotStatus)
    STATUS = r"""
$HeavySlotPython = $env:FAKE_PY; $HeavySlotScript = $env:FAKE_SCRIPT; $HeavySlotCount = 2; $HeavySlotDir = $env:FAKE_DIR; $HeavySlotFeed = $env:FAKE_DIR
# the step lands during the wait: at the first heartbeat (after the first 5 s slice)
function Write-AgentHeartbeat { param([string]$Activity = '') $script:WallStepSec = [double]$env:STEP_SEC }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-HeavySlotStatus
[Console]::Out.WriteLine((@{ ok = [bool]$r.ok; error = $r.error; lines = @($r.lines); elapsedSec = $sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""
    STATUS_NAMES = ["Get-AgentMonotonicSec", "Resolve-HeavySlotPython", "Invoke-HeavySlotStatus"]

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

    # ---------------------------------------------------------------- an adopted child's deadline (Invoke-AdoptStartedJob)
    ADOPT = r"""
$PollSeconds = 0; $StageExemptMaxSec = 7200
$script:Calls = [System.Collections.Generic.List[string]]::new()
$script:Looks = 0; $script:Seq = @($env:SEQ -split ',' | ForEach-Object { $_ -eq '1' })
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
function Stop-ProcessTree { param([int]$RootProcessId, [string]$RootStartUtc, $RootStartEpochMs, [string]$RootImagePath) $script:Calls.Add('kill'); return @($RootProcessId) }
function Get-RecoveredAdmission { param($Admission) return $null }
function Publish-JobResult { param([string]$JobId, $Result) $script:Published = $Result; return 'r.json' }
function Move-JobArtifacts { param($JobId, $JobPath, $DestinationDirectory) }
function Complete-StartedMarker { param($MarkerPath, $Status, $ResultPath) }
$fx = $env:FAKE_DIR
$marker = [pscustomobject]@{ jobId = 'j-adopt'; childPid = 4242; childStartUtc = $null; childStartEpochMs = 1; childImagePath = 'C:\pwsh.exe'
    startedUtc = [DateTime]::UtcNow.ToString('o'); timeoutSec = [int]$env:TIMEOUT_SEC; admission = $null; errFile = (Join-Path $fx 'adopt.err'); outFile = (Join-Path $fx 'adopt.out'); sourceInboxPath = '' }
$outcome = 'adopted'
try { Invoke-AdoptStartedJob -Marker $marker -MarkerPath (Join-Path $fx 'm.json') -Match ([pscustomobject]@{ matches = $true }) }
catch { $outcome = if ($_.Exception.Message -like 'SENTINEL*') { 'held-past-deadline' } else { 'threw: ' + $_.Exception.Message } }
[Console]::Out.WriteLine((@{ outcome = $outcome; killed = $script:Calls.Contains('kill'); elapsedSec = $script:Sw.Elapsed.TotalSeconds } | ConvertTo-Json -Compress))
"""
    ADOPT_NAMES = ["Get-AgentMonotonicSec", "ConvertTo-UtcDateTime", "Invoke-AdoptStartedJob"]

    def run_adopt(self, timeout_sec: str, step: str, seq: str) -> dict:
        with tempfile.TemporaryDirectory() as d:
            return run_ps(self.ADOPT_NAMES, self.ADOPT, env_extra={"FAKE_DIR": d, "TIMEOUT_SEC": timeout_sec, "STEP_SEC": step, "SEQ": seq})

    def test_a_forward_step_never_kills_an_adopted_child_before_its_bound(self) -> None:
        # Adopted with 3600 s left; +2 h after the first look. The child is alive for two more looks, then gone: it ends unkilled. A wall-clock
        # deadline read the step as the bound passed and killed the live child at once.
        r = self.run_adopt("3600", "7200", "1,1,0,0")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", False), f"a +2 h wall step killed an adopted child inside its bound: {r}")

    def test_a_dst_fall_back_never_holds_an_adopted_child_past_its_bound(self) -> None:
        # Adopted with 2 s left; -1 h after the first look; the child never exits. It is killed at its 2 s bound. A wall-clock deadline moved an
        # hour later and was still waiting 8 s in.
        r = self.run_adopt("2", "-3600", "1")
        self.assertEqual((r["outcome"], r["killed"]), ("adopted", True), f"a -1 h wall step held an adopted child past its bound: {r}")
        self.assertLess(r["elapsedSec"], 6.0)


class StaticGuardTests(unittest.TestCase):
    """No local-time Get-Date in an interval or deadline expression of the agent. Log stamps and stored instants keep the wall clock."""

    def code(self) -> str:
        text = AGENT.read_text(encoding="utf-8")
        return "\n".join(l.split(" # ")[0] if not l.lstrip().startswith("#") else "" for l in text.splitlines())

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
        }
        for what, pat in bad.items():
            with self.subTest(what=what):
                hits = [m.group(0) for m in re.finditer(pat, code)]
                self.assertEqual(hits, [], f"{what} in {AGENT.name}: {hits}")

    def test_the_waits_and_deadlines_read_the_monotonic_helper(self) -> None:
        for fn in ("Wait-HeavySlotAdmission", "Wait-QuietLeaseAdmission"):
            with self.subTest(fn=fn):
                body = self.function(fn)
                self.assertIn("$t0 = Get-AgentMonotonicSec", body)
                self.assertIn("$now = Get-AgentMonotonicSec", body)
                self.assertNotIn("Get-Date) -", body)
        self.assertIn("(Get-QuietLeasePendingSec -Lease $lease) -gt ($lease.admitTimeoutSec + $script:LeasePendingGraceSec)", self.function("Wait-QuietLeaseAdmission"))
        self.assertIn("requestedMono = (Get-AgentMonotonicSec)", self.function("Start-QuietLeaseRequest"))
        qj = self.function("Invoke-QueuedJob")
        self.assertIn("$deadlineMono = (Get-AgentMonotonicSec) + $effectiveTimeoutSec", qj)
        self.assertIn("(Get-AgentMonotonicSec) -lt $deadlineMono", qj)
        self.assertIn("$idle = (Get-AgentMonotonicSec) - [double]$b.lastActivity", self.function("Update-LeaseBatchHold"))
        self.assertIn("$statusStartMono = Get-AgentMonotonicSec", self.function("Invoke-HeavySlotStatus"))
        self.assertIn("(Get-AgentMonotonicSec) - $adoptStartMono", self.function("Invoke-AdoptStartedJob"))

    def test_the_monotonic_helper_reads_the_stopwatch(self) -> None:
        body = self.function("Get-AgentMonotonicSec")
        self.assertIn("[System.Diagnostics.Stopwatch]::GetTimestamp()", body)
        self.assertNotIn("Get-Date", body)
        self.assertNotIn("UtcNow", body)


if __name__ == "__main__":
    unittest.main()
