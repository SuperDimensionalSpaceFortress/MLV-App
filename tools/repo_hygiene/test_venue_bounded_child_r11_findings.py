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

    # r12 rows (Grok G20, G21, G22 on fedd785c) ----------------------------------------------------------------------------------------------------------------------
    STUB_HEAD = ("$env:MLV_VENUE_BOUNDED_TEST_SEAMS = '1'; $m = Import-Module '" + str(MODULE) + "' -Force -DisableNameChecking -PassThru\n"
                 "& $m { $script:VenueBaselineClock = $null; $script:VenueBaseline = $null }\n")
    SNAP_PARAMS = "param($RootProcessId, $OperationTimeoutSec, $Baseline, [double]$BudgetMs, $Clock, [switch]$BaselineOnly, $Processes)"

    def _g22_run(self, snapshot_sleep_ms: int) -> dict:
        """-TimeoutSec 60 with the caller's sampled end at 8 s: the early record is dispatched at about 6 s and the stub snapshot returns snapshot_sleep_ms later. The stub Wait-AttrCudaProcessTreeGone
        records whether the cleanup was handed a snapshot at all (a discarded snapshot is $null, and the cleanup then never asks)."""
        script = (self.STUB_HEAD + "$global:waitSaw = [System.Collections.Generic.List[string]]::new()\n"
                  "& $m {\n"
                  f"  function script:Get-AttrCudaProcessTreeSnapshot {{ {self.SNAP_PARAMS} if ($BaselineOnly) {{ return @{{ ([int64]4) = [int64[]]@(1) }} }}; Start-Sleep -Milliseconds {snapshot_sleep_ms}; [pscustomobject]@{{ ok = $true; stub = 'record' }} }}\n"
                  "  function script:Wait-AttrCudaProcessTreeGone { param($Snapshot, $WaitMs, $Clock, $Scan, $NowTicks) $global:waitSaw.Add('asked'); [pscustomobject]@{ confirmed = $true; survivors = @(); error = $null } }\n"
                  "}\n"
                  "$c = [Diagnostics.Stopwatch]::StartNew()\n"
                  f"$r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 60 -Clock $c -EndSec 8 -CleanupWaitMs 8000\n"   # (PREFLIGHT-2 r2: the control asserts a confirmed kill; its cleanup budget is the floor plus a margin, not 3000 ms)
                  "[ordered]@{ asked = $global:waitSaw.Count; timedOut = $r.timedOut; killScope = $r.killScope; killConfirmed = $r.killConfirmed } | ConvertTo-Json -Compress")
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return json.loads(r.stdout.strip().splitlines()[-1])

    def test_g22_an_early_record_that_returns_after_the_callers_sampled_end_but_before_timeoutsec_is_late_evidence_and_is_discarded(self) -> None:
        got = self._g22_run(3500)   # returns at about 9.5 s: past the caller's 8 s end, far inside -TimeoutSec 60
        self.assertEqual((got["timedOut"], got["killScope"]), (True, "tree"), got)
        self.assertEqual(got["asked"], 0, f"a snapshot that came back after the caller's sampled end was kept and fed to the cleanup (it was compared with -TimeoutSec, not with the caller's bound): {got}")
        self.assertFalse(got["killConfirmed"], f"a kill must not be confirmed from evidence that was late for the caller's end: {got}")

    def test_g22_control_an_early_record_that_returns_inside_the_callers_sampled_end_is_kept(self) -> None:
        got = self._g22_run(200)   # returns at about 6.2 s, inside the 8 s end
        self.assertEqual((got["timedOut"], got["asked"], got["killConfirmed"]), (True, 1, True), f"a record that came back inside the bound was thrown away: {got}")

    # G21 (b): the cleanup budget is spent once. A budget fully spent BEFORE the kill wait (here by the record the kill makes under it) leaves that wait nothing; the older code floored it back to 500 ms,
    # which a root that does not die (-TestKillThrows stands in for a kill that did not take) waits out in full.
    def test_g21b_a_cleanup_budget_already_spent_leaves_the_kill_wait_no_fresh_floor_and_a_live_root_reads_unconfirmed(self) -> None:
        script = (self.STUB_HEAD +
                  "& $m {\n"
                  f"  function script:Get-AttrCudaProcessTreeSnapshot {{ {self.SNAP_PARAMS} if ($BaselineOnly) {{ return $null }}; Start-Sleep -Milliseconds 1700; $global:snapDoneTs = [Diagnostics.Stopwatch]::GetTimestamp(); [pscustomobject]@{{ ok = $true; stub = 'record' }} }}\n"
                  "}\n"
                  f"$r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command','Start-Sleep 60') -TimeoutSec 2 -CleanupWaitMs 1500 -TestKillThrows\n"
                  "$afterMs = ([Diagnostics.Stopwatch]::GetTimestamp() - $global:snapDoneTs) * 1000.0 / [Diagnostics.Stopwatch]::Frequency\n"
                  "$alive = -not $r.process.HasExited\n"
                  "if ($alive) { try { $r.process.Kill($true) } catch { } }\n"
                  "[ordered]@{ timedOut = $r.timedOut; killConfirmed = $r.killConfirmed; rootAlive = $alive; afterSnapshotMs = [Math]::Round($afterMs, 0) } | ConvertTo-Json -Compress")
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual((got["timedOut"], got["killConfirmed"], got["rootAlive"]), (True, False, True), f"the root did not die and the kill read confirmed, or the case was not built: {got}")
        self.assertLess(got["afterSnapshotMs"], 400, f"the call waited on after its one cleanup budget was spent (a fresh 500 ms floor on the kill wait): {got}")

    # G20: the figure a ROOM refusal prints is the seconds left AT the refusal, read again after the module returned, not the sample taken before the process census.
    def test_g20_a_room_refusal_after_the_census_reports_the_seconds_left_at_the_refusal_not_the_sample_before_the_census(self) -> None:
        script = (self.STUB_HEAD + self.PRELUDE +
                  "& $m {\n"
                  f"  function script:Get-AttrCudaProcessTreeSnapshot {{ {self.SNAP_PARAMS} if ($BaselineOnly) {{ Start-Sleep -Milliseconds 5500; return @{{ ([int64]4) = [int64[]]@(1) }} }}; $null }}\n"
                  "}\n" + wrapper_source() + "\n"
                  "$c = [Diagnostics.Stopwatch]::StartNew()\n"
                  "$r = Invoke-BatchBoundedChild -FilePath 'x' -ArgumentList @('y') -Clock $c -EndSec 6 -StartBeforeUtc ([DateTime]::UtcNow.AddHours(1))\n"
                  "[ordered]@{ started = $r.started; reason = $r.reason; leftSec = $r.leftSec; elapsedSec = $c.Elapsed.TotalSeconds } | ConvertTo-Json -Compress")
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual((got["started"], got["reason"]), (False, "ROOM"), f"the delayed census did not end in a ROOM refusal, so the row proves nothing: {got}")
        self.assertGreater(got["elapsedSec"], 5.0, got)
        self.assertLess(got["leftSec"], 1.0, f"the refusal reports the room sampled BEFORE the census ({got['leftSec']} s) though under 1 s was left at the refusal: {got}")

    def test_g20_sweep_every_refusal_text_that_prints_leftsec_reads_it_from_a_helper_return_that_is_sampled_at_the_return(self) -> None:
        text = BATCH.read_text(encoding="utf-8")
        helper = wrapper_source()
        returns = [l for l in helper.splitlines() if "leftSec = " in l and l.lstrip().startswith(("if ($notStarted)", "if ($r.notStarted)"))]
        self.assertEqual(len(returns), 2, "the helper has exactly two not-started returns that carry leftSec: " + repr(returns))
        self.assertIn("leftSec = $leftSec", returns[0], "the first return is made straight after its own sample (nothing sits between them)")
        self.assertNotIn("leftSec = $leftSec", returns[1], "the return after the module call must re-read the clock, not repeat the sample taken before the census")
        printers = [m.start() for m in re.finditer(r"\.leftSec", text)]
        self.assertEqual(len(printers), 4, "every printer of leftSec is one of the four refusal texts swept in r12 (preflights x3, leg launch): " + repr(len(printers)))

    # r16 rows (adversary r16 pass 26 on e373a625: A1, A2) -----------------------------------------------------------------------------------------------------------
    # A1 sibling: the module honours the offline seams in a process that says it is an offline test (MLV_VENUE_BOUNDED_TEST_SEAMS=1; the r7 contract, pinned by test_r7_a1_... in test_venue_chain_runner.py,
    # which also pins that $PSDefaultParameterValues entries work when it does). The lease batch sets or drops that switch itself; Invoke-VenueChain.ps1, the other production caller, passed none of the seams
    # and did not drop a switch it inherited, so a parent shell's value plus a $PSDefaultParameterValues entry reached its supplementary child. Every production caller now drops it.
    def test_r16_a1_every_production_caller_of_the_bounded_process_other_than_the_batch_drops_an_inherited_offline_switch_and_passes_no_seam(self) -> None:
        callers = []
        for p in sorted((ROOT / "tools").rglob("*")):
            if p.suffix in (".ps1", ".psm1") and p.name != MODULE.name and ".claude-state" not in p.relative_to(ROOT).parts:   # (relative to the checkout: a worktree may itself live under a .claude-state folder)
                text = p.read_text(encoding="utf-8", errors="replace")
                if re.search(r"Invoke-VenueBoundedProcess\s+-FilePath", text):
                    callers.append((p, text))
        names = sorted(p.name for p, _ in callers)
        self.assertEqual(names, ["Invoke-VenueChain.ps1", "Invoke-VenueLeaseBatch.ps1"], "a new production caller of Invoke-VenueBoundedProcess: it must drop the inherited offline switch (or set it for its own seams) and be listed here: " + repr(names))
        for p, text in callers:
            for line in [l for l in text.splitlines() if re.search(r"Invoke-VenueBoundedProcess\s+-FilePath", l) and not l.lstrip().startswith("#")]:
                if p.name != BATCH.name:
                    self.assertNotRegex(line, r"-Test(StartDelayMs|KillThrows|AfterStartDelayMs|BeforeWaitDelayMs|BeforeDrainDelayMs)", f"{p.name} passes an offline seam to a production child: {line.strip()}")
            if p.name != BATCH.name:
                # r17: cleared by assignment (not Remove-Item) so the owner-footage delete-surface list needs no entry; same effect, the variable is gone from the process environment.
                self.assertIn("$env:MLV_VENUE_BOUNDED_TEST_SEAMS = $null", text, f"{p.name} launches bounded children and inherits the offline-seam switch")
                self.assertNotIn("Remove-Item Env:MLV_VENUE_BOUNDED_TEST_SEAMS", text, f"{p.name} must clear the switch by assignment: a Remove-Item is a delete primitive on the owner leg route")
            else:
                self.assertIn("$env:MLV_VENUE_BOUNDED_TEST_SEAMS = $(if ($BoundedChildStartDelaySec -gt 0 -or $BoundedChildKillFails) { '1' } else { $null })", text)

    # A2: the call's own -TimeoutSec binds the stream drain too. The root answers at about 2 s; a descendant it started keeps the stdout pipe open to about 10 s, past a 5 s bound (the caller's end and the
    # cleanup budget are far away, so only -TimeoutSec can end the drain). Drained without that bound it came back exit 0, timedOut False, killScope none, killConfirmed True after 10 s.
    def _g16_a2_run(self, hold_sec: int, bound_sec: int) -> dict:
        script = (f"Import-Module '{MODULE}' -Force -DisableNameChecking\n"
                  "$c = [Diagnostics.Stopwatch]::StartNew()\n"
                  f"$root = \"Start-Process -FilePath '{PWSH}' -ArgumentList '-NoProfile','-Command','Start-Sleep {hold_sec}' -NoNewWindow; Start-Sleep 1\"\n"
                  f"$r = Invoke-VenueBoundedProcess -FilePath '{PWSH}' -ArgumentList @('-NoProfile','-Command',$root) -TimeoutSec {bound_sec} -Clock $c -EndSec 60 -CleanupWaitMs 15000\n"
                  "[ordered]@{ timedOut = $r.timedOut; exit = $r.exit; started = $r.started; killScope = $r.killScope } | ConvertTo-Json -Compress")
        r = run_pwsh(script)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return json.loads(r.stdout.strip().splitlines()[-1])

    def test_r16_a2_a_descendant_that_holds_the_pipe_past_the_calls_own_timeout_makes_the_answer_a_timeout(self) -> None:
        got = self._g16_a2_run(hold_sec=10, bound_sec=5)
        self.assertEqual((got["started"], got["timedOut"], got["exit"]), (True, True, None), f"the drain ran past -TimeoutSec 5 and the call answered exit 0: {got}")

    def test_r16_a2_control_a_descendant_that_closes_the_pipe_inside_the_bound_is_still_an_answer(self) -> None:
        got = self._g16_a2_run(hold_sec=3, bound_sec=8)
        self.assertEqual((got["started"], got["timedOut"], got["exit"], got["killScope"]), (True, False, 0, "none"), f"a descendant that closed inside the bound made the call a timeout: {got}")

    def test_r16_a2_the_drain_slice_is_sized_from_the_calls_own_timeout_and_a_late_answer_is_a_timeout(self) -> None:
        code = "\n".join(l for l in bounded_body().splitlines() if not l.lstrip().startswith("#"))
        drain = code[code.index("$drainPaused = $false"):code.index("$drainPaused = $false") + 900]   # (the drain loop is about 600 characters)
        self.assertIn("$TimeoutSec * 1000.0 - $censusClock.Elapsed.TotalMilliseconds", drain, "the drain slice must be bounded by what is left of -TimeoutSec")
        self.assertIn("if (-not (($TimeoutSec * 1000.0 - $censusClock.Elapsed.TotalMilliseconds) -gt 0)) { $timedOut = $true }", code, "an answer only in hand after the call's own bound is a timeout")


if __name__ == "__main__":
    unittest.main()
