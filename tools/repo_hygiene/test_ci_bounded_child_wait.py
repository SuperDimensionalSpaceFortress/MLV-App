"""CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1 r2 (sol B2): every wait on a pipeline_tests child in a workflow is bounded.

Before r2 the shard runner did `if ($timedOut) { try { $process.Kill($true) } catch { } }` and then `$process.WaitForExit()`:
when Kill threw and the child lived on, the exception was discarded and the parameterless wait blocked until the 60-minute
job cap, losing the typed timeout (exit 124) and the shard's output. The golden producer, the AggressiveX stress batches
and the Display parity step had the same shape.

Two layers pin the fix:
- a static guard over every `run:` body of every workflow: no wait without a bound (WaitForExit(), Task.Wait(),
  Task.WaitAll with no timeout, GetAwaiter().GetResult(), a synchronous ReadToEnd of a child's stream), and in a body that
  kills a child, every Kill sits in a try whose catch records the exception (no empty catch anywhere in such a body);
- behaviour: the two runner functions are taken verbatim out of tests.yml and driven by pwsh against stub children (a
  real pwsh child; a Process wrapper whose Kill throws) and against a fake clock that sweeps every timing input of the
  wait across its bound.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

from tools.repo_hygiene import ci_pipeline_part_plan as plan
from tools.repo_hygiene import test_ci_pipeline_part_budget as budget

PWSH = shutil.which("pwsh")
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

_PARAMETERLESS_WAIT = re.compile(r"\.WaitForExit\(\s*\)", re.I)
_PARAMETERLESS_TASK_WAIT = re.compile(r"\.Wait\(\s*\)", re.I)
_WAIT_ALL_WITHOUT_TIMEOUT = re.compile(r"\]::WaitAll\(\s*[^,()]*(?:\([^()]*\))?[^,()]*\)", re.I)
_GET_RESULT = re.compile(r"\.GetAwaiter\(\s*\)\.GetResult\(", re.I)
_SYNC_STREAM_READ = re.compile(r"\.Standard(?:Output|Error)\.ReadToEnd(?:Async)?\(", re.I)
# Adversary r2 pass 1 A7: an infinite timeout (-1, [Timeout]::Infinite) is no bound, and a wait whose arguments start on a later
# line cannot be read here, so it is refused rather than trusted.
_INFINITE_WAIT = re.compile(r"(?:\.|::)(?:WaitForExit|Wait|WaitAll|WaitAny)\((?:[^()]|\([^()]*\))*?(?:(?<![\w.])-\s*1\b|Infinite)", re.I)
_SPLIT_WAIT = re.compile(r"(?:\.|::)(?:WaitForExit|Wait|WaitAll|WaitAny)\(\s*(?:`\s*)?$", re.I)
_KILL = re.compile(r"\.Kill\(", re.I)
_EMPTY_CATCH = re.compile(r"\bcatch\s*(?:\[[^\]]*\]\s*)*\{\s*\}", re.I)
# One line: `try { <x>.Kill($true) } catch { $<v> = "...$($_.Exception..." }`: the catch keeps the exception's text.
_RECORDED_KILL = re.compile(r"try \{ \$[A-Za-z_][A-Za-z0-9_.]*\.Kill\(\$true\) \} catch \{ \$[A-Za-z_]+ \+?= \"[^\"]*\$\(\$_\.Exception\b")

RUNNER_START = "function Start-BoundedPipelineChild {"
RUNNER_WAIT = "function Wait-BoundedPipelineChild {"


def unbounded_waits(body: str) -> list[str]:
    """`<line n>: <reason>` for each wait with no bound, and each swallowed Kill failure, in one `run:` body."""
    found: list[str] = []
    kills = bool(_KILL.search(body))
    for number, line in enumerate(budget._ps_lines(body), start=1):
        code = line.strip(" \t")
        if budget._is_dropped(code):
            continue
        for pattern, reason in (
            (_PARAMETERLESS_WAIT, "WaitForExit() has no bound"),
            (_PARAMETERLESS_TASK_WAIT, "Wait() has no bound"),
            (_WAIT_ALL_WITHOUT_TIMEOUT, "WaitAll without a timeout"),
            (_GET_RESULT, "GetAwaiter().GetResult() waits without a bound"),
            (_SYNC_STREAM_READ, "a child stream read to its end waits for every descendant without a bound"),
            (_INFINITE_WAIT, "an infinite timeout is no bound"),
            (_SPLIT_WAIT, "a wait whose arguments are on a later line is not read as bounded"),
        ):
            if pattern.search(code):
                found.append(f"{number}: {reason}")
        if kills and _EMPTY_CATCH.search(code):
            found.append(f"{number}: an empty catch in a body that kills a child discards the failure")
        if _KILL.search(code) and not _RECORDED_KILL.search(code):
            found.append(f"{number}: a Kill whose failure is not recorded")
    return found


def _run_bodies(text: str) -> list[tuple[int, str]]:
    return [(line, value) for line, key, value in budget._workflow_nodes(text) if key == "run"]


def _workflows() -> list[Path]:
    return sorted((plan.REPO_ROOT / ".github" / "workflows").glob("*.y*ml"))


def _part_job() -> str:
    return budget._workflow_job(budget._read_workflow(), "windows-product-oracles-part")


def _pipeline_step(part_job: str) -> list[str]:
    lines = budget._ps_lines(part_job)
    first, _run, last = budget._step_span(lines)
    return lines[first : last + 1]


def _parity_step(part_job: str) -> list[str]:
    start = part_job.index(budget.PARITY_STEP)
    end = part_job.index("      - name: Upload pipeline crash forensics\n")
    return budget._ps_lines(part_job[start:end])


def runner_block(step_lines: list[str]) -> str:
    """The two runner functions of one step, dedented: from `function Start-...` to the `}` closing `function Wait-...`."""
    starts = [i for i, line in enumerate(step_lines) if line.strip() == RUNNER_START]
    waits = [i for i, line in enumerate(step_lines) if line.strip() == RUNNER_WAIT]
    if len(starts) != 1 or len(waits) != 1 or waits[0] < starts[0]:
        raise ValueError(f"the step must define {RUNNER_START!r} once, then {RUNNER_WAIT!r} once")
    indent = step_lines[waits[0]][: len(step_lines[waits[0]]) - len(step_lines[waits[0]].lstrip(" "))]
    end = next(i for i in range(waits[0] + 1, len(step_lines)) if step_lines[i] == indent + "}")
    return textwrap.dedent("\n".join(step_lines[starts[0] : end + 1])) + "\n"


class BoundedWaitGuardTests(unittest.TestCase):
    """Static: no workflow `run:` body waits without a bound or swallows a Kill failure."""

    def test_no_workflow_run_body_waits_without_a_bound(self) -> None:
        workflows = _workflows()
        self.assertIn(plan.WORKFLOW_PATH.resolve(), [path.resolve() for path in workflows])
        for path in workflows:
            text = path.read_text(encoding="utf-8").replace("\r\n", "\n")
            for line, body in _run_bodies(text):
                with self.subTest(workflow=path.name, run_line=line):
                    self.assertEqual(unbounded_waits(body), [], f"{path.name} run: body at line {line}")

    def test_the_pipeline_and_parity_steps_kill_through_the_bounded_runner(self) -> None:
        part_job = _part_job()
        for label, step in (("pipeline", _pipeline_step(part_job)), ("parity", _parity_step(part_job))):
            with self.subTest(step=label):
                code = [line.strip() for line in step if not budget._is_dropped(line.strip())]
                self.assertEqual(sum(1 for line in code if _KILL.search(line)), 1, "one Kill, inside Wait-BoundedPipelineChild")
                self.assertIn("Wait-BoundedPipelineChild -Child", "\n".join(code))

    def test_the_parity_step_repeats_the_runner_verbatim(self) -> None:
        part_job = _part_job()
        self.assertEqual(runner_block(_parity_step(part_job)), runner_block(_pipeline_step(part_job)))

    def test_every_unbounded_or_swallowing_mutation_of_the_runner_is_refused(self) -> None:
        block = runner_block(_pipeline_step(_part_job()))
        self.assertEqual(unbounded_waits(block), [])
        mutations = {
            "post-kill wait loses its bound": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit()"),
            "first wait loses its bound": ("$process.WaitForExit($WaitMilliseconds)", "$process.WaitForExit()"),
            "drain loses its timeout": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps)"),
            "drain waits on each task": ("$drained = [System.Threading.Tasks.Task]::WaitAll($Child.Pumps, $GraceMilliseconds)", "$drained = foreach ($pump in $Child.Pumps) { $pump.Wait() }"),
            "kill failure swallowed": ("catch { $kill = \"kill=failed(", "catch { } #"),
            "kill failure replaced by a constant": ("$kill = \"kill=failed($($_.Exception.GetBaseException().GetType().Name): $($_.Exception.GetBaseException().Message))\"", "$kill = 'kill=failed'"),
            "output read to its end": ("$file.ReadExactly($bytes)", "$bytes = $process.StandardOutput.ReadToEnd()"),
            "output awaited": ("$file.ReadExactly($bytes)", "$bytes = $process.StandardOutput.ReadToEndAsync().GetAwaiter().GetResult()"),
            "lower-case parameterless wait": ("$process.WaitForExit($GraceMilliseconds)", "$process.waitforexit( )"),
            # Adversary r2 pass 1 A7.
            "post-kill wait made infinite": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit(-1)"),
            "drain made infinite": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps, -1)"),
            "drain made Timeout::Infinite": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps, [System.Threading.Timeout]::Infinite)"),
            "wait split across lines": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit(\n)"),
        }
        for label, (old, new) in mutations.items():
            with self.subTest(mutation=label):
                self.assertIn(old, block)
                self.assertNotEqual(unbounded_waits(block.replace(old, new, 1)), [], label)

    def test_a_stress_launch_that_fails_still_waits_on_the_children_already_started(self) -> None:
        # Adversary r2 pass 2 A2: a spool that cannot be created threw out of the launch loop, so the children launched before
        # it were never waited on or killed. The launch is caught, recorded as a batch failure, and ends the launches only.
        code = [line.strip() for line in _pipeline_step(_part_job()) if not budget._is_dropped(line.strip())]
        launch = [i for i, line in enumerate(code) if "Start-BoundedPipelineChild -Name $name" in line]
        self.assertEqual(len(launch), 1)
        self.assertRegex(code[launch[0]], r"^try \{ \$stressProcesses \+= Start-BoundedPipelineChild .* \} catch \{ \$batchFailures \+= \"\$\(\$name\):start-failed\(\$\(\$_\.Exception\.GetBaseException\(\)\.Message\)\)\"; break \}$")
        loop = max(i for i in range(launch[0]) if code[i].startswith("for ($run = 1;"))
        self.assertIn("$batchFailures = @()", code[loop - 2 : loop])
        waits = [i for i, line in enumerate(code) if line == "foreach ($stress in $stressProcesses) {"]
        self.assertEqual(len(waits), 1)
        self.assertNotIn("$batchFailures = @()", code[launch[0] : waits[0]])

    def test_the_guard_reads_the_r1_runner_as_unbounded(self) -> None:
        # The exact r1 shape (06b49216, tests.yml:927-931 and :1134-1136): every finding the guard must make on it.
        r1 = (
            "$timedOut = -not $process.WaitForExit($WaitMilliseconds)\n"
            "if ($timedOut) {\n"
            "  try { $process.Kill($true) } catch { }\n"
            "}\n"
            "$process.WaitForExit()\n"
            "$stdout = $stdoutTask.GetAwaiter().GetResult()\n"
            "if ($timedOut) { try { $process.Kill($true) } catch { } }\n"
        )
        self.assertEqual(unbounded_waits(r1), [
            "3: an empty catch in a body that kills a child discards the failure",
            "3: a Kill whose failure is not recorded",
            "5: WaitForExit() has no bound",
            "6: GetAwaiter().GetResult() waits without a bound",
            "7: an empty catch in a body that kills a child discards the failure",
            "7: a Kill whose failure is not recorded",
        ])


_PRELUDE = r"""
$ErrorActionPreference = 'Stop'
Set-StrictMode -Off
# Start-BoundedPipelineChild resolves tests\build-ci-pipeline\release\pipeline_tests.exe; the stub child is pwsh.
function Resolve-Path { param([Parameter(ValueFromRemainingArguments = $true)]$Ignored) [pscustomobject]@{ Path = $env:BC_PWSH } }
$env:GITHUB_WORKSPACE = $env:BC_TMP
"""


def run_ps(body: str) -> dict:
    assert PWSH, "pwsh is required"
    block = runner_block(_pipeline_step(_part_job()))
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "probe.ps1"
        script.write_text(_PRELUDE + block + body, encoding="utf-8")
        env = dict(os.environ, BC_PWSH=PWSH, BC_TMP=tmp)
        proc = subprocess.run(
            [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script)],
            capture_output=True, text=True, timeout=240, env=env, creationflags=_NO_WINDOW,
        )
    if proc.returncode != 0:
        raise AssertionError(f"probe failed rc={proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}")
    line = [ln for ln in proc.stdout.splitlines() if ln.startswith("{")][-1]
    return json.loads(line)


_CHILD = r"""
function Start-Stub([string]$Name, [string]$Command) {
    Start-BoundedPipelineChild -Name $Name -Arguments @('-NoProfile', '-NonInteractive', '-Command', $Command) -OutputPath (Join-Path $env:BC_TMP "pipeline-tests-$Name.txt")
}
$talk = "[Console]::Out.WriteLine('child-started'); [Console]::Out.Flush(); [Console]::Error.WriteLine('child-err'); [Console]::Error.Flush()"
# Adversary r2 pass 1 A12: a timeout fixture arms its wait only once the stub has written both lines to the spools, so a slow
# stub start cannot be read as lost output.
function Wait-StubTalked($Child) {
    $deadline = [DateTime]::UtcNow.AddSeconds(90)
    while ([DateTime]::UtcNow -lt $deadline) {
        $seen = -join @(foreach ($stream in 'stdout', 'stderr') {
            $file = [System.IO.File]::Open("$($Child.OutputPath).$stream.txt", 'Open', 'Read', 'ReadWrite')
            try { [System.IO.StreamReader]::new($file).ReadToEnd() } finally { $file.Dispose() }
        })
        if ($seen -match 'child-started' -and $seen -match 'child-err') { return }
        Start-Sleep -Milliseconds 50
    }
    throw 'the stub never wrote its start lines'
}
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class BoundedRunnerBehaviourTests(unittest.TestCase):
    """The runner taken verbatim from tests.yml, against real pwsh stub children."""

    def test_a_child_that_exits_keeps_its_exit_code_and_both_streams(self) -> None:
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'exit3' "$talk; exit 3"
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output
  file = (Get-Content -LiteralPath $child.OutputPath -Raw) } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 3)
        self.assertFalse(out["timedOut"])
        self.assertTrue(out["drained"])
        self.assertIn("child-started", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertNotIn("BOUNDED-CHILD", out["output"])
        self.assertEqual(out["file"].rstrip("\r\n"), out["output"].rstrip("\r\n"))

    def test_an_unreadable_spool_still_returns_the_typed_result_with_the_other_stream(self) -> None:
        # Adversary r2 pass 2 A1: a spool that cannot be read (gone, or a byte-range lock on Windows) threw before the note
        # and the result. The read failure is recorded and the other stream, the exit and the timeout verdict still return.
        out = run_ps(_CHILD + r"""
$results = @{}
foreach ($case in 'missing', 'locked') {
  if ($case -eq 'locked' -and -not $IsWindows) { continue }
  $child = Start-Stub "spool-$case" "$talk; exit 5"
  [void]$child.Process.WaitForExit(60000)
  $spool = "$($child.OutputPath).stderr.txt"
  $holder = $null
  if ($case -eq 'missing') { [void][System.Threading.Tasks.Task]::WaitAll($child.Pumps, 30000); $child.Sinks[1].Dispose(); Remove-Item -LiteralPath $spool }
  else { $holder = [System.IO.File]::Open($spool, 'Open', 'ReadWrite', 'ReadWrite'); $holder.Lock(0, 9) }
  $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000
  if ($holder) { $holder.Unlock(0, 9); $holder.Dispose() }
  $results[$case] = [pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; output = $r.Output }
}
[pscustomobject]$results | ConvertTo-Json -Compress -Depth 4
""")
        cases = ["missing"] + (["locked"] if os.name == "nt" else [])
        for case in cases:
            with self.subTest(case=case):
                self.assertEqual(out[case]["exit"], 5)
                self.assertFalse(out[case]["timedOut"])
                self.assertIn("child-started", out[case]["output"])
                self.assertRegex(out[case]["output"], r"stderr=unreadable\(.+\)")

    def test_a_timed_out_child_is_killed_and_returns_124_with_its_output(self) -> None:
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'hang' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
$clock = [Diagnostics.Stopwatch]::StartNew()
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1500 -GraceMilliseconds 10000
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ms = $clock.ElapsedMilliseconds
  alive = -not $child.Process.HasExited } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 124)
        self.assertTrue(out["timedOut"])
        self.assertTrue(out["drained"])
        self.assertFalse(out["alive"])
        self.assertIn("child-started", out["output"])
        self.assertIn("kill=requested exitedAfterKill=True", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertLess(out["ms"], 1500 + 2 * 10000)

    def test_a_kill_that_throws_still_returns_124_bounded_with_the_output_read_so_far(self) -> None:
        # sol B2: WaitForExit(240000) is false, Kill(true) throws and the child stays alive. The failure is recorded, every
        # later wait is bounded, and the output the child wrote before the hang is returned.
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'stuck' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
$real = $child.Process
$wrapper = [pscustomobject]@{ Real = $real; Waits = [System.Collections.Generic.List[object]]::new() }
$wrapper | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
  param($Milliseconds)
  $this.Waits.Add($Milliseconds)
  if ($null -eq $Milliseconds) { throw 'a wait with no bound' }
  $this.Real.WaitForExit([int]$Milliseconds)
}
$wrapper | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) throw [System.ComponentModel.Win32Exception]::new(5, 'Access is denied (stub)') }
$wrapper | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { $this.Real.ExitCode }
$child.Process = $wrapper
$clock = [Diagnostics.Stopwatch]::StartNew()
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1500 -GraceMilliseconds 1000
$ms = $clock.ElapsedMilliseconds
$alive = -not $real.HasExited
$real.Kill($true); [void]$real.WaitForExit(10000)
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ms = $ms; alive = $alive
  waits = @($wrapper.Waits); file = (Get-Content -LiteralPath $child.OutputPath -Raw) } | ConvertTo-Json -Compress
""")
        self.assertTrue(out["alive"], "the stub kill must leave the child running")
        self.assertEqual(out["exit"], 124)
        self.assertTrue(out["timedOut"])
        self.assertFalse(out["drained"])
        self.assertEqual(out["waits"], [1500, 1000])
        self.assertIn("child-started", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertIn("kill=failed(Win32Exception: Access is denied (stub))", out["output"])
        self.assertIn("BOUNDED-CHILD-UNDRAINED name=stuck graceMs=1000", out["output"])
        self.assertIn("child-started", out["file"])
        self.assertLess(out["ms"], 1500 + 2 * 1000 + 5000)


# Fake clock: the process wait advances a fake `now`; the pumps are tasks that are either complete or never complete.
_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$never = [long]::MaxValue
foreach ($wait in 0, 1, 25, 1000, 240000, 900000) {
  foreach ($grace in 0, 1, 5, 25) {
    $exits = @(0, ([Math]::Max(0, $wait - 1)), ($wait), ($wait + 1), ($wait + $grace), ($wait + $grace + 1), ($never))
    foreach ($exitAt in $exits) {
      foreach ($killMode in 'ok', 'ok-late', 'throws') {
        foreach ($drainMode in 'closes', 'never', 'closes-after-deadline', 'faulted') {
          $drains = $drainMode -eq 'closes'
          $points++
          $fake = [pscustomobject]@{ Now = [long]0; ExitAt = [long]$exitAt; Waits = [System.Collections.Generic.List[object]]::new(); Kills = 0; Mode = $killMode; Grace = $grace }
          $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
            param($Milliseconds)
            $this.Waits.Add($Milliseconds)
            if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw "unbounded wait ($Milliseconds)" }
            if ($this.ExitAt -le $this.Now + $Milliseconds) { $this.Now = [Math]::Max($this.Now, $this.ExitAt); return $true }
            $this.Now += $Milliseconds; return $false
          }
          $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value {
            param($Tree)
            $this.Kills++
            switch ($this.Mode) {
              'ok' { $this.ExitAt = [Math]::Min($this.ExitAt, $this.Now) }
              'ok-late' { $this.ExitAt = [Math]::Min($this.ExitAt, $this.Now + $this.Grace + 1) }
              'throws' { throw [System.InvalidOperationException]::new('kill refused (fake)') }
            }
          }
          $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 7 }
          $path = Join-Path $tmp ("sweep-{0}.txt" -f $points)
          $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
          $sinks[0].Write([byte[]][char[]]'early-out', 0, 9); $sinks[1].Write([byte[]][char[]]'early-err', 0, 9)
          $pending = [System.Threading.Tasks.TaskCompletionSource[object]]::new()
          $done = [System.Threading.Tasks.Task]::CompletedTask
          $pumps = switch ($drainMode) {
            'closes' { [System.Threading.Tasks.Task[]]@($done, $done) }
            'faulted' { [System.Threading.Tasks.Task[]]@([System.Threading.Tasks.Task]::FromException([System.IO.IOException]::new('spool write failed (fake)')), $done) }
            default { [System.Threading.Tasks.Task[]]@($pending.Task, $done) }
          }
          # closes-after-deadline (adversary r2 pass 1 A3): the pending pump completes on the SECOND read of Pumps, i.e. after the
          # bounded WaitAll has returned false and before any later status sample; the verdict must stay "not drained".
          $child = [pscustomobject]@{ Name = "p$points"; Process = $fake; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; PumpList = $pumps; Reads = 0; Pending = $pending; Mode = $drainMode }
          $child | Add-Member -MemberType ScriptProperty -Name Pumps -Value {
            $this.Reads++
            if ($this.Mode -eq 'closes-after-deadline' -and $this.Reads -ge 2) { [void]$this.Pending.TrySetResult($null) }
            , $this.PumpList
          }
          $clock = [Diagnostics.Stopwatch]::StartNew()
          $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds $wait -GraceMilliseconds $grace
          $realMs = $clock.ElapsedMilliseconds
          if (-not $drains) { foreach ($sink in $sinks) { $sink.Dispose() } }
          $id = "wait=$wait grace=$grace exitAt=$exitAt kill=$killMode drain=$drainMode"
          if ($drainMode -eq 'faulted' -and $r.Output -notmatch 'pump=failed\(spool write failed \(fake\)\)') { $violations.Add("$id pump failure not recorded") }
          $expectTimedOut = $exitAt -gt $wait
          if ($r.TimedOut -ne $expectTimedOut) { $violations.Add("$id timedOut=$($r.TimedOut)") }
          $expectExit = if ($expectTimedOut) { 124 } else { 7 }
          if ($r.ExitCode -ne $expectExit) { $violations.Add("$id exit=$($r.ExitCode)") }
          if ($r.Drained -ne $drains) { $violations.Add("$id drained=$($r.Drained)") }
          if ($fake.Now -gt $wait + $grace) { $violations.Add("$id fakeElapsed=$($fake.Now) bound=$($wait + $grace)") }
          if ($fake.Waits.Count -gt 2 -or @($fake.Waits | Where-Object { $null -eq $_ }).Count -ne 0) { $violations.Add("$id waits=$($fake.Waits -join ',')") }
          if ($expectTimedOut -and @($fake.Waits).Count -ne 2) { $violations.Add("$id no bounded post-kill wait") }
          if ($fake.Kills -ne [int]$expectTimedOut) { $violations.Add("$id kills=$($fake.Kills)") }
          if ($realMs -gt $grace + 2000) { $violations.Add("$id realMs=$realMs") }
          if (-not $r.Output.StartsWith('early-outearly-err')) { $violations.Add("$id output=$($r.Output)") }
          if ($expectTimedOut -and $killMode -eq 'throws' -and $r.Output -notmatch 'kill=failed\(InvalidOperationException: kill refused \(fake\)\)') { $violations.Add("$id kill failure not recorded") }
          if ($expectTimedOut -and $killMode -ne 'throws' -and $r.Output -notmatch 'kill=requested') { $violations.Add("$id kill=requested missing") }
          if ($r.Output -match 'kill=ok') { $violations.Add("$id a kill reported as ok before the exit is confirmed") }
          if ($expectTimedOut -and $killMode -eq 'ok' -and $r.Output -notmatch 'exitedAfterKill=True') { $violations.Add("$id kill ok but not exited") }
          if ($expectTimedOut -and $killMode -eq 'ok-late' -and $exitAt -gt $wait + $grace -and $r.Output -notmatch 'exitedAfterKill=False') { $violations.Add("$id late exit read as exited") }
          if (-not $drains -and $r.Output -notmatch "BOUNDED-CHILD-UNDRAINED name=p$points graceMs=$grace") { $violations.Add("$id undrained not reported") }
          if (-not $expectTimedOut -and $drains -and $r.Output -match 'BOUNDED-CHILD') { $violations.Add("$id note on a clean exit") }
        }
      }
    }
  }
}
# Adversary r2 pass 1 A7: an infinite (-1) or out-of-range budget is refused at binding, never waited on.
$refused = 0
foreach ($bad in @{ WaitMilliseconds = -1 }, @{ GraceMilliseconds = -1 }, @{ WaitMilliseconds = 3600001 }, @{ GraceMilliseconds = [int]::MaxValue }) {
  try { [void](Wait-BoundedPipelineChild -Child $null @bad); $violations.Add("budget $($bad.Keys) = $($bad.Values) accepted") }
  catch [System.Management.Automation.ParameterBindingException] { $refused++ }
}
[pscustomobject]@{ points = $points; refused = $refused; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class BoundedRunnerTimingSweepTests(unittest.TestCase):
    """TIMING-BOUND-SWEEP: every timing input of the wait swept across its bound against a fake clock."""

    def test_every_timing_input_is_bounded_across_its_bound(self) -> None:
        # Inputs: the wait budget (0 .. 900000 ms), the grace budget (0 .. 25 ms), the child's exit time (0, the budget - 1,
        # at, + 1, + grace, + grace + 1, never), the kill (succeeds at once, succeeds one ms after the grace, throws) and the
        # drain (closes; never closes; closes only after the bounded drain wait returned, adversary r2 A3; a pump that faulted,
        # A2). At every point: a timeout iff the exit is after the budget, exit 124 iff timed out, at most two process waits and
        # each bounded, fake elapsed at most wait + grace, real elapsed at most grace (+ slack), the early output returned, a
        # kill failure recorded with its exception, a kill never reported as ok (A8), drained only when every pump closed in
        # time, a pump failure recorded, and an out-of-range budget refused at binding (A7).
        out = run_ps(_SWEEP)
        self.assertEqual(out["points"], 6 * 4 * 7 * 3 * 4)
        self.assertEqual(out["refused"], 4)
        self.assertEqual(out["count"], 0, out["violations"])


if __name__ == "__main__":
    unittest.main()
