"""WORKSTATION-PS1-SUITES-CI-WIRE-1: hosted CI runs the workstation PowerShell suite.

tools/workstation/test-workstation-state.ps1 (about 1350 checks of tools/workstation/Setup-MlvWorkstation.ps1) was only ever run
by hand, so a regression in the workstation setup script reached master with nothing red. This wrapper runs the whole suite in
the windows repo-hygiene unittest heavy job (tools/repo_hygiene/ci_unittest_heavy_set.json; it shares a part with other heavy
classes, about 460 s on a loaded workstation, weighted 600 s).

Where it runs (adversary r1 A1, A3, A4): the suite gives every Setup run a scratch -Workspace, -StateRoot, USERPROFILE and heartbeat
files and stubs the ScheduledTasks cmdlets in-process, but some of its child runs still READ the machine's real scheduled tasks (and
the meter fixture's restore can Disable a real MLV-DiskAutoReclaim / MLV-PwshAutoRepin that an operator enabled mid-run), one probe
looks for a key under the ambient profile, and one case looks up a UNC path of another machine. So the run happens ONLY on an
ephemeral GitHub-hosted runner (GITHUB_ACTIONS=true and RUNNER_ENVIRONMENT=github-hosted): a throwaway VM with no MLV task, no
operator and no owner profile. Anywhere else (a workstation, a lane, a self-hosted runner) the case is skipped with that reason;
run the .ps1 by hand there. On the runner the suite process also gets a scratch USERPROFILE, TEMP and TMP.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SUITE = ROOT / "tools" / "workstation" / "test-workstation-state.ps1"
PWSH = shutil.which("pwsh")
# The whole suite is about 460 s on a loaded workstation; the heavy job's cap is 50 min. A hang is ended here, well inside it.
SUITE_TIMEOUT_SEC = 1800
KILL_WAIT_SEC = 60
# The suite asserts about 1350 checks today. A run that reports RESULT fails=0 after far fewer DISTINCT passing checks skipped
# whole sections (a run that stopped early never prints RESULT at all), which this floor refuses. Repeated names count once.
MIN_DISTINCT_PASSES = 1000
_RESULT = re.compile(r"^RESULT fails=(\d+)$")
_SKIP_REASON = ("runs only on an ephemeral GitHub-hosted runner (GITHUB_ACTIONS=true, RUNNER_ENVIRONMENT=github-hosted): some suite "
                "cases read this machine's real scheduled tasks and look up a remote UNC path; run "
                "tools/workstation/test-workstation-state.ps1 by hand here")


def _hosted_runner(env: dict[str, str] | None = None) -> bool:
    """True only on an ephemeral GitHub-hosted runner (never on a workstation, a lane host or a self-hosted runner)."""
    env = os.environ if env is None else env
    return env.get("GITHUB_ACTIONS") == "true" and env.get("RUNNER_ENVIRONMENT") == "github-hosted"


def _suite_env(scratch: Path) -> dict[str, str]:
    """The suite process's environment: the ambient one with USERPROFILE, TEMP and TMP moved under ``scratch``."""
    env = dict(os.environ)
    for key, name in (("USERPROFILE", "home"), ("TEMP", "temp"), ("TMP", "temp")):
        folder = scratch / name
        folder.mkdir(parents=True, exist_ok=True)
        env[key] = str(folder)
    return env


def _stop_tree(proc: subprocess.Popen) -> list[str]:
    """Kill a timed-out suite and its descendants; return a note for every step that did not do its job (empty: reaped)."""
    notes: list[str] = []
    try:
        killed = subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=KILL_WAIT_SEC)
        if killed.returncode != 0:
            notes.append(f"taskkill /T exited {killed.returncode}: descendants of pid {proc.pid} may still run")
    except subprocess.TimeoutExpired:
        notes.append(f"taskkill /T did not return within {KILL_WAIT_SEC} s: descendants of pid {proc.pid} may still run")
    except OSError as exc:
        notes.append(f"taskkill could not be started ({exc!r}): descendants of pid {proc.pid} may still run")
    try:
        proc.wait(timeout=KILL_WAIT_SEC)
        return notes
    except subprocess.TimeoutExpired:
        notes.append(f"pid {proc.pid} still ran {KILL_WAIT_SEC} s after taskkill; killed it directly")
    try:
        proc.kill()
    except OSError as exc:
        notes.append(f"the direct kill of pid {proc.pid} failed ({exc!r})")
    try:
        proc.wait(timeout=KILL_WAIT_SEC)
    except subprocess.TimeoutExpired:
        notes.append(f"pid {proc.pid} was NOT reaped: it still ran {KILL_WAIT_SEC} s after the direct kill")
    return notes


def _run_suite(scratch: Path) -> tuple[int, str]:
    """Run the suite under ``scratch``; return (exit code, combined output).

    Output goes to a file, not a pipe: the suite's own cases start pwsh grandchildren (one sleeps 25 s after its parent
    exits), and a grandchild that inherited a pipe would hold communicate() open past any timeout. On a timeout the whole
    tree is killed and the run fails with the output so far and every kill step that did not do its job.
    """
    log = scratch / "suite-output.txt"
    argv = [PWSH or "pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SUITE),
            "-ScratchRoot", str(scratch / "root")]
    env = _suite_env(scratch)
    notes: list[str] = []
    with open(log, "wb") as out:
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT, cwd=str(ROOT), env=env)
        try:
            code: int | None = proc.wait(timeout=SUITE_TIMEOUT_SEC)
        except subprocess.TimeoutExpired:
            code = None
            notes = _stop_tree(proc)
    text = log.read_bytes().decode("utf-8", errors="replace")
    if code is None:
        cleanup = "".join(f"\ncleanup: {note}" for note in notes)
        raise AssertionError(f"the workstation suite did not finish within {SUITE_TIMEOUT_SEC} s{cleanup}\noutput so far:\n{text[-8000:]}")
    return code, text


def _judge(code: int, out: str) -> list[str]:
    """Every reason the suite run is not a pass (empty: it passed)."""
    lines = out.splitlines()
    problems: list[str] = []
    fails = [line for line in lines if line.startswith("FAIL ")]
    if fails:
        problems.append(f"{len(fails)} workstation check(s) failed:\n" + "\n".join(fails[:40]))
    results = [m.group(1) for m in (_RESULT.match(line) for line in lines) if m]
    if results != ["0"]:
        problems.append(f"the suite prints exactly one 'RESULT fails=0' line; got {results!r}")
    elif not lines or _RESULT.match(lines[-1]) is None:
        problems.append("the RESULT line is not the suite's last line")
    if code != 0:
        problems.append(f"the suite exited {code}")
    names = {line[len("PASS "):].strip() for line in lines if line.startswith("PASS ")}
    names.discard("")
    if len(names) < MIN_DISTINCT_PASSES:
        problems.append(f"only {len(names)} distinct passing checks (floor {MIN_DISTINCT_PASSES}): whole sections were skipped")
    return problems


class WorkstationStateSuiteTests(unittest.TestCase):
    def test_the_suite_file_keeps_the_result_and_exit_contract(self) -> None:
        # The behaviour test below reads exactly these: one RESULT line, exit 1 on any failure, exit 0 otherwise.
        text = SUITE.read_text(encoding="utf-8-sig")
        self.assertIn('Write-Host ("RESULT fails={0}" -f $script:Fails)', text)
        self.assertIn("if ($script:Fails -gt 0) { exit 1 }", text)
        self.assertTrue(text.rstrip().endswith("exit 0"), "the suite ends with exit 0")
        # Hermetic by contract: every run takes a scratch root (the wrapper passes one under its own temp folder).
        self.assertIn("param([string]$ScratchRoot = ''", text)

    @unittest.skipUnless(os.name == "nt", "the workstation setup script and its suite are Windows-only")
    def test_every_workstation_state_check_passes(self) -> None:
        if not _hosted_runner():
            self.skipTest(_SKIP_REASON)
        self.assertIsNotNone(PWSH, "pwsh is not on PATH: on a hosted Windows runner the workstation suite must run, not be skipped")
        with tempfile.TemporaryDirectory(prefix="ws-state-ci-", ignore_cleanup_errors=True) as tmp:
            code, out = _run_suite(Path(tmp))
        tail = "\n".join(out.splitlines()[-60:])
        self.assertEqual(_judge(code, out), [], tail)

    # ---- adversary r1 A1/A3/A4: off an ephemeral GitHub-hosted runner the suite never starts
    def test_r1_a1_the_suite_is_never_launched_off_a_github_hosted_runner(self) -> None:
        for label, env in {
            "workstation (no GITHUB_ACTIONS)": {},
            "self-hosted runner": {"GITHUB_ACTIONS": "true", "RUNNER_ENVIRONMENT": "self-hosted"},
            "actions without RUNNER_ENVIRONMENT": {"GITHUB_ACTIONS": "true"},
            "RUNNER_ENVIRONMENT alone": {"RUNNER_ENVIRONMENT": "github-hosted"},
        }.items():
            with self.subTest(label), mock.patch.dict(os.environ, env, clear=True), \
                    mock.patch(f"{__name__}._run_suite") as run:
                result = unittest.TestResult()
                WorkstationStateSuiteTests("test_every_workstation_state_check_passes").run(result)
                self.assertEqual(len(result.skipped), 1, label)
                run.assert_not_called()
        self.assertTrue(_hosted_runner({"GITHUB_ACTIONS": "true", "RUNNER_ENVIRONMENT": "github-hosted"}))

    # ---- adversary r1 A3: the suite process gets a scratch USERPROFILE, TEMP and TMP
    def test_r1_a3_the_suite_process_gets_a_scratch_profile_and_temp(self) -> None:
        seen: dict[str, object] = {}

        def fake_popen(argv, **kwargs):
            seen.update(kwargs)
            kwargs["stdout"].write(b"RESULT fails=0\n")
            return _FakeProc(waits=[0])

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(subprocess, "Popen", fake_popen):
            scratch = Path(tmp)
            _run_suite(scratch)
            env = seen["env"]
            for key in ("USERPROFILE", "TEMP", "TMP"):
                self.assertTrue(Path(env[key]).is_relative_to(scratch), f"{key}={env[key]}")

    # ---- adversary r1 A2: a timed-out suite is stopped, every failed kill step is named, and the output so far is kept
    def _timeout_case(self, run_effect, waits: list) -> tuple[str, "_FakeProc"]:
        proc = _FakeProc(waits=[subprocess.TimeoutExpired("pwsh", 1)] + waits)

        def fake_popen(argv, **kwargs):
            kwargs["stdout"].write(b"PASS before timeout\n")
            return proc

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(subprocess, "Popen", fake_popen), \
                mock.patch.object(subprocess, "run", side_effect=run_effect):
            with self.assertRaises(AssertionError) as caught:
                _run_suite(Path(tmp))
        return str(caught.exception), proc

    def test_r1_a2_a_taskkill_that_fails_is_named_and_the_root_is_killed_directly(self) -> None:
        still = subprocess.TimeoutExpired("pwsh", 60)
        msg, proc = self._timeout_case(lambda *a, **k: subprocess.CompletedProcess(a, 128), [still, still])
        self.assertIn("PASS before timeout", msg)
        self.assertIn("taskkill /T exited 128", msg)
        self.assertEqual(proc.kills, 1)
        self.assertIn("was NOT reaped", msg)

    def test_r1_a2_a_taskkill_that_hangs_is_named(self) -> None:
        def hang(*a, **k):
            raise subprocess.TimeoutExpired("taskkill", 60)

        msg, proc = self._timeout_case(hang, [0])
        self.assertIn("PASS before timeout", msg)
        self.assertIn("taskkill /T did not return", msg)
        self.assertEqual(proc.kills, 0)

    def test_r1_a2_a_taskkill_that_cannot_start_keeps_the_output_and_still_kills(self) -> None:
        def missing(*a, **k):
            raise FileNotFoundError("taskkill")

        msg, proc = self._timeout_case(missing, [subprocess.TimeoutExpired("pwsh", 60), 0])
        self.assertIn("PASS before timeout", msg)
        self.assertIn("taskkill could not be started", msg)
        self.assertEqual(proc.kills, 1)
        self.assertNotIn("NOT reaped", msg)

    # ---- adversary r1 A6: the floor counts distinct passing checks, and RESULT must close the run
    def test_r1_a6_repeated_blank_or_reordered_pass_lines_do_not_meet_the_floor(self) -> None:
        ok = "".join(f"PASS check {i}\n" for i in range(MIN_DISTINCT_PASSES)) + "RESULT fails=0\n"
        self.assertEqual(_judge(0, ok), [])
        for label, out in {
            "one name repeated": "PASS documented-check\n" * MIN_DISTINCT_PASSES + "RESULT fails=0\n",
            "blank names": "PASS \n" * MIN_DISTINCT_PASSES + "RESULT fails=0\n",
            "vertical-tab separators": "PASS documented-check\x0b" * MIN_DISTINCT_PASSES + "\nRESULT fails=0\n",
            "summary first": "RESULT fails=0\n" + "".join(f"PASS check {i}\n" for i in range(MIN_DISTINCT_PASSES)),
            "one short": "".join(f"PASS check {i}\n" for i in range(MIN_DISTINCT_PASSES - 1)) + "RESULT fails=0\n",
            "two summaries": ok + "RESULT fails=0\n",
            "a FAIL line": "FAIL x\n" + ok,
        }.items():
            with self.subTest(label):
                self.assertNotEqual(_judge(0, out), [])
        self.assertNotEqual(_judge(1, ok), [])


class _FakeProc:
    """A Popen double: wait() returns or raises the scripted values in order; kill() is counted."""

    def __init__(self, waits: list) -> None:
        self.pid = 1234
        self.kills = 0
        self._waits = list(waits)

    def wait(self, timeout=None):
        value = self._waits.pop(0)
        if isinstance(value, BaseException):
            raise value
        return value

    def kill(self) -> None:
        self.kills += 1


if __name__ == "__main__":
    unittest.main()
