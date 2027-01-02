"""CI-MQ-SELF-HOSTED-RUNNERS-1 r3: a machine-dependent skip fails a Windows CI job and stays a skip everywhere else."""

from __future__ import annotations

import concurrent.futures
import configparser
import contextlib
import importlib.util
import io
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import ci_unittest_shard as shard
from tools.repo_hygiene import hosted_windows_skips as skips

ROOT = Path(__file__).resolve().parents[2]
CI = {"GITHUB_ACTIONS": "true"}
MACHINE_REASON = "every drive letter is in use"
MODULE_SKIP = "tests/coordination/test_heavy_slot_exclusive_short_order.py"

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
    "-agent.ps1 double did not start in time",
    "this host failed the TEST-NET UNC stat fast; no resolution timeout happened",
    "too close to the top of the hour for a deterministic window",
)
# r4 (sol r3 blocker 2 and its siblings): skips that on Windows happen only because PowerShell 7 is missing.
NO_PWSH_SKIPS = (
    "needs PowerShell 7",
    "the build guard is a Windows PowerShell 7 tool",
    "the build logs are written by Windows PowerShell 7 tools",
    "the heavy-slot A/B tools are Windows PowerShell 7 tools",
    "the dispatch log is written by a Windows PowerShell 7 tool",
    "the Windows error mode (SetErrorMode / GetErrorMode) exists only on the Windows venue",
    "the builtin fsmonitor daemon and the PowerShell helpers are exercised on the Windows venue only",
    "named pipes and pwsh are Windows-only here",
    "a read-only attribute blocks File.Delete only on Windows; on POSIX the delete succeeds and nothing is left behind",
    "the step's sort order is pinned on Windows, where it runs",
    "the venue stage chain stages Windows builds",
)


def _env_without_avx2_kill_switches() -> dict[str, str]:
    """This process's environment without the per-kernel AVX2 switches, so a gate row sets its own."""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith("MLVAPP_DISABLE_AVX2_")}


# The sorted list of (file, trimmed line) that route_writer_rows finds in the tracked and unignored files under tests,
# src and platform. The self-hosted gate in tools/testing/check-expected-failures.ps1 reads the record that this line
# prints. When the list changes, test_every_writer_of_a_route_record_is_pinned fails, and its message says what to do.
# This is a plain text search, not a C++ reader: it is there for a writer that somebody adds without thinking of the
# gate, and it can miss one that is put together from pieces or spelled with escapes.
ROUTE_WRITERS = [
    (
        "tests/pipeline/test_dual_iso_pipeline.cpp",
        r'std::fprintf(stderr, "[mix-chroma-routes] test=%s avx2=%d route1=RUN route2=%s\n",',
    ),
]
NEW_WRITER = (
    "a line that names a route state is new or changed. Teach tools/testing/check-expected-failures.ps1 the form and "
    "test it here, then add the line to ROUTE_WRITERS"
)
# A backslash (in strict ISO modes also the trigraph ??/) at the end of a line carries it over; GCC allows blanks behind.
CARRIED_LINE = re.compile(r"(?:\\|\?\?/)[ \t\v\f\0]*\n")
# A tag counts only with a quote mark before it in its line, so `return costs[count-routes];` is not listed.
ROUTE_STATE = re.compile(r"(?i)route(?:\d+|%[^=\n]*)\s*=|\".*-routes\]|route.*\bSKIPPED\b|\bSKIPPED\b.*route")


def source_tree_files() -> list[str]:
    """Every file under tests, src and platform that git tracks or would add, so no build output."""
    done = subprocess.run(
        ["git", "-C", str(ROOT), "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "tests", "src", "platform"],
        env={k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}, check=True, capture_output=True, timeout=120,
    )
    return [name for name in done.stdout.decode("utf-8").split("\0") if name and (ROOT / name).is_file()]


def route_writer_rows(root: Path, names: list[str]) -> list[tuple[str, str]]:
    """Each line that names a route state in the files ``names`` below ``root``, as (file, line). Every file is read as
    UTF-8 text, whatever its ending, and a comment counts like code."""
    found = []
    for name in names:
        text = CARRIED_LINE.sub("", (root / name).read_text(encoding="utf-8", errors="replace"))
        if "route" in text.lower():
            found += [(name, line.strip()) for line in text.split("\n") if ROUTE_STATE.search(line)]
    return sorted(found)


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

    def test_every_skip_for_a_missing_powershell_7_is_refused_on_windows_only(self) -> None:
        for reason in NO_PWSH_SKIPS:
            with self.subTest(reason=reason):
                self.assertIn(skips.MARKER, skips.refusal(reason, CI, "win32") or "no refusal")
                self.assertIsNone(skips.refusal(reason, CI, "linux"))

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

        return self.run_classes(environ, InTest, InSetUpClass, Decorated)

    def run_classes(self, environ: dict[str, str], *cases: type[unittest.TestCase]) -> tuple[int, str]:
        members = [t for case in cases for t in unittest.defaultTestLoader.loadTestsFromTestCase(case)]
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

    @unittest.skipUnless(sys.platform == "win32", "the rule is for Windows jobs; the platform row above covers the rest")
    def test_the_real_cuda_guard_classes_fail_the_shard_without_powershell_7(self) -> None:
        # sol r3 blocker 2, exact input: on b89bb540 these two classes gave skips and exit code 0.
        spec = importlib.util.spec_from_file_location("cuda_package_without_pwsh", ROOT / "tools/repo_hygiene/test_windows_release_cuda_dll_package.py")
        module = importlib.util.module_from_spec(spec)
        with mock.patch.object(shutil, "which", return_value=None):
            spec.loader.exec_module(module)
        cases = (module.BuildScriptCudaRootGuardTests, module.AmazeBuildScriptCudaRootGuardTests)
        code, log = self.run_classes(CI, *cases)
        self.assertEqual((code, "skipped=" in log), (1, False), log)
        self.assertIn(f"AssertionError: {skips.MARKER}", log)
        self.assertEqual(self.run_classes({}, *cases)[0], 0)

    def test_the_same_skips_pass_on_a_developer_machine(self) -> None:
        code, log = self.run_shard({}, MACHINE_REASON)
        self.assertEqual((code, skips.MARKER in log), (0, False), log)
        self.assertRegex(log, r"OK \(skipped=4\)")

    def test_a_skip_that_hosted_runners_take_passes_in_ci(self) -> None:
        code, log = self.run_shard(CI, "Pillow + numpy are required")
        self.assertEqual((code, skips.MARKER in log), (0, False), log)


# r5 (CI-integrity sol r4): what no runner machine may hand to a Python test job. An empty value reads as unset.
# PYTHONINSPECT: with stdin on NUL a failing run can end with code 0. PYTHONOPTIMIZE: a helper's assert is dropped.
# PYTHONPATH: another folder's modules in front of the installed ones.
HANDED_DOWN = ("PYTEST_ADDOPTS", "PYTEST_PLUGINS", "PYTHONINSPECT", "PYTHONOPTIMIZE", "PYTHONPATH")
# The jobs that are kept ready for a self-hosted machine and run Python tests.
PYTHON_TEST_JOBS = {
    "repo-hygiene-python-windows-shard",
    "repo-hygiene-python-windows-containment",
    "repo-hygiene-python-windows-coordination-heavy",
    "repo-hygiene-python-windows-slot-heavy",
    "repo-hygiene-python-windows-guardrails-heavy",
    "repo-hygiene-python-windows-unittest-heavy",
}
PYTEST_FOLDERS = ("tests/coordination", "tests/docs", "tools/coordination")
# A run of two passing tests that was narrowed: label, handed-down environment, command line, what the refusal
# names, and what the same run prints on a developer machine. {probe} is the probe module's path.
NARROWED_RUNS = (
    ("collect-only handed down", {"PYTEST_ADDOPTS": "--collect-only"}, (), "PYTEST_ADDOPTS", "2 tests collected"),
    ("deselect handed down", {"PYTEST_ADDOPTS": "--deselect={probe}::test_runs"}, (), "PYTEST_ADDOPTS", "1 passed, 1 deselected"),
    ("plugin handed down", {"PYTEST_PLUGINS": "drop_plugin"}, (), "PYTEST_PLUGINS", "1 passed"),
    ("collect-only typed", {}, ("--collect-only",), "--collect-only", "2 tests collected"),
    ("setup-only typed", {}, ("--setup-only",), "--setup-only", "no tests ran"),
    ("setup-plan typed", {}, ("--setup-plan",), "--setup-plan", "no tests ran"),
    ("fixtures typed", {}, ("--fixtures",), "--fixtures", "no tests ran"),
    ("fixtures-per-test typed", {}, ("--fixtures-per-test",), "--fixtures-per-test", "no tests ran"),
)


# r6 (fable r5): what no runner machine may hand to a job that calls qmake and make, and the value the job sets instead.
# Measured with Qt 6.10.2 and MinGW 13.1: each of these made qmake and make end with 0 without the program the job needs.
# An empty MAKE does that too, so it names the program. -nocache also covers the .qmake.conf, .qmake.cache and
# .qmake.super files that qmake looks for in every folder above the project.
BUILD_VALUES = {
    "MAKEFLAGS": "",
    "GNUMAKEFLAGS": "",
    "MAKEFILES": "",
    "MAKE": "mingw32-make",
    "QMAKEFLAGS": "-nocache",
    "QMAKEFEATURES": "",
    "QMAKEPATH": "",
    "QMAKESPEC": "",
    "XQMAKESPEC": "",
}
CALLS_PYTHON_TESTS = r"-m (?:pytest|unittest|tools\.repo_hygiene\.ci_unittest_shard)\b"
CALLS_MAKE = r"make(?:\.exe)?\b"


def movable_jobs(workflow_text: str) -> dict[str, str]:
    """Each job that can run on a self-hosted machine or is kept ready for one, with its text without comments.

    CI-MQ-SELF-HOSTED-PYTHON-SETUP-1 r6: most of them are hosted until they are shown to pass and to fit there. They
    keep their self-hosted steps, so they stay in these checks and a changed runs-on alone brings them back safely.
    """
    workflow = re.sub(r"(?m)^[ \t]*#.*\n", "", workflow_text.replace("\r\n", "\n"))
    blocks = re.split(r"(?m)^  (?=[A-Za-z0-9_-]+:$)", workflow[workflow.index("\njobs:\n") :])[1:]
    marks = ("vars.CI_MQ_SELF_HOSTED", "runner.environment == 'self-hosted'")
    return {block.split(":", 1)[0]: block for block in blocks if any(mark in block for mark in marks)}


def handed_down_problems(workflow_text: str, calls: str, values: dict[str, str]) -> tuple[set[str], list[str]]:
    """The movable jobs whose text matches ``calls``, and where one of them lets a handed-down variable through."""
    checked = {job: block for job, block in movable_jobs(workflow_text).items() if re.search(calls, block)}
    problems: list[str] = []
    for job, block in checked.items():
        found = re.search(r"(?m)^    env:\n((?:      .*\n)+)", block)
        env = [line.strip() for line in found.group(1).splitlines()] if found else []
        for variable, value in values.items():
            if [line for line in env if line.startswith(f"{variable}:")] != [f'{variable}: "{value}"']:
                problems.append(f'{job}: the job env does not set {variable} to "{value}"')
            if re.search(rf"(?m)^ {{8,}}{variable}:|\$env:{variable}\b", block):
                problems.append(f"{job}: a step sets {variable} again")
    return set(checked), problems


# r6 (CI-integrity sol r5): the addopts of a pytest.ini above the checkout, and what two passing tests then print when the
# checkout has no settings file of its own.
OUTSIDE_SETTINGS = (
    ("--markers", "@pytest.mark.skipif"),
    ("-k test_one", "1 passed, 1 deselected"),
    ("--noconftest --collect-only", "2 tests collected"),
)
TEXTCONV_CONTROLS = (
    "tests/coordination/test_doctrine_outbox_routes.py::test_r4_a_committed_bare_layout_never_runs_its_textconv_driver",
    "tests/coordination/test_doctrine_outbox_routes.py::test_r5_a_driver_in_global_or_system_config_never_runs",
)
# r6 (sol r5): stands in for git in the control command of those tests only: it runs no driver and ends with a set code.
CONTROL_STAND_IN = """\
import os, subprocess
real_run = subprocess.run
def run(argv, *args, **kwargs):
    if isinstance(argv, list) and argv[1:] in (["-C", "fx", "log", "-p"], ["show", "HEAD"]):
        return subprocess.CompletedProcess(argv, int(os.environ["CONTROL_CODE"]), "", "")
    return real_run(argv, *args, **kwargs)
subprocess.run = run
"""


class PytestJobTests(unittest.TestCase):
    """The real conftest.py of each pytest directory, in a scratch copy of the tree with one probe module."""

    def run_below_outside_settings(self, row: tuple[str, bool]) -> tuple[int, str]:
        """Two passing tests in a CI job, in a checkout below a folder whose pytest.ini holds ``addopts``."""
        addopts, root_file = row
        with tempfile.TemporaryDirectory(prefix="outside-settings-") as td:
            (Path(td) / "pytest.ini").write_text(f"[pytest]\naddopts = {addopts}\n", encoding="utf-8")
            root = Path(td) / "work" / "checkout"
            names = ["tests/coordination/conftest.py", "tools/coordination/fast_git_path.py", "tools/repo_hygiene/hosted_windows_skips.py"]
            for name in names + ["pytest.ini"] * (root_file and (ROOT / "pytest.ini").exists()):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)
            (root / "tests/coordination/test_probe.py").write_text("def test_one(): pass\ndef test_runs(): pass\n", encoding="utf-8")
            env = {**os.environ, "GITHUB_ACTIONS": "true", **dict.fromkeys(HANDED_DOWN, "")}
            done = subprocess.run(
                [sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "tests/coordination"],
                cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
            )
        return done.returncode, done.stdout + done.stderr

    def test_a_settings_file_above_the_checkout_cannot_narrow_a_run(self) -> None:
        rows = [(addopts, root_file) for addopts, _without in OUTSIDE_SETTINGS for root_file in (False, True)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            results = dict(zip(rows, pool.map(self.run_below_outside_settings, rows), strict=True))
        for addopts, without in OUTSIDE_SETTINGS:
            with self.subTest(addopts=addopts, root_file=False):
                code, out = results[addopts, False]
                self.assertEqual(code, 0, out)
                self.assertIn(without, out)
                self.assertNotIn("2 passed", out)
            with self.subTest(addopts=addopts, root_file=True):
                code, out = results[addopts, True]
                self.assertEqual(code, 0, out)
                self.assertIn("2 passed", out)

    def test_the_root_pytest_ini_sets_nothing(self) -> None:
        settings = configparser.ConfigParser()
        self.assertEqual(settings.read(ROOT / "pytest.ini", encoding="utf-8"), [str(ROOT / "pytest.ini")])
        self.assertEqual({name: dict(settings[name]) for name in settings.sections()}, {"pytest": {}})

    def run_textconv_controls(self, control_code: int) -> tuple[int, str]:
        with tempfile.TemporaryDirectory(prefix="textconv-controls-") as td:
            (Path(td) / "control_stand_in.py").write_text(CONTROL_STAND_IN, encoding="utf-8")
            env = {**os.environ, "GITHUB_ACTIONS": "true", **dict.fromkeys(HANDED_DOWN, ""), "PYTHONPATH": td, "CONTROL_CODE": str(control_code)}
            done = subprocess.run(
                [sys.executable, "-m", "pytest", "-q", "-rs", "-p", "no:cacheprovider", "-p", "control_stand_in", *TEXTCONV_CONTROLS],
                cwd=ROOT, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
            )
        return done.returncode, done.stdout + done.stderr

    def test_a_failed_textconv_control_is_not_reported_as_a_missing_git_capability(self) -> None:
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            (failed_code, failed), (quiet_code, quiet) = pool.map(self.run_textconv_controls, (128, 0))
        with self.subTest("the control command failed: refused in Windows CI, skipped elsewhere, and names the code"):
            if sys.platform == "win32":
                self.assertEqual((failed_code, skips.MARKER in failed), (1, False), failed)
                self.assertRegex(failed, r"(?m)^6 failed")
            else:
                self.assertEqual((failed_code, skips.MARKER in failed), (0, False), failed)
                self.assertRegex(failed, r"(?m)^6 skipped")
            self.assertEqual(failed.count("the control command ended with code 128"), 6, failed)
        with self.subTest("the control ended with 0 and ran no driver: refused in a Windows job, a skip elsewhere"):
            if sys.platform == "win32":
                self.assertEqual(quiet_code, 1, quiet)
                self.assertRegex(quiet, r"(?m)^6 failed")
                self.assertIn("the runner needs a git that starts a configured textconv driver", quiet)
            else:
                self.assertEqual(quiet_code, 0, quiet)
                self.assertRegex(quiet, r"(?m)^6 skipped")

    def run_narrowed(self, folder: str, ci: bool, rows: tuple) -> list[tuple[int, str]]:
        """Each row's (exit code, output) from the folder's real conftest.py over a module of two passing tests."""
        with tempfile.TemporaryDirectory(prefix="narrowed-run-") as td:
            root = Path(td)
            for name in (f"{folder}/conftest.py", "tools/coordination/fast_git_path.py", "tools/repo_hygiene/hosted_windows_skips.py"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, root / name)
            (root / folder / "test_probe.py").write_text("def test_one(): pass\ndef test_runs(): pass\n", encoding="utf-8")
            (root / "drop_plugin.py").write_text("def pytest_collection_modifyitems(items): del items[1:]\n", encoding="utf-8")
            base = {k: v for k, v in os.environ.items() if k not in ("GITHUB_ACTIONS", *HANDED_DOWN)}
            if ci:
                base["GITHUB_ACTIONS"] = "true"
            probe = f"{folder}/test_probe.py"

            def run(row: tuple) -> tuple[int, str]:
                _label, extra, options, _named, _local = row
                env = {**base, **{k: v.format(probe=probe) for k, v in extra.items()}}
                done = subprocess.run(
                    [sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "--rootdir", str(root), probe, *options],
                    cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
                )
                return done.returncode, done.stdout + done.stderr

            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                return list(pool.map(run, rows))

    def test_a_narrowed_run_is_refused_in_a_ci_job_with_the_reason_named(self) -> None:
        for folder in PYTEST_FOLDERS:
            for row, (code, out) in zip(NARROWED_RUNS, self.run_narrowed(folder, True, NARROWED_RUNS), strict=True):
                with self.subTest(folder=folder, run=row[0]):
                    self.assertNotEqual(code, 0, out)
                    self.assertRegex(out, rf"CI_PYTEST_RUN_REFUSED: [^\n]*{re.escape(row[3])}")
                    self.assertNotIn(" passed", out)

    def test_the_same_runs_are_unchanged_outside_a_ci_job(self) -> None:
        for folder in PYTEST_FOLDERS:
            for row, (code, out) in zip(NARROWED_RUNS, self.run_narrowed(folder, False, NARROWED_RUNS), strict=True):
                with self.subTest(folder=folder, run=row[0]):
                    self.assertNotIn("CI_PYTEST_RUN_REFUSED", out)
                    self.assertIn(row[4], out)

    def test_the_empty_values_the_workflow_sets_run_every_test_in_ci(self) -> None:
        empty = (("empty values", {name: "" for name in HANDED_DOWN}, (), "", ""),)
        for folder in PYTEST_FOLDERS:
            with self.subTest(folder=folder):
                code, out = self.run_narrowed(folder, True, empty)[0]
                self.assertEqual(code, 0, out)
                self.assertIn("2 passed", out)

    def test_every_movable_python_test_job_empties_what_the_machine_hands_down(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        empty = dict.fromkeys(HANDED_DOWN, "")
        self.assertEqual(handed_down_problems(workflow, CALLS_PYTHON_TESTS, empty), (PYTHON_TEST_JOBS, []))
        self.assert_every_mutant_is_refused(workflow, CALLS_PYTHON_TESTS, empty)

    def test_every_movable_job_that_calls_make_sets_the_build_values(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        checked, problems = handed_down_problems(workflow, CALLS_MAKE, BUILD_VALUES)
        self.assertEqual(problems, [])
        # Every movable job is of one kind or the other, so no job drops out of both checks without a sound.
        self.assertEqual(checked | handed_down_problems(workflow, CALLS_PYTHON_TESTS, {})[0], set(movable_jobs(workflow)))
        self.assertEqual(checked, {"windows-product-oracles-part", "windows-gui-pilot", "batch-compile"})
        self.assert_every_mutant_is_refused(workflow, CALLS_MAKE, BUILD_VALUES)
        added = '  extra-build:\n    runs-on: ${{ vars.CI_MQ_SELF_HOSTED }}\n    steps:\n      - run: mingw32-make -j4\n'
        self.assertEqual(len(handed_down_problems(workflow + added, CALLS_MAKE, BUILD_VALUES)[1]), len(BUILD_VALUES))

    def assert_every_mutant_is_refused(self, workflow: str, calls: str, values: dict[str, str]) -> None:
        for job in sorted(handed_down_problems(workflow, calls, values)[0]):
            for variable, value in values.items():
                line = f'      {variable}: "{value}"\n'
                at = workflow.index(line, workflow.index(f"\n  {job}:\n"))
                for label, new in (("dropped", ""), ("given another value", f'      {variable}: "1"\n')):
                    with self.subTest(job=job, variable=variable, mutant=label):
                        problems = handed_down_problems(workflow[:at] + new + workflow[at + len(line) :], calls, values)[1]
                        self.assertEqual([p.split(":")[0] for p in problems], [job])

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
            # sol r3 blocker 2: a real module whose module-level skip for a missing pwsh happens during collection. The
            # option below only lets the probe's own rows run too; without it pytest stops at the collection error.
            module = root / folder / "test_module_skip.py"
            module.write_text("import shutil\nshutil.which = lambda *a, **k: None\n" + (ROOT / MODULE_SKIP).read_text(encoding="utf-8"), encoding="utf-8")
            env = {k: v for k, v in os.environ.items() if k not in ("GITHUB_ACTIONS", "PYTEST_ADDOPTS")}
            if ci:
                env["GITHUB_ACTIONS"] = "true"
            done = subprocess.run(
                [sys.executable, "-m", "pytest", "-q", "-rs", "-p", "no:cacheprovider", "--continue-on-collection-errors", "--rootdir", str(root), str(probe), str(module)],
                cwd=root, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
            )
        return done.returncode, done.stdout + done.stderr

    def test_a_machine_skip_fails_the_pytest_jobs_and_only_there(self) -> None:
        for folder in ("tests/coordination", "tests/docs", "tools/coordination"):
            with self.subTest(folder=folder, ci=False):
                code, out = self.run_probe(folder, ci=False)
                self.assertEqual(code, 0, out)
                self.assertRegex(out, r"1 passed, 6 skipped, 1 xfailed")
            with self.subTest(folder=folder, ci=True):
                code, out = self.run_probe(folder, ci=True)
                if sys.platform != "win32":
                    self.assertEqual(code, 0, out)
                    continue
                self.assertEqual(code, 1, out)
                counts = {kind: int(n) for n, kind in re.findall(r"(\d+) (failed|passed|skipped|xfailed|errors?)\b", out.strip().splitlines()[-1])}
                self.assertEqual((counts.get("failed", 0) + counts.get("errors", 0) + counts.get("error", 0), counts["passed"], counts["skipped"], counts["xfailed"]),
                                 (5, 1, 1, 1), out)
                self.assertIn(f"{skips.MARKER}: this runner would skip the test: pwsh is not on PATH, so the installed heavy-slot", out)

    def test_oracle_steps_clear_omp_thread_controls(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        required_vars = (
            "OMP_NUM_THREADS",
            "OMP_NUM_THREADS_ALL",
            "OMP_THREAD_LIMIT",
            "OMP_MAX_ACTIVE_LEVELS",
            "MLVAPP_DISABLE_AVX2",
        )
        expected_clear = (
            "Remove-Item Env:OMP_NUM_THREADS, Env:OMP_NUM_THREADS_ALL, Env:OMP_THREAD_LIMIT, "
            "Env:OMP_MAX_ACTIVE_LEVELS, Env:MLVAPP_DISABLE_AVX2 "
            "-ErrorAction SilentlyContinue"
        )
        for step_name in (
            "Run console_tests --check-golden",
            "Run pipeline_tests --check-golden (bounded shards)",
            "Display parity (software GL required, never skipped)",
        ):
            with self.subTest(step=step_name):
                marker = f"- name: {step_name}\n"
                start = workflow.find(marker)
                self.assertNotEqual(start, -1, f"missing step {step_name}")
                run_idx = workflow.find("run: |", start)
                self.assertNotEqual(run_idx, -1, f"missing run block in {step_name}")
                first_cmd_line = workflow[run_idx:].splitlines()[1].strip()
                self.assertEqual(first_cmd_line, expected_clear)
                for var in required_vars:
                    self.assertIn(f"Env:{var}", first_cmd_line)

    def test_self_hosted_avx2_capability_skips_fail_closed(self) -> None:
        script = ROOT / "tools" / "testing" / "check-expected-failures.ps1"
        pwsh = shutil.which("pwsh")
        if not pwsh:
            self.skipTest("needs PowerShell 7")
        cases = (
            ("self-hosted", "[SKIP] DualIsoPipeline.HQ_FullBlendAvx2ByteIdentity - host lacks AVX2+FMA or MLVAPP_DISABLE_AVX2 is set\n", 1, "HQ_FullBlendAvx2ByteIdentity"),
            ("self-hosted", "[SKIP] DualIsoPipeline.PhaseE1_AMaZEEdgeDirectionAvx2ByteIdentity - host lacks AVX2+FMA or MLVAPP_DISABLE_AVX2 is set\n", 1, "PhaseE1_AMaZEEdgeDirectionAvx2ByteIdentity"),
            ("self-hosted", "\x1b[33m[SKIP]\x1b[0m DualIsoPipeline.AliasMap_Avx2Dispatch - AVX2 half not run: no GCC x86 AVX2+FMA host\n", 1, "AliasMap_Avx2Dispatch"),
            ("self-hosted", "[PASS] DualIsoPipeline.HQ_FullBlendAvx2ByteIdentity\n", 0, ""),
            ("github-hosted", "[SKIP] DualIsoPipeline.PhaseE1_AMaZEEdgeDirectionAvx2ByteIdentity - host lacks AVX2+FMA or MLVAPP_DISABLE_AVX2 is set\n", 0, ""),
        )
        with tempfile.TemporaryDirectory(prefix="avx2-skip-gate-") as td:
            manifest = Path(td) / "expected.txt"
            manifest.write_text("", encoding="utf-8")
            for idx, (runner_env, suite_text, expected_rc, expected_name) in enumerate(cases):
                with self.subTest(case=idx, runner_env=runner_env, expected_name=expected_name):
                    suite = Path(td) / f"suite-{idx}.txt"
                    suite.write_text(suite_text, encoding="utf-8")
                    env = {**_env_without_avx2_kill_switches(), "RUNNER_ENVIRONMENT": runner_env}
                    done = subprocess.run(
                        [pwsh, "-NoProfile", "-File", str(script), "-SuiteOutput", str(suite), "-Manifest", str(manifest)],
                        env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30,
                    )
                    self.assertEqual(done.returncode, expected_rc, done.stdout + done.stderr)
                    if expected_name:
                        self.assertIn(expected_name, done.stdout)

    def _run_expected_failures_check(
        self, suite_text: str, runner_env: str, extra_env: dict[str, str] | None = None
    ) -> subprocess.CompletedProcess[str]:
        script = ROOT / "tools" / "testing" / "check-expected-failures.ps1"
        pwsh = shutil.which("pwsh")
        if not pwsh:
            self.skipTest("needs PowerShell 7")
        with tempfile.TemporaryDirectory(prefix="avx2-route-gate-") as td:
            manifest = Path(td) / "expected.txt"
            manifest.write_text("", encoding="utf-8")
            suite = Path(td) / "suite.txt"
            suite.write_text(suite_text, encoding="utf-8")
            env = {**_env_without_avx2_kill_switches(), "RUNNER_ENVIRONMENT": runner_env, **(extra_env or {})}
            return subprocess.run(
                [pwsh, "-NoProfile", "-File", str(script), "-SuiteOutput", str(suite), "-Manifest", str(manifest)],
                env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
            )

    def test_self_hosted_avx2_skipped_route_and_kill_switch_fail_closed(self) -> None:
        ran = "[mix-chroma-routes] test=kernel avx2=1 route1=RUN route2=RUN\n"
        # The line tests/pipeline/test_dual_iso_pipeline.cpp prints when mix-chroma AVX2 alone is off.
        skipped = "[mix-chroma-routes] test=kernel avx2=0 route1=RUN route2=SKIPPED\n"
        coloured = "\x1b[36m[mix-chroma-routes]\x1b[0m test=kernel avx2=0 route1=RUN route2=\x1b[33mSKIPPED\x1b[0m\n"
        colon_coloured = "[mix-chroma-routes] test=kernel avx2=0 route1=RUN route2=\x1b[38:2::255:0:0mSKIPPED\x1b[0m\n"
        switch = "MLVAPP_DISABLE_AVX2_DUALISO_MIX_CHROMA"
        # (runner, suite text, extra environment, exit code, text the report must carry)
        cases = (
            ("self-hosted", skipped, {}, 1, "route2=SKIPPED"),
            ("self-hosted", coloured, {}, 1, "route2=SKIPPED"),
            ("self-hosted", colon_coloured, {}, 1, "route2=SKIPPED"),
            ("self-hosted", ran, {}, 0, ""),
            ("self-hosted", ran, {switch: "1"}, 1, switch),
            ("self-hosted", ran, {"MLVAPP_DISABLE_AVX2_DEBAYER": "1"}, 1, "MLVAPP_DISABLE_AVX2_DEBAYER"),
            ("self-hosted", ran, {switch: ""}, 0, ""),
            ("self-hosted", ran, {"MLVAPP_DISABLE_AVX2": "1"}, 0, ""),
            ("github-hosted", skipped, {}, 0, ""),
            ("github-hosted", coloured, {}, 0, ""),
            ("github-hosted", colon_coloured, {}, 0, ""),
            ("github-hosted", ran, {}, 0, ""),
            ("github-hosted", ran, {switch: "1"}, 0, ""),
            ("github-hosted", ran, {switch: ""}, 0, ""),
        )
        for idx, (runner_env, suite_text, extra_env, expected_rc, expected_text) in enumerate(cases):
            with self.subTest(case=idx, runner_env=runner_env, extra_env=extra_env):
                done = self._run_expected_failures_check(suite_text, runner_env, extra_env)
                self.assertEqual(done.returncode, expected_rc, done.stdout + done.stderr)
                if expected_text:
                    self.assertIn(expected_text, done.stdout)

    def test_self_hosted_skipped_route_report_matches_an_exact_oracle(self) -> None:
        # Generated lines, colour codes dropped in anywhere: the report must hold exactly the route records whose plain
        # text has AVX2 off or a skipped route, and none of the ordinary lines whose path carries that text.
        rng = random.Random(1197)
        codes = ("\x1b[0m", "\x1b[33m", "\x1b[1;31m", "\x1b[38;5;208m", "\x1b[38:2::255:0:0m")
        lines, oracle = [], {}
        for idx in range(300):
            states = [rng.choice(("RUN", "RUN", "SKIPPED", "RUN-OFF")) for _ in range(rng.randint(1, 3))]
            routes = " ".join(f"route{rng.randint(1, 12)}={state}" for state in states)
            record = rng.random() < 0.6
            if record:
                # One record in five follows text that had no line end of its own.
                before = rng.choice(("", "", "", "", "last words of stdout"))
                avx2 = rng.randint(0, 1)
                text = f"{before}[mix-chroma-routes] test=case{idx:03d} avx2={avx2} {routes}"
                if avx2 == 0 or set(states) != {"RUN"}:
                    oracle[idx] = text
            elif rng.random() < 0.3:
                # The tag and both fields in a folder name that ends where the state would begin.
                slash = rng.choice("/\\")
                text = f"[tmp] dll=C:{slash}[cache-routes] test=case{idx:03d} avx2={rng.randint(0, 1)} route{rng.randint(1, 12)}={slash}a.dll"
            elif rng.random() < 0.3:
                # All fields in a folder name behind a tag that is no route tag.
                tag = rng.choice(("[archive]", "[routes]", "[cache-routes-old]"))
                text = f"[tmp] dll=C:/{tag} test=case{idx:03d} avx2={rng.randint(0, 1)} {routes}/a.dll"
            else:
                before = rng.choice(("[gpu-export-parity] dll=C:\\scratch\\", "args=[-i C:/scratch/archive ", "", "[tmp] test=", "avx2=1 "))
                text = f"{before}case{idx:03d}{rng.choice((' ', '-', '/', '/[cache-routes] '))}{routes}{rng.choice((' baseline/input.bin', '-kept', ''))}"
            for _ in range(rng.randint(0, 6)):
                at = rng.randint(0, len(text))
                # Never split a code that is already in the line.
                if "\x1b" not in text[max(0, at - 20) : at]:
                    text = text[:at] + rng.choice(codes) + text[at:]
            lines.append(text)
        self.assert_exact_report(lines, list(oracle.values()))
        self.assert_exact_report([line for idx, line in enumerate(lines) if idx not in oracle], [])

    def assert_exact_report(self, lines: list[str], reported: list[str]) -> None:
        """One self-hosted run over ``lines``: it reports exactly the lines ``reported``, in order, and fails if there is one."""
        done = self._run_expected_failures_check("\n".join(lines) + "\n", "self-hosted")
        self.assertEqual([line[6:] for line in done.stdout.splitlines() if line.startswith("    ! ")], reported)
        self.assertEqual("FORBIDDEN SKIPPED ROUTES" in done.stdout, bool(reported), done.stdout)
        self.assertEqual(done.returncode, int(bool(reported)), done.stdout + done.stderr)

    def test_a_skipped_record_cut_off_anywhere_is_reported(self) -> None:
        # adversary r3 A2, all places: at the start of a line from the tag on, behind other text from avx2=0 on.
        cuts = []
        for before, first in (("", "[mix-chroma-routes]"), ("last words of stdout", "avx2=0")):
            for route1 in ("RUN", "SKIPPED"):
                record = f"{before}[mix-chroma-routes] test=kernel avx2=0 route1={route1} route2=SKIPPED"
                cuts += [record[:end].strip() for end in range(record.index(first) + len(first), len(record) + 1)]
        cuts = list(dict.fromkeys(cuts))
        self.assert_exact_report(cuts, cuts)

    def test_a_path_with_a_part_of_a_record_is_not_reported(self) -> None:
        # adversary r3 A1, both passes: folder names that each lack one part of a record, in three lines that print a path.
        parts = ("[cache-routes]", "test=a", "avx2=0", "route2=SKIPPED")
        names = [" ".join(parts[:at] + parts[at + 1 :]) for at in range(len(parts))]
        for part, others in (("test=a", ("test=", "test")), ("avx2=0", ("avx2=", "avx2=archive", "avx2")), ("route2=SKIPPED", ("route2", "route2 notes", "route2-notes", "route=SKIPPED", "routes"))):
            names += [" ".join(parts).replace(part, other) for other in others]
        printed = (
            "[RENDER-FAILURE] own mark 8192x8192 args=[-hide_banner -i C:/scratch/{}/qt_temp-ABC123/input.bin]: exit=1 ran=0 files=0 right=1",
            "[gpu-export-parity] dll=C:\\cuda\\{}\\igpu_recon_cuda.dll",
            "[RENDER-FAILURE]   [BATCH] RENDER_DUAL_ISO_ABORTED clip={} frames=0/3 partial_removed=none",
        )
        lines = [line.format(name) for name in names for line in printed]
        # adversary r3 A1, third pass: the folder name ends at the "=", so a slash stands where the state would be.
        for name in ("avx2=0 route2=", "avx2=1 route2=", "avx2=1 route1=RUN route2="):
            lines += [line.format(f"[cache-routes] test=a {name}") for line in printed[:2]]
        # adversary r4 A1: the first folder holds the tag and both fields, another folder holds the route field.
        for first, second in (("avx2=1 route2=", "archive route7=SKIPPED backup"), ("avx2=0 route2=", "archive route7=RUN backup"), ("avx2=0 old", "route2=SKIPPED"), ("avx2=1 old", "a route2")):
            for slash, line in zip("/\\", printed[:2], strict=True):
                lines.append(line.format(f"[cache-routes] test=a {first}{slash}{second}"))
        self.assert_exact_report(lines, [])

    def test_only_a_tag_that_ends_in_routes_makes_a_route_record(self) -> None:
        # adversary r5 A3, its exact input first: a folder that holds both fields and a route state behind another tag.
        states = ("avx2=1 route2=SKIPPED", "avx2=0 route2=SKIPPED", "avx2=0 route1=RUN route2=SKIPPED", "avx2=0 route1=RUN", "avx2=1 route1=RUN route2=RUN-OFF")
        places = (
            "[gpu-export-parity] dll=C:\\cuda\\{}\\igpu_recon_cuda.dll",
            "[RENDER-FAILURE] own mark 8192x8192 args=[-hide_banner -i C:/scratch/{}/input.bin]: exit=1 ran=0",
            "last words of stdout{}",
            "{}",
        )
        others = [place.format(f"{tag} test=a {state}") for place in places for tag in ("[archive]", "[routes]", "[cache-routes-old]", "[cache_routes]") for state in states]
        self.assert_exact_report(others, [])
        # Control: the same places and states behind a route tag are all reported.
        records = [place.format(f"{tag} test=a {state}") for place in places for tag in ("[mix-chroma-routes]", "[x-routes]") for state in states]
        self.assert_exact_report(records, records)

    def assert_gate_rows(self, rows: tuple[tuple[str, int, str], ...]) -> None:
        """Rows of (suite text, exit code, text the report must carry), each one its own self-hosted run."""
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            results = list(pool.map(lambda row: self._run_expected_failures_check(row[0], "self-hosted"), rows))
        for (suite_text, code, report), done in zip(rows, results, strict=True):
            with self.subTest(suite_text=suite_text):
                self.assertEqual(done.returncode, code, done.stdout + done.stderr)
                self.assertIn(report, done.stdout)
                if code == 0:
                    self.assertNotIn("FORBIDDEN", done.stdout)

    def test_a_path_that_holds_a_route_token_is_not_a_skipped_route(self) -> None:
        # sol r2 blocker, exact line: a temporary folder named `archive route2=SKIPPED baseline`. Then the four
        # writers that print a DLL path, each with the token inside a name and with the token between spaces.
        paths = ["[RENDER-FAILURE] own mark 8192x8192 args=[-hide_banner -i C:/scratch/archive route2=SKIPPED baseline/qt_temp-ABC123/input.bin]: exit=1 ran=0 files=0 right=1"]
        for tag in ("gpu-export-parity", "gpu-export-parity-matrix", "gpu-export-parity-negative", "gpu-export-amaze-matrix"):
            # The last two (adversary r3 A1): the folder also holds the tag, or the tag and one of the two fields.
            for folder in ("route2=SKIPPED-retained", "archive route2=SKIPPED baseline", "[cache-routes] route2=SKIPPED baseline", "[cache-routes] test=a route2=SKIPPED"):
                paths.append(f"[{tag}] dll=C:\\cuda\\{folder}\\igpu_recon_cuda.dll")
        paths.append(paths[0].replace("archive route2", "[cache-routes] route2"))
        paths.append("[RENDER-FAILURE]   [BATCH] RENDER_DUAL_ISO_ABORTED clip=[cache-routes] route2=SKIPPED frames=0/3 partial_removed=none")
        ran = "[mix-chroma-routes] test=kernel avx2=1 route1=RUN route2=RUN\n"
        self.assert_gate_rows(tuple((f"{line}\n{ran}", 0, "") for line in paths))

    def test_every_real_route_record_with_a_skipped_route_fails(self) -> None:
        record = ROUTE_WRITERS[0][1].split('"')[1].removesuffix(r"\n")
        rows = []
        # The names the writer is called with: the kernel test and a fixture clip's path.
        for name in ("kernel", "tests/fixtures/clips/tiny_dual_iso.mlv"):
            for route1, route2 in (("RUN", "SKIPPED"), ("SKIPPED", "RUN"), ("SKIPPED", "SKIPPED")):
                line = record.replace("route1=RUN", f"route1={route1}") % (name, 0, route2)
                report = f"    ! {line}\n"
                rows += [(f"{line}\n[PASS] A.B\n", 1, report), (f"[PASS] A.B\r\n{line}\r\n", 1, report), (f"[PASS] A.B\n{line}", 1, report)]
            rows.append((record % (name, 1, "RUN") + "\n", 0, ""))
        self.assert_gate_rows(tuple(rows))

    def test_a_line_that_may_hide_a_skipped_route_fails_and_is_named(self) -> None:
        skipped = "[mix-chroma-routes] test=kernel avx2=0 route1=RUN route2=SKIPPED"
        rows = (
            # The workflow joins stdout and stderr: a stdout without a last line end puts the record behind other text.
            (f"last words of stdout{skipped}\n", 1, skipped),
            # The same with a field in between (adversary r3 A3), and with another state.
            (f"last words of stdout{skipped}\n".replace("avx2=0", "avx2=0 team=4"), 1, "team=4"),
            (f"last words of stdout{skipped}\n".replace("SKIPPED", "OFF"), 1, "route2=OFF"),
            (f"last words of stdout{skipped}\n".replace("avx2=0", "avx2=1"), 1, "route2=SKIPPED"),
            # Only RUN itself is RUN (adversary r3 A2, third pass), and a state counts whatever stands behind it.
            *(
                (f"last words of stdout{skipped}\n".replace("avx2=0", "avx2=1").replace("SKIPPED", state), 1, f"route2={state}")
                for state in ("RUN-OFF", "RUN.OFF", "RUN/OFF", "run", "RUNNING", "", "SKIPPED[PASS] A.B", '"SKIPPED"')
            ),
            ("[mix-chroma-routes] test=kernel avx2=1 route1=RUN route2=run\n", 1, "route2=run"),
            # A path with a whole record in its name cannot be told from that.
            (f"[gpu-export-parity] dll=C:\\cuda\\{skipped}\\a.dll\n", 1, skipped),
            # Another state, a field missing, a field in between.
            ("[mix-chroma-routes] test=kernel avx2=0 route1=RUN route2=OFF\n", 1, "route2=OFF"),
            ("[mix-chroma-routes] test=kernel route1=RUN route2=SKIPPED\n", 1, "test=kernel route1=RUN"),
            ("[mix-chroma-routes] test=kernel avx2=0 team=4 route1=RUN route2=SKIPPED\n", 1, "team=4"),
            ("[other-routes] test=kernel\n", 1, "[other-routes]"),
            # A record behind other text whose routes all ran hides nothing.
            ("last words of stdout[mix-chroma-routes] test=kernel avx2=1 route1=RUN route2=RUN\n", 0, ""),
            ("last words of stdout[mix-chroma-routes] test=kernel avx2=1 route1=RUN route12=RUN\n", 0, ""),
        )
        self.assert_gate_rows(rows)

    def test_every_writer_of_a_route_record_is_pinned(self) -> None:
        self.assertEqual(route_writer_rows(ROOT, source_tree_files()), ROUTE_WRITERS, NEW_WRITER)

    def writer_rows(self, files: dict[str, str]) -> list[tuple[str, str]]:
        """What the search lists in a tree that holds ``files``."""
        with tempfile.TemporaryDirectory(prefix="route-writers-") as td:
            for name, text in files.items():
                (Path(td) / name).parent.mkdir(parents=True, exist_ok=True)
                (Path(td) / name).write_bytes(text.encode("utf-8"))
            return route_writer_rows(Path(td), list(files))

    def test_a_writer_is_listed_in_any_file_whatever_includes_it(self) -> None:
        # sol r4 blocker 1: a file that a source includes with a split line, behind a comment or with %:include. Then
        # files that nothing includes.
        includes = '#include \\\n"split.tpp"\n#include /* c */ "comment.tpp"\n%:include "digraph.tpp"\n'
        names = ("split.tpp", "comment.tpp", "digraph.tpp", "alone.tpp", "build_routes/route.inc", "notes.txt", "no_ending")
        files = {f"tests/pipeline/{name}": 'static void emit() { puts("route2=SKIPPED"); }\n' for name in names}
        rows = self.writer_rows({"tests/pipeline/main.cpp": includes, **files})
        self.assertEqual([name for name, _text in rows], sorted(files))

    def test_each_line_that_names_a_route_state_is_listed_once(self) -> None:
        seen = (
            'printf("[x] route3=%s", s);',
            'printf("[x] route%d=%s", n, s);',
            'printf("[x] route%" PRId64 "=%s", n, s);',
            'QStringLiteral("route%1=%2").arg(n);',
            'printf("[new-routes] half=%d", n);',
            'std::cerr << "[x] route" << n << "=SKIPPED";',
            'puts(on ? "all ran" : "SKIPPED: one route");',
            "// route3=OFF",
            """switch (c) { case'"': puts("route3=OFF"); }""",
            # sol r4 blocker 2: a raw text whose prefix is carried over to the next line.
            'puts(R\\\n"tag(say "route2=SKIPPED")tag");',
            'puts(u8R\\\n"tag(say "route2=SKIPPED")tag");',
            'puts("[x] test=k avx2=0 rou\\\nte2=SKI\\ \nPPED");',
            'puts("[x] test=k avx2=0 rou\\\r\nte2=OFF");',
            # sol r8: GCC also takes a vertical tab, a form feed or a NUL behind the backslash.
            'puts("[x] test=k avx2=0 rou\\\v\nte2=SKIPPED");',
            'puts("[x] test=k avx2=0 rou\\\f\nte2=SKIPPED");',
            'puts("[x] test=k avx2=0 rou\\\0\r\nte2=SKIPPED");',
            # In strict ISO C the trigraph ??/ is a backslash, so it carries a line over too.
            'puts("[x] test=k avx2=0 rou??/\nte2=SKIPPED");',
            'puts("[x] test=k avx2=0 rou??/ \r\nte2=OFF");',
        )
        for source in seen:
            with self.subTest(source=source):
                line = re.sub(r"(?:\\|\?\?/)[ \v\f\0]?\r?\n", "", source)
                self.assertEqual(self.writer_rows({"tests/a.cpp": f"int a;\n  {source}\nint b;\n"}), [("tests/a.cpp", line)])
        self.assertEqual(len(self.writer_rows({"tests/a.cpp": "// route3=OFF\n// route3=OFF\n"})), 2)
        for source in ('printf("[x] case=%s route=%d avx2=%d", c, r, a);', "// the frame is SKIPPED", "// SKIPPED\n// a route", "return costs[count-routes];"):
            with self.subTest(source=source):
                self.assertEqual(self.writer_rows({"tests/a.cpp": source}), [])

    def test_the_writer_search_matches_an_exact_oracle_on_generated_files(self) -> None:
        # Lines cut anywhere by a carrying backslash, quote and comment marks around them: exactly the writers are listed.
        rng = random.Random(1247)
        writers = ("route3=OFF", "route%d=%s", 'puts("[x-routes] n=1',"route 2: SKIPPED.", "(SKIPPED route")
        others = ("route=%d", "SKIPPED", "[x-routes", "int a = 1;", "")
        marks = ("", '"', "'", 'R"(', ')"', "/*", "*/", "// ", "1'000", "#include ")
        files, oracle = {}, []
        for idx in range(200):
            name, end, source = f"tests/{idx:03d}.txt", rng.choice(("\n", "\r\n")), ""
            for _ in range(rng.randint(1, 8)):
                writes = rng.random() < 0.4
                line = f"{rng.choice(marks)}{rng.choice(writers if writes else others)}{rng.choice(marks)}"
                if writes:
                    oracle.append((name, line.strip()))
                for at in sorted((rng.randint(0, len(line)) for _ in range(rng.randint(0, 3))), reverse=True):
                    line = f"{line[:at]}{rng.choice((chr(92), '??/'))}{rng.choice(('', ' ', chr(9), chr(11), chr(12), chr(0)))}{end}{line[at:]}"
                source += line + end
            files[name] = source
        self.assertEqual(self.writer_rows(files), sorted(oracle))


if __name__ == "__main__":
    unittest.main()
