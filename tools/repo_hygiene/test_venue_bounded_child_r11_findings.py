"""VENUE-LEASE-BATCH-LEGSPEC-COMMITTED-PREFLIGHT-1 r11: RED/GREEN rows for the four findings of the r11 adversary pass on a850f41e (adversary-a850f41e.json A1, A2, A3, A6).

A1  a leg killed at its start keeps the stdout the module returned (its printed job id), so the batch can cancel the agent job.
A2  the cleanup budget is spent once: the kill wait is the exact time left of it, never a fresh 500 ms floor.
A3  no process scan (the cold census, the early record) is dispatched with a budget past the CALLER's sampled end.
A6  a sub-second -CapSec is never restored to the one-second launch minimum by an integer conversion.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
BATCH = DV / "Invoke-VenueLeaseBatch.ps1"
MODULE = DV / "VenueChain.psm1"
PWSH = shutil.which("pwsh") or "pwsh"


def run_pwsh(script: str, timeout: int = 300) -> subprocess.CompletedProcess:
    from tools.repo_hygiene import hidden_spawn
    return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=timeout, creationflags=hidden_spawn.no_window_flags())


def wrapper_source() -> str:
    text = BATCH.read_text(encoding="utf-8")
    m = re.search(r"(?ms)^function Invoke-BatchBoundedChild \{.*?^\}", text)
    assert m, "Invoke-BatchBoundedChild is not defined at column 0 in the batch script"
    return m.group(0)


def bounded_body() -> str:
    text = MODULE.read_text(encoding="utf-8")
    return text[text.index("function Invoke-VenueBoundedProcess"):text.index("function Get-VenueDriverScriptMissing")]


@unittest.skipUnless(os.name == "nt", "Windows PowerShell 7 process model (the venue module is Windows-only, like test_venue_chain_runner)")
class BoundedChildR11FindingTests(unittest.TestCase):
    PRELUDE = ("$BoundedChildLaunchDelaySec = 0; $BoundedChildStartDelaySec = 0; $BoundedChildReturnDelaySec = 0; $BoundedChildKillFails = $false\n"
               "$global:moduleCalls = 0\n")

    def call_wrapper(self, stub: str, call: str) -> dict:
        script = self.PRELUDE + stub + "\n" + wrapper_source() + "\n" + "$c = [Diagnostics.Stopwatch]::StartNew()\n" + call + "\n"
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return json.loads(r.stdout.strip().splitlines()[-1])

    # A6 ------------------------------------------------------------------------------------------------------------------------------------------------------------
    def test_a6_a_sub_second_cap_is_never_restored_to_the_one_second_launch_minimum(self) -> None:
        stub = "function Invoke-VenueBoundedProcess { param($FilePath, $ArgumentList, $TimeoutSec, $CleanupWaitMs, $Clock, $EndSec, $StartBeforeUtc, $TestStartDelayMs, [switch]$TestKillThrows) $global:moduleCalls++; [pscustomobject]@{ notStarted = $false; timedOut = $false; exit = 0; killConfirmed = $true; killScope = 'none'; stdout = ''; stderr = ''; process = $null; childPid = 1; reason = ''; lateKind = '' } }"
        got = self.call_wrapper(stub, "$r = Invoke-BatchBoundedChild -FilePath 'x' -ArgumentList @('y') -Clock $c -EndSec 100 -StartBeforeUtc ([DateTime]::UtcNow.AddHours(1)) -CapSec 0.9; "
                                      "[ordered]@{ started = $r.started; reason = $r.reason; boundSec = $r.boundSec; moduleCalls = $global:moduleCalls } | ConvertTo-Json -Compress")
        self.assertEqual((got["started"], got["reason"], got["moduleCalls"]), (False, "ROOM", 0), f"a 0.9 s cap launched a child with a 1 s bound: {got}")

    def test_a6_control_a_cap_of_two_seconds_still_launches_with_that_bound(self) -> None:
        stub = "function Invoke-VenueBoundedProcess { param($FilePath, $ArgumentList, $TimeoutSec, $CleanupWaitMs, $Clock, $EndSec, $StartBeforeUtc, $TestStartDelayMs, [switch]$TestKillThrows) $global:moduleCalls++; $global:asked = $TimeoutSec; [pscustomobject]@{ notStarted = $false; timedOut = $false; exit = 0; killConfirmed = $true; killScope = 'none'; stdout = ''; stderr = ''; process = $null; childPid = 1; reason = ''; lateKind = '' } }"
        got = self.call_wrapper(stub, "$r = Invoke-BatchBoundedChild -FilePath 'x' -ArgumentList @('y') -Clock $c -EndSec 100 -StartBeforeUtc ([DateTime]::UtcNow.AddHours(1)) -CapSec 2.5; "
                                      "[ordered]@{ started = $r.started; asked = $global:asked; moduleCalls = $global:moduleCalls } | ConvertTo-Json -Compress")
        self.assertEqual((got["started"], got["asked"], got["moduleCalls"]), (True, 2, 1), got)

    # A1 ------------------------------------------------------------------------------------------------------------------------------------------------------------
    def test_a1_a_leg_killed_at_start_keeps_the_stdout_that_names_its_agent_job(self) -> None:
        stub = ("function Invoke-VenueBoundedProcess { param($FilePath, $ArgumentList, $TimeoutSec, $CleanupWaitMs, $Clock, $EndSec, $StartBeforeUtc, $TestStartDelayMs, [switch]$TestKillThrows) "
                "[pscustomobject]@{ notStarted = $true; timedOut = $true; exit = $null; killConfirmed = $true; killScope = 'tree'; stdout = \"DVE_JOB_ID=late-lb0123456789ab`n\"; stderr = 'warn'; process = $null; childPid = 4242; reason = 'KILLED_AT_START'; lateKind = 'ROOM' } }")
        got = self.call_wrapper(stub, "$r = Invoke-BatchBoundedChild -FilePath 'x' -ArgumentList @('y') -Clock $c -EndSec 100 -StartBeforeUtc ([DateTime]::UtcNow.AddHours(1)); "
                                      "[ordered]@{ started = $r.started; reason = $r.reason; stdout = $r.stdout; stderr = $r.stderr; childPid = $r.childPid } | ConvertTo-Json -Compress")
        self.assertEqual((got["started"], got["reason"], got["childPid"]), (False, "KILLED_AT_START", 4242), got)
        self.assertIn("DVE_JOB_ID=late-lb0123456789ab", got["stdout"], f"the wrapper erased the stdout the module returned, so the printed job id is lost: {got}")
        self.assertEqual(got["stderr"], "warn")

    def test_a1_the_killed_at_start_leg_branch_reads_the_printed_job_id_and_asks_it_to_cancel(self) -> None:
        text = BATCH.read_text(encoding="utf-8")
        at = text.index("if ($lp.reason -ceq 'KILLED_AT_START') {")
        branch = text[at:text.index("break", at)]
        self.assertIn("Get-VenueRemoteJobIds", branch, "the branch must read the job id the killed leg printed")
        self.assertIn("Request-VenueJobCancel", branch, "the branch must ask the agent job of a killed leg to cancel (as the LEASE_EXPIRED branch does)")
        self.assertNotIn("jobId = $null", branch, "the row must carry the printed job id")

    # A2 ------------------------------------------------------------------------------------------------------------------------------------------------------------
    def test_a2_the_kill_wait_is_the_exact_time_left_of_the_one_cleanup_budget_with_no_fresh_floor(self) -> None:
        code = "\n".join(l for l in bounded_body().splitlines() if not l.lstrip().startswith("#"))
        self.assertNotRegex(code, r"WaitForExit\(\[int\]\[Math\]::Max\(\[Math\]::Min\(\$CleanupWaitMs, 500\)", "a 500 ms floor restores time the shared cleanup budget already spent")
        self.assertRegex(code, r"\$p\.WaitForExit\(\[int\]\[Math\]::Floor\(\[Math\]::Max\(0\.0, \$CleanupWaitMs - \$cleanup\.Elapsed\.TotalMilliseconds\)\)\)")

    # A3 ------------------------------------------------------------------------------------------------------------------------------------------------------------
    def test_a3_no_scan_is_dispatched_with_a_budget_past_the_callers_sampled_end(self) -> None:
        script = (f"$env:MLV_VENUE_BOUNDED_TEST_SEAMS = '1'; $m = Import-Module '{MODULE}' -Force -DisableNameChecking -PassThru\n"
                  "$global:budgets = [System.Collections.Generic.List[double]]::new()\n"
                  "& $m { function script:Get-AttrCudaProcessTreeSnapshot { param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly) $global:budgets.Add($BudgetMs); if ($BaselineOnly) { return @{ ([int64]4) = [int64]1 } }; $null } }\n"
                  "& $m { $script:VenueBaselineClock = $null; $script:VenueBaseline = $null }\n"
                  "$c = [Diagnostics.Stopwatch]::StartNew()\n"
                  f"$r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 60 -Clock $c -EndSec 8 -CleanupWaitMs 1500\n"
                  "[ordered]@{ n = $global:budgets.Count; max = ($global:budgets | Measure-Object -Maximum).Maximum } | ConvertTo-Json -Compress")
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertGreaterEqual(got["n"], 1, f"the cold census never ran, so the row proves nothing: {got}")
        self.assertLessEqual(got["max"], 8500.0, f"a scan was dispatched with a budget past the caller's 8 s sampled end: {got}")


if __name__ == "__main__":
    unittest.main()
