"""CI-MQ-SELF-HOSTED-RUNNERS-1 r3: a machine-dependent skip fails a Windows CI job and stays a skip everywhere else."""

from __future__ import annotations

import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene import ci_unittest_shard as shard
from tools.repo_hygiene import hosted_windows_skips as skips

ROOT = Path(__file__).resolve().parents[2]
CI = {"GITHUB_ACTIONS": "true"}
MACHINE_REASON = "every drive letter is in use"

# Skips that hosted Windows runners take themselves (runs 51926877827, 51928445772, 51901725865): the
# unittest reasons as logged, the pytest ones read from the skipped tests' source. None may become a failure.
HOSTED_SKIPS = (
    "Pillow + numpy are required",
    "SKIPPED: Start-CaptureWorker's setsid branch exists only on POSIX (os.name=nt); hosted Ubuntu CI executes it",
    "origin/master already carries this lint; the previous PR head is no longer a baseline",
    "exercises the real Get-HostLoadSnapshot on a host where its Windows-only CIM collection is expected to fail -- on Windows itself "
    "collection normally succeeds, so that path is covered by HostLoadSnapshotTests above instead.",
    "needs POSIX FIFOs; the hosted ubuntu shards run this",
    "Unix fixed-path ownership and ancestry",
    "this host has no Pillow/numpy to prove the SUCCESS leg against",
    "this host cannot create a symbolic link (no Developer Mode, not elevated)",
    "the ps path is for platforms without /proc (macOS)",
    "the non-Windows contract is only observable off Windows",
    "the escape needs /proc/<pid>/environ tag discovery (Linux) and POSIX env/sleep",
    "real doctrine bus checkout not present",
    "live compare-result artifact is generated and ignored on clean checkouts",
    "this host's time zone has no offset change in 2026, so a local-time subtraction cannot be wrong here",
    "both lints are byte-identical to the baseline's at e1074107; nothing to compare",
    "runs only on a hosted pull_request event, where the PR's commit range is known",
    "the executable bit is a POSIX file mode",
    "8.3 short names are disabled on this volume",
    "this file system cannot hold a directory with that name",
    "the control run did not start the planted gpg on this git/platform, so 'absent' would prove nothing",
    "the machine heavy-slot is not installed at C:\\ProgramData\\HeavySlot\\heavy-slot.ps1",
    'NTFS forbids " TAB and LF in a file name; the NUL-format assertion in the first test is the Windows case',
    "a bind mount is a POSIX construct",
    "NTFS cannot hold a line feed in a file name",
)
# Timing and network verdicts: not certain to run on any machine, so they stay skips.
VERDICT_SKIPS = (
    "EXIT_HOLD_INCONCLUSIVE: no child-side exit time (x)",
    "PRECONDITION_UNMET the injected stall site was never reached",
    "local ultra-magnus-agent.ps1 double did not start in time",
    "this host failed the TEST-NET UNC stat fast; no resolution timeout happened",
    "too close to the top of the hour for a deterministic window",
)


class RefusalTests(unittest.TestCase):
    def test_only_a_windows_github_actions_job_refuses_a_machine_skip(self) -> None:
        for environ, platform, refused in (
            (CI, "win32", True),
            (CI, "linux", False),
            ({}, "win32", False),
            ({"GITHUB_ACTIONS": ""}, "win32", False),
            ({"GITHUB_ACTIONS": "false"}, "win32", False),
        ):
            with self.subTest(environ=environ, platform=platform):
                got = skips.refusal(MACHINE_REASON, environ, platform)
                self.assertEqual(got is not None, refused, got)
                if refused:
                    self.assertIn(skips.MARKER, got)
                    self.assertIn(MACHINE_REASON, got)
                    self.assertIn("at least one free drive letter", got)

    def test_no_skip_a_hosted_runner_takes_and_no_timing_verdict_is_refused(self) -> None:
        for reason in HOSTED_SKIPS + VERDICT_SKIPS:
            with self.subTest(reason=reason):
                self.assertIsNone(skips.refusal(reason, CI, "win32"))

    def test_every_row_still_names_the_text_of_a_real_skip(self) -> None:
        # A reworded skip reason would take its test out of the table without a sound.
        sources = []
        for folder in ("tests/coordination", "tests/docs", "tools/coordination", "tools/repo_hygiene"):
            sources += [p for p in (ROOT / folder).glob("test_*.py") if p.name != Path(__file__).name]
        text = "\n".join(p.read_text(encoding="utf-8") for p in sources)
        stale = [row for row, _need in skips.MACHINE_SKIPS if row not in text]
        self.assertEqual(stale, [], "no test module holds this skip text any more: change the row with the reason")
        self.assertEqual(len({row for row, _need in skips.MACHINE_SKIPS}), len(skips.MACHINE_SKIPS))


class ShardRunnerTests(unittest.TestCase):
    def run_shard(self, environ: dict[str, str], reason: str) -> tuple[int, str]:
        class InTest(unittest.TestCase):
            def test_skips(self) -> None:
                self.skipTest(reason)

            def test_skips_in_a_subtest(self) -> None:
                with self.subTest(row=1):
                    self.skipTest(reason)

        class InSetUpClass(unittest.TestCase):
            @classmethod
            def setUpClass(cls) -> None:
                raise unittest.SkipTest(reason)

            def test_never_runs(self) -> None:
                raise AssertionError("setUpClass skips")

        @unittest.skipIf(True, reason)
        class Decorated(unittest.TestCase):
            def test_never_runs(self) -> None:
                raise AssertionError("the class is skipped")

        members = [t for case in (InTest, InSetUpClass, Decorated) for t in unittest.defaultTestLoader.loadTestsFromTestCase(case)]
        stream = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()):
            code = shard.run_shard(members, "windows", 1, 1, environ=environ, stream=stream)
        return code, stream.getvalue()

    @unittest.skipUnless(sys.platform == "win32", "the rule is for Windows jobs; the platform row above covers the rest")
    def test_a_machine_skip_fails_the_shard_in_every_place_unittest_can_skip(self) -> None:
        code, log = self.run_shard(CI, MACHINE_REASON)
        self.assertEqual(code, 1, log)
        self.assertRegex(log, r"FAILED \(failures=4\)")
        self.assertEqual(log.count(f"AssertionError: {skips.MARKER}"), 4, log)

    def test_the_same_skips_pass_on_a_developer_machine(self) -> None:
        code, log = self.run_shard({}, MACHINE_REASON)
        self.assertEqual((code, skips.MARKER in log), (0, False), log)
        self.assertRegex(log, r"OK \(skipped=4\)")

    def test_a_skip_that_hosted_runners_take_passes_in_ci(self) -> None:
        code, log = self.run_shard(CI, "Pillow + numpy are required")
        self.assertEqual((code, skips.MARKER in log), (0, False), log)


class PytestJobTests(unittest.TestCase):
    """The real conftest.py of each pytest directory, in a scratch copy of the tree with one probe module."""

    PROBE = (
        "import unittest\n"
        "import pytest\n"
        "def test_call(): pytest.skip('no free drive letter')\n"
        "@pytest.mark.skipif(True, reason='node is not on PATH')\n"
        "def test_mark(): raise AssertionError('skipped')\n"
        "@pytest.fixture\n"
        "def made(): pytest.skip('no symlink rights on this host')\n"
        "def test_fixture(made): raise AssertionError('skipped')\n"
        "class Case(unittest.TestCase):\n"
        "    def test_unittest(self): self.skipTest('git unavailable')\n"
        "def test_hosted_too(): pytest.skip('Pillow + numpy are required')\n"
        "@pytest.mark.xfail(reason='no free drive letter')\n"
        "def test_expected(): raise AssertionError('open')\n"
        "def test_runs(): pass\n"
    )

    def run_probe(self, folder: str, ci: bool) -> tuple[int, str]:
        with tempfile.TemporaryDirectory(prefix="machine-skips-") as td:
            root = Path(td)
            for name in (f"{folder}/conftest.py", "tools/coordination/fast_git_path.py", "tools/repo_hygiene/hosted_windows_skips.py"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)
            probe = root / folder / "test_probe.py"
            probe.write_text(self.PROBE, encoding="utf-8")
            env = {k: v for k, v in os.environ.items() if k not in ("GITHUB_ACTIONS", "PYTEST_ADDOPTS")}
            if ci:
                env["GITHUB_ACTIONS"] = "true"
            done = subprocess.run(
                [sys.executable, "-m", "pytest", "-q", "-rs", "-p", "no:cacheprovider", "--rootdir", str(root), str(probe)],
                cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
            )
        return done.returncode, done.stdout + done.stderr

    def test_a_machine_skip_fails_the_pytest_jobs_and_only_there(self) -> None:
        for folder in ("tests/coordination", "tests/docs", "tools/coordination"):
            with self.subTest(folder=folder, ci=False):
                code, out = self.run_probe(folder, ci=False)
                self.assertEqual(code, 0, out)
                self.assertRegex(out, r"1 passed, 5 skipped, 1 xfailed")
            with self.subTest(folder=folder, ci=True):
                code, out = self.run_probe(folder, ci=True)
                if sys.platform != "win32":
                    self.assertEqual(code, 0, out)
                    continue
                self.assertEqual(code, 1, out)
                counts = {kind: int(n) for n, kind in re.findall(r"(\d+) (failed|passed|skipped|xfailed|errors?)\b", out.strip().splitlines()[-1])}
                self.assertEqual((counts.get("failed", 0) + counts.get("errors", 0) + counts.get("error", 0), counts["passed"], counts["skipped"], counts["xfailed"]),
                                 (4, 1, 1, 1), out)
                self.assertIn(skips.MARKER, out)


if __name__ == "__main__":
    unittest.main()
