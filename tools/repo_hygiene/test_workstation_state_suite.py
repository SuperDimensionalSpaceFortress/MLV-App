"""WORKSTATION-PS1-SUITES-CI-WIRE-1: hosted CI runs the workstation PowerShell suite.

tools/workstation/test-workstation-state.ps1 (about 1350 checks of tools/workstation/Setup-MlvWorkstation.ps1) was only ever run
by hand, so a regression in the workstation setup script reached master with nothing red. This wrapper runs the whole suite in
the windows repo-hygiene unittest job. The suite is hermetic by its own contract (its header, lines 9-10): every run gets a
scratch -Workspace, -StateRoot, USERPROFILE and heartbeat files, the ScheduledTasks cmdlets are stubbed in scope, and the ssh
probe is a test seam, so no real task, share, home folder, C:\\ProgramData path or network endpoint is touched.

The class is heavy (about 460 s on a loaded workstation), so it runs in its own part of the windows unittest heavy job
(tools/repo_hygiene/ci_unittest_heavy_set.json), not in the 7-way light partition.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SUITE = ROOT / "tools" / "workstation" / "test-workstation-state.ps1"
PWSH = shutil.which("pwsh")
# The whole suite is about 460 s on a loaded workstation; the heavy job's cap is 50 min. A hang is ended here, well inside it.
SUITE_TIMEOUT_SEC = 1800
KILL_WAIT_SEC = 60
# The suite asserts about 1350 checks today. A run that reports RESULT fails=0 after far fewer PASS lines skipped whole sections
# (a run that stopped early never prints RESULT at all), which this floor refuses.
MIN_PASS_LINES = 1000
_RESULT = re.compile(r"^RESULT fails=(\d+)\s*$")


def _run_suite(scratch: Path) -> tuple[int, str]:
    """Run the suite under ``scratch``; return (exit code, combined output).

    Output goes to a file, not a pipe: the suite's own cases start pwsh grandchildren (one sleeps 25 s after its parent
    exits), and a grandchild that inherited a pipe would hold communicate() open past any timeout. On a timeout the whole
    tree is killed and the run fails with the output so far.
    """
    log = scratch / "suite-output.txt"
    argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SUITE),
            "-ScratchRoot", str(scratch / "root")]
    with open(log, "wb") as out:
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT, cwd=str(ROOT))
        try:
            code = proc.wait(timeout=SUITE_TIMEOUT_SEC)
        except subprocess.TimeoutExpired:
            try:
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=KILL_WAIT_SEC)
            except subprocess.TimeoutExpired:
                pass
            try:
                proc.wait(timeout=KILL_WAIT_SEC)
            except subprocess.TimeoutExpired:
                pass
            code = None
    text = log.read_bytes().decode("utf-8", errors="replace")
    if code is None:
        raise AssertionError(f"the workstation suite did not finish within {SUITE_TIMEOUT_SEC} s; output so far:\n{text[-8000:]}")
    return code, text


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
        self.assertIsNotNone(PWSH, "pwsh is not on PATH: on Windows the workstation suite must run, not be skipped")
        with tempfile.TemporaryDirectory(prefix="ws-state-ci-", ignore_cleanup_errors=True) as tmp:
            code, out = _run_suite(Path(tmp))
        lines = out.splitlines()
        fails = [line for line in lines if line.startswith("FAIL ")]
        passes = sum(1 for line in lines if line.startswith("PASS "))
        results = [m.group(1) for m in (_RESULT.match(line) for line in lines) if m]
        tail = "\n".join(lines[-60:])
        self.assertEqual(fails, [], f"{len(fails)} workstation check(s) failed:\n" + "\n".join(fails[:40]))
        self.assertEqual(results, ["0"], f"the suite prints exactly one 'RESULT fails=0' line; got {results!r}\n{tail}")
        self.assertEqual(code, 0, f"the suite exited {code}\n{tail}")
        self.assertGreaterEqual(passes, MIN_PASS_LINES, f"only {passes} PASS lines: whole sections were skipped\n{tail}")


if __name__ == "__main__":
    unittest.main()
