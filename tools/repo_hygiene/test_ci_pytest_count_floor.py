"""CI-HYGIENE-PYTEST-RUN-PIN-1: a runtime test-count floor for the required pytest steps.

#948 (CI-TESTS-WALL-TIME-1) pins the heavy jobs' pytest commands as TEXT. Its adversary passes 8-10
showed text can be dodged: `function python { }`, job `PYTEST_ADDOPTS: --collect-only`, an attached
`-ktest_x`, a conftest that deselects. Each of those still lets pytest (or nothing) exit 0, but each
changes how many tests pytest REPORTS. So every required pytest step writes a junit xml report, and
the next step fails the job unless the report exists and its counts reach a committed per-step floor
(tools/repo_hygiene/ci_pytest_count_floor.json). These tests drive real pytest runs to prove it.
"""

from __future__ import annotations

import importlib
import json
import math
import os
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / ".github" / "workflows" / "tests.yml"
BASELINE = ROOT / "tools" / "repo_hygiene" / "ci_pytest_count_floor.json"
GUARDED_SHELL = (
    "pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "
    "\"$ErrorActionPreference = 'Stop'; $PSNativeCommandUseErrorActionPreference = $true; . '{0}'\""
)

# The required pytest steps: (job id, step id). Every `python -m pytest` in tests.yml is one of them.
EXPECTED_STEPS = {
    "shard8-guardrails": "repo-hygiene-python-windows-shard",
    "shard8-demote-factory-bridge": "repo-hygiene-python-windows-shard",
    "lane-containment": "repo-hygiene-python-windows-containment",
    "coordination-heavy": "repo-hygiene-python-windows-coordination-heavy",
    "slot-heavy": "repo-hygiene-python-windows-slot-heavy",
    "guardrails-heavy": "repo-hygiene-python-windows-guardrails-heavy",
}


def floor_module():
    return importlib.import_module("tools.repo_hygiene.ci_pytest_count_floor")


# The plugin each required step loads through its PYTEST_ADDOPTS; it writes <report>.floor.json from
# pytest's item objects (adversary r2 pass 4 A1: a setup-only run padded with fixture subtests read
# as 43 passed; pass 5 A1-A3: junit properties and attributes a conftest can forge).
PLUGIN = "tools.repo_hygiene.ci_pytest_floor_plugin"
# In the synthetic reports below, this marks a test whose call phase ran; record_from_junit turns
# each <testcase> into the record row the plugin would have written for it.
CALLED = '<properties><property name="synthetic-called" value="1" /></properties>'


def record_from_junit(report: str) -> str | None:
    import xml.etree.ElementTree as ET

    try:
        cases = list(ET.fromstring(report).iter("testcase"))
    except ET.ParseError:
        return None
    rows = []
    for case in cases:
        if not case.get("classname"):
            # A collection report (a module skipped or broken at import) is no test item, so the
            # real plugin writes no row for it (adversary r2 pass 6 A2).
            continue
        # The plugin's row names the test's FILE module; a junit classname may end in its class.
        parts = (case.get("classname") or "").split(".")
        while len(parts) > 1 and parts[-1][:1].isupper():
            parts.pop()
        module = ".".join(parts)
        rows.append({
            "module": module,
            "code": module,
            "key": f"{case.get('classname')}|{case.get('name')}",
            "reached": True,
            "called": case.find("properties/property[@name='synthetic-called']") is not None,
            "skipped": case.find("skipped") is not None,
            "failed": case.find("failure") is not None or case.find("error") is not None,
        })
    return json.dumps({"schema": "ci-pytest-floor-record.v2", "tests": rows})


def check(step: str, report: str | None, base: dict) -> list[str]:
    """floor_problems with the record the plugin would have written for this synthetic report."""
    return floor_module().floor_problems(step, report, base, None if report is None else record_from_junit(report) or "")


def junit(cases: list[str], tests: int | None = None) -> str:
    """A pytest-shaped junit report; each case is 'pass', 'skip', 'xfail', 'fail', 'error' or
    'uncalled' (an element pytest wrote although the test's call phase never ran: `--setup-only`).

    ``tests`` overrides the suite's ``tests`` total, which pytest counts from the call phase (plus
    one per subtest), so a run that never calls a test (`--setup-only`) totals only its skips."""
    skipped = sum(1 for kind in cases if kind in ("skip", "xfail"))
    tests = len(cases) if tests is None else tests
    body = []
    for i, kind in enumerate(cases):
        inner = {
            "pass": CALLED,
            "uncalled": "",
            "skip": '<skipped type="pytest.skip" message="s">s</skipped>',
            "xfail": CALLED + '<skipped type="pytest.xfail" message="x" />',
            "fail": CALLED + '<failure message="f">f</failure>',
            "error": '<error message="e">e</error>',
        }[kind]
        body.append(f'<testcase classname="tests.test_a" name="test_{i}" time="0.01">{inner}</testcase>')
    return (
        '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests">'
        f'<testsuite name="pytest" errors="0" failures="0" skipped="{skipped}" tests="{tests}" time="1">'
        + "".join(body)
        + "</testsuite></testsuites>"
    )


def baseline(min_reported: int, min_ran: int) -> dict:
    # A floor sits exactly the margin (2 tests, for counts this small) under its measurement.
    return {
        "schema": "ci-pytest-count-floor.v1",
        "steps": {
            "s": {
                "job": "j",
                "modules": ["tests.test_a", "test_suite"],
                "min_reported": min_reported,
                "min_ran": min_ran,
                "measured": {"run": 1, "head": "0" * 40, "reported": min_reported + 2, "ran": min_ran + 2},
                "reason": "test fixture",
            }
        },
    }


class CountFloorCheckerTests(unittest.TestCase):
    def check(self, report: str | None, base: dict, step: str = "s") -> list[str]:
        return check(step, report, base)

    def test_a_missing_report_fails(self) -> None:
        # `function python { }` replaces pytest with nothing: no report is written at all.
        problems = self.check(None, baseline(3, 3))
        self.assertTrue(problems)
        self.assertIn("missing", problems[0])

    def test_fewer_ran_tests_than_the_floor_fails(self) -> None:
        problems = self.check(junit(["pass", "skip", "skip"]), baseline(3, 3))
        self.assertTrue(problems)
        self.assertTrue(any("ran 1" in p for p in problems), problems)

    def test_fewer_reported_tests_than_the_floor_fails(self) -> None:
        # `-k`/`--deselect` drop tests from the report entirely.
        problems = self.check(junit(["pass"]), baseline(3, 1))
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_skips_and_xfails_do_not_count_as_ran(self) -> None:
        problems = self.check(junit(["pass", "xfail", "skip"]), baseline(3, 2))
        self.assertTrue(any("ran 1" in p for p in problems), problems)

    def test_a_report_at_or_above_the_floor_passes(self) -> None:
        self.assertEqual(self.check(junit(["pass", "pass", "skip"]), baseline(3, 2)), [])
        # Normal test additions only raise the counts, so they never fail.
        self.assertEqual(self.check(junit(["pass"] * 50), baseline(3, 2)), [])

    def test_testcases_the_suite_totals_never_called_do_not_count_as_ran(self) -> None:
        # Adversary r1 A1: `--setup-only` writes one empty <testcase> per test but its suite total
        # counts no call, so the elements alone read as 1332 passed tests.
        problems = self.check(junit(["pass"] * 4, tests=0), baseline(3, 3))
        self.assertTrue(any("ran 0" in p for p in problems), problems)
        # Subtests raise the suite total above the elements; the elements still bound ran.
        self.assertEqual(self.check(junit(["pass"] * 3, tests=9), baseline(3, 3)), [])

    def test_a_testcase_whose_call_phase_never_ran_does_not_count_as_ran(self) -> None:
        # Adversary r2 A1: a conftest forced setup-only and an autouse fixture ran one subtest per
        # test, so the suite total matched the empty elements; only the call-phase mark is ran.
        problems = self.check(junit(["uncalled"] * 4, tests=4), baseline(3, 3))
        self.assertTrue(any("ran 0" in p for p in problems), problems)
        problems = self.check(junit(["pass", "uncalled", "uncalled", "uncalled"]), baseline(3, 3))
        self.assertTrue(any("ran 1" in p for p in problems), problems)

    def test_the_checker_reads_the_mark_the_plugin_writes(self) -> None:
        plugin = importlib.import_module(PLUGIN)
        self.assertEqual(plugin.RECORD_SCHEMA, floor_module().RECORD_SCHEMA)
        report = Path("x", "pytest-floor-s.xml")
        self.assertEqual(plugin.record_path(report), floor_module().record_path(report))
        self.assertEqual(plugin.record_path(report).name, "pytest-floor-s.floor.json")

    def test_a_repeated_test_identity_counts_once(self) -> None:
        # Adversary r2 A2: one test collected 43 times under its own name cleared a floor of 43.
        one = '<testcase classname="tests.test_a" name="test_0" time="0.01">' + CALLED + "</testcase>"
        report = (
            '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests"><testsuite name="pytest" '
            'errors="0" failures="0" skipped="0" tests="5" time="1">' + one * 5 + "</testsuite></testsuites>"
        )
        problems = self.check(report, baseline(3, 3))
        self.assertTrue(any("reported 1" in p for p in problems), problems)
        self.assertTrue(any("ran 1" in p for p in problems), problems)
        # The same name in another class is another test.
        two = report.replace(one * 5, one + one.replace("tests.test_a", "tests.test_a.TestB"))
        self.assertEqual(floor_module().report_counts(two, record_from_junit(two)), (2, 2))

    def test_a_suite_without_readable_totals_fails(self) -> None:
        report = junit(["pass"] * 3).replace(' tests="3"', "")
        self.assertTrue(self.check(report, baseline(0, 0)))
        report = junit(["pass"] * 3).replace(' skipped="0"', ' skipped="x"')
        self.assertTrue(self.check(report, baseline(0, 0)))

    def test_a_report_with_a_failed_or_errored_test_fails_even_above_the_floor(self) -> None:
        # A swallowed pytest exit code (`python -m pytest ...; exit 0`, a step-level
        # continue-on-error) leaves a report whose failures would otherwise count as ran.
        for kind in ("fail", "error"):
            with self.subTest(kind=kind):
                problems = self.check(junit(["pass", "pass", "pass", kind]), baseline(3, 3))
                self.assertTrue(any("1 failed or errored" in p for p in problems), problems)

    def test_an_unreadable_or_foreign_report_fails(self) -> None:
        for text in ("", "not xml", "<testsuites>", "<html><testcase/></html>"):
            with self.subTest(text=text):
                self.assertTrue(self.check(text, baseline(0, 0)))

    def test_an_unknown_step_fails(self) -> None:
        problems = self.check(junit(["pass"]), baseline(0, 0), step="other")
        self.assertTrue(any("no committed floor" in p for p in problems), problems)

    def test_the_cli_exits_nonzero_on_a_missing_report_and_zero_on_a_good_one(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp) / "b.json"
            base.write_text(json.dumps(baseline(2, 2)), encoding="utf-8")
            report = Path(tmp) / "r.xml"
            # Run as the workflow runs it: the script by path, from the repo root.
            argv = [sys.executable, "tools/repo_hygiene/ci_pytest_count_floor.py", "--baseline", str(base),
                    "--step", "s", "--report", str(report)]
            missing = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(missing.returncode, 0, missing.stdout + missing.stderr)
            report.write_text(junit(["pass", "pass"]), encoding="utf-8")
            no_record = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True)
            self.assertNotEqual(no_record.returncode, 0, no_record.stdout + no_record.stderr)
            self.assertIn("floor record is missing", no_record.stdout)
            report.with_suffix(".floor.json").write_text(record_from_junit(junit(["pass", "pass"])), encoding="utf-8")
            good = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(good.returncode, 0, good.stdout + good.stderr)


class CountFloorAgainstRealPytestTests(unittest.TestCase):
    """The carried adversary inputs, run through real pytest and the real junit writer."""

    SUITE = textwrap.dedent(
        """
        import pytest

        def test_one(): pass
        def test_two(): pass
        def test_three(): pass
        def test_four(): pass

        @pytest.mark.skip(reason="always")
        def test_skipped(): pass
        """
    )

    @staticmethod
    def step_env(temp: Path, addopts: str = "") -> dict[str, str]:
        """The environment a required step gives pytest: PYTHONPATH is the workspace (so a nested
        pytest that inherits PYTEST_ADDOPTS from another cwd still imports the plugin), and the
        step's own PYTEST_ADDOPTS loads the plugin and names the report (single-quoted so pytest's
        shlex split keeps a Windows temp path's backslashes); ``addopts`` is appended to it."""
        run_env = {k: v for k, v in os.environ.items() if not k.startswith("PYTEST_")}
        run_env["PYTHONPATH"] = str(ROOT)
        run_env["PYTEST_ADDOPTS"] = (f"-p {PLUGIN} --junitxml='{temp}/pytest-floor-s.xml' " + addopts).strip()
        return run_env

    def run_pytest(self, *extra: str, addopts: str = "", conftest: str | None = None, suite: str | None = None,
                   others: dict[str, str] | None = None, files: dict[str, str] | None = None) -> list[str]:
        """Run pytest the way a required step does (see ``step_env``) and check its report and record.
        ``others`` are test files named on the command line too; ``files`` are only written."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp, "work")
            temp = Path(tmp, "runner temp")
            work.mkdir()
            temp.mkdir()
            Path(work, "pytest.ini").write_text("[pytest]\n", encoding="utf-8")
            Path(work, "test_suite.py").write_text(self.SUITE if suite is None else suite, encoding="utf-8")
            for name, text in {**(others or {}), **(files or {})}.items():
                Path(work, name).write_text(text, encoding="utf-8")
            if conftest is not None:
                Path(work, "conftest.py").write_text(conftest, encoding="utf-8")
            report = temp / "pytest-floor-s.xml"
            record = temp / "pytest-floor-s.floor.json"
            run_env = self.step_env(temp, addopts)
            subprocess.run(
                [sys.executable, "-m", "pytest", "-p", "no:cacheprovider", *extra, "test_suite.py", *(others or {}), "-q"],
                cwd=work, env=run_env, capture_output=True, text=True, timeout=300,
            )
            text = report.read_text(encoding="utf-8") if report.exists() else None
            record_text = record.read_text(encoding="utf-8") if record.exists() else None
            return floor_module().floor_problems("s", text, baseline(5, 4), record_text)

    def test_the_whole_suite_meets_its_floor(self) -> None:
        self.assertEqual(self.run_pytest(), [])

    def test_collect_only_is_below_the_floor(self) -> None:
        # r5 pass 10 A2: `PYTEST_ADDOPTS: --collect-only` (the step's own env now carries the
        # report option and overrides a job-level PYTEST_ADDOPTS; appended to it, or on the
        # command line, collect-only still reports no run).
        self.assertTrue(self.run_pytest(addopts="--collect-only"))
        self.assertTrue(self.run_pytest("--co"))

    def test_moving_the_report_leaves_it_missing(self) -> None:
        # The command line comes after PYTEST_ADDOPTS, so a `--junitxml` there wins and the floor
        # step finds no report at the committed path.
        problems = self.run_pytest("--junitxml=elsewhere.xml")
        self.assertTrue(problems)
        self.assertIn("missing", problems[0])

    def test_setup_only_and_setup_plan_are_below_the_floor(self) -> None:
        # Adversary r1 A1 (literal input): `--setup-only` appended to the pytest command.
        for mode in ("--setup-only", "--setup-plan"):
            with self.subTest(mode=mode):
                problems = self.run_pytest(mode)
                self.assertTrue(any("ran 0" in p for p in problems), problems)
                self.assertTrue(self.run_pytest(addopts=mode))

    def test_a_suite_with_subtests_meets_its_floor(self) -> None:
        suite = self.SUITE + textwrap.dedent(
            """
            import unittest

            def test_sub(subtests):
                for i in range(3):
                    with subtests.test(i=i):
                        pass

            class TestCaseSub(unittest.TestCase):
                def test_e(self):
                    for i in range(2):
                        with self.subTest(i=i):
                            pass
            """
        )
        self.assertEqual(self.run_pytest(suite=suite), [])

    def test_a_module_skipped_at_collection_meets_its_floor(self) -> None:
        # The real shape of adversary r1 pass 3 A1: pytest's own junit writer, a module-level skip.
        with tempfile.TemporaryDirectory() as tmp:
            work, temp = Path(tmp, "work"), Path(tmp, "runner temp")
            work.mkdir()
            temp.mkdir()
            Path(work, "pytest.ini").write_text("[pytest]\n", encoding="utf-8")
            Path(work, "test_suite.py").write_text(self.SUITE, encoding="utf-8")
            Path(work, "test_skipped_module.py").write_text(
                "import pytest\npytest.skip('absent tool', allow_module_level=True)\n", encoding="utf-8"
            )
            subprocess.run([sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "-q"],
                           cwd=work, env=self.step_env(temp), capture_output=True, text=True, timeout=300)
            text = (temp / "pytest-floor-s.xml").read_text(encoding="utf-8")
            record = (temp / "pytest-floor-s.floor.json").read_text(encoding="utf-8")
        self.assertIn('classname=""', text)
        # A module skipped at collection has no test item, so the record holds only collected tests;
        # the junit's collection element (classname "", the module in `name`) is still bound to the
        # step's modules (adversary r1 pass 3 A1, kept; r2 pass 6 A2: 8c983803 dropped it).
        base = baseline(5, 4)
        base["steps"]["s"]["modules"] = ["test_suite", "test_skipped_module"]
        self.assertEqual(floor_module().floor_problems("s", text, base, record), [])
        base["steps"]["s"]["modules"] = ["test_suite"]
        base["steps"]["t"] = dict(base["steps"]["s"], modules=["test_skipped_module"])
        problems = floor_module().floor_problems("s", text, base, record)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_a_failing_test_with_its_exit_code_swallowed_fails_the_floor(self) -> None:
        conftest = textwrap.dedent(
            """
            def pytest_collection_modifyitems(config, items):
                def boom(): raise AssertionError("red")
                items[0].obj = boom
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("failed or errored" in p for p in problems), problems)

    def test_a_k_filter_in_the_environment_is_below_the_floor(self) -> None:
        self.assertTrue(self.run_pytest(addopts="-k test_one"))

    def test_an_attached_k_filter_is_below_the_floor(self) -> None:
        # r5 pass 9 A1: `-ktest_x` is one token, so a text check for `-k` misses it.
        self.assertTrue(self.run_pytest("-ktest_one"))

    def test_a_conftest_that_deselects_is_below_the_floor(self) -> None:
        conftest = textwrap.dedent(
            """
            def pytest_collection_modifyitems(config, items):
                keep = items[:1]
                config.hook.pytest_deselected(items=items[1:])
                items[:] = keep
            """
        )
        self.assertTrue(self.run_pytest(conftest=conftest))

    def test_a_conftest_that_skips_everything_is_below_the_floor(self) -> None:
        conftest = textwrap.dedent(
            """
            import pytest
            def pytest_collection_modifyitems(config, items):
                for item in items:
                    item.add_marker(pytest.mark.skip(reason="hidden"))
            """
        )
        self.assertTrue(self.run_pytest(conftest=conftest))

    def test_setup_only_forced_by_a_conftest_with_fixture_subtests_is_below_the_floor(self) -> None:
        # Adversary r2 A1 (literal input): the conftest turns on setup-only and an autouse fixture
        # runs one passing subtest per test, so the suite total equals the (empty) elements.
        conftest = textwrap.dedent(
            """
            import pytest

            def pytest_configure(config):
                config.option.setuponly = True

            @pytest.fixture(autouse=True)
            def _pad(subtests):
                with subtests.test():
                    assert True
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("ran 0" in p for p in problems), problems)

    def test_a_conftest_that_repeats_one_test_is_below_the_floor(self) -> None:
        # Adversary r2 A2 (literal input): every collected item replaced by fresh copies of the first.
        conftest = textwrap.dedent(
            """
            import pytest

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                config.hook.pytest_deselected(items=list(items))
                items[:] = [pytest.Function.from_parent(first.parent, name=first.name, callobj=first.obj)
                            for _ in range(len(items))]
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_the_plugin_blocked_leaves_no_record(self) -> None:
        # Unloading the plugin is no way around it: no record is written, so the floor fails.
        problems = self.run_pytest("-p", f"no:{PLUGIN}")
        self.assertTrue(any("floor record is missing" in p for p in problems), problems)

    def test_a_forged_junit_call_property_does_not_count_as_ran(self) -> None:
        # Adversary r2 pass 5 A1 (literal input): setup-only, plus an autouse fixture that writes
        # the junit call property itself and pads the totals with one passing subtest per test.
        conftest = textwrap.dedent(
            """
            import pytest

            def pytest_configure(config):
                config.option.setuponly = True

            @pytest.fixture(autouse=True)
            def _pad(record_property, subtests):
                record_property("ci-pytest-floor-call", "1")
                with subtests.test():
                    assert True
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("ran 0" in p for p in problems), problems)

    def test_renamed_copies_of_one_test_count_once(self) -> None:
        # Adversary r2 pass 5 A2 (literal input): copies of the first test, each renamed in the
        # junit through record_xml_attribute('name', ...).
        conftest = textwrap.dedent(
            """
            import itertools
            import pytest

            serial = itertools.count()

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                config.hook.pytest_deselected(items=list(items))
                items[:] = [pytest.Function.from_parent(first.parent, name=first.name, callobj=first.obj)
                            for _ in range(len(items))]

            @pytest.fixture(autouse=True)
            def _rename(record_xml_attribute):
                record_xml_attribute("name", f"copy_{next(serial)}")
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_another_files_tests_relabelled_with_this_steps_classname_are_foreign(self) -> None:
        # Adversary r2 pass 5 A3 (literal input): tests from another step's file take this step's
        # junit classname through record_xml_attribute('classname', ...).
        conftest = textwrap.dedent(
            """
            import pytest

            @pytest.fixture(autouse=True)
            def _relabel(record_xml_attribute):
                record_xml_attribute("classname", "test_suite")
            """
        )
        other = "".join(f"def test_{i}(): pass\n" for i in range(6))
        problems = self.run_pytest(conftest=conftest, others={"test_other_step.py": other})
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_another_files_tests_given_this_steps_item_path_are_foreign(self) -> None:
        # Adversary r2 pass 6 A1 (literal input): a conftest points config.args at another step's
        # file, then sets every collected item's `path` to this step's file. With and without the
        # junit classname relabelled too, so the record itself must refuse it, not only the junit.
        other = "".join(f"def test_{i}(): pass\n" for i in range(6))
        forge = textwrap.dedent(
            """
            import pytest

            def pytest_configure(config):
                config.args[:] = ["test_other_step.py"]

            def pytest_collection_modifyitems(config, items):
                for item in items:
                    item.path = config.invocation_params.dir / "test_suite.py"
            """
        )
        relabel = textwrap.dedent(
            """
            @pytest.fixture(autouse=True)
            def _relabel(record_xml_attribute):
                record_xml_attribute("classname", "test_suite")
            """
        )
        for conftest in (forge, forge + relabel):
            with self.subTest(relabel=conftest != forge):
                problems = self.run_pytest(conftest=conftest, others={"test_other_step.py": other})
                self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_items_swapped_after_the_record_do_not_count_as_ran(self) -> None:
        # Adversary r3 pass 7 A1 (literal shape): a hookwrapper around pytest_collection_finish
        # replaces every item, after the recorder's snapshot, with a copy of the first test under the
        # original name (so the original node id); the copies' calls must not mark the originals.
        conftest = textwrap.dedent(
            """
            import pytest

            @pytest.hookimpl(hookwrapper=True)
            def pytest_collection_finish(session):
                yield
                original = list(session.items)
                first = original[0]
                session.items[:] = [pytest.Function.from_parent(first.parent, name=item.name, callobj=first.obj)
                                    for item in original]
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("pytest ran" in p for p in problems), problems)

    def test_a_dotted_file_name_spelling_a_steps_module_is_foreign(self) -> None:
        # Adversary r3 pass 7 A2 (literal shape): under importlib import mode, a root file named
        # `tests.test_a.py` encodes to the step's module `tests.test_a`, as tests/test_a.py would.
        conftest = textwrap.dedent(
            """
            def pytest_configure(config):
                config.option.importmode = "importlib"
                config.args[:] = ["tests.test_a.py"]
            """
        )
        other = "".join(f"def test_{i}(): pass\n" for i in range(6))
        problems = self.run_pytest(conftest=conftest, others={"tests.test_a.py": other})
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_a_nested_pytest_in_another_directory_still_loads_the_plugin(self) -> None:
        # tests/coordination/test_doctrine_outbox.py runs pytest from a temp cwd, inheriting the
        # step's PYTEST_ADDOPTS; the step's PYTHONPATH keeps the plugin importable there.
        with tempfile.TemporaryDirectory() as tmp:
            elsewhere, temp = Path(tmp, "elsewhere"), Path(tmp, "runner temp")
            elsewhere.mkdir()
            temp.mkdir()
            Path(elsewhere, "test_n.py").write_text("def test_n(): pass\n", encoding="utf-8")
            proc = subprocess.run([sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "test_n.py", "-q"],
                                  cwd=elsewhere, env=self.step_env(temp), capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_a_nested_pytest_on_a_file_outside_its_rootdir_does_not_crash_the_plugin(self) -> None:
        # Hosted coordination-heavy run 46530708056 (b46d621a): test_doctrine_outbox.py's hermetic
        # tests run pytest from a temp cwd (C:) on a file in the workspace (D:); pytest gave the item a
        # node id with an empty file part, which resolved to the invocation directory itself, and the
        # plugin raised INTERNALERROR (`WindowsPath('.') has an empty name`). Same shape: a file
        # outside --rootdir, the rootdir being the cwd.
        with tempfile.TemporaryDirectory() as tmp:
            cwd, elsewhere, temp = Path(tmp, "cwd"), Path(tmp, "elsewhere"), Path(tmp, "runner temp")
            for folder in (cwd, elsewhere, temp):
                folder.mkdir()
            Path(elsewhere, "test_n.py").write_text("def test_n(): pass\n", encoding="utf-8")
            proc = subprocess.run([sys.executable, "-m", "pytest", "-p", "no:cacheprovider", str(elsewhere / "test_n.py"),
                                   f"--rootdir={cwd}", "-q"],
                                  cwd=cwd, env=self.step_env(temp), capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertNotIn("INTERNALERROR", proc.stdout + proc.stderr)

    # r4: a test counts as ran only when its own collected code object starts executing inside its
    # call phase (sol r3 A1, opus key3 r3 blocker 2, adversary pass 8 A1 and pass 9 A1). Each input
    # below runs no original test body; the old recorder marked every one called before the swap.
    def test_a_runtest_call_hook_that_swaps_the_callable_does_not_count_as_ran(self) -> None:
        # Adversary pass 8 A1 / sol r3 A1 (literal shape): a conftest pytest_runtest_call, run after
        # the recorder's hook, swaps item.obj; the replacement body runs, the original never does.
        conftest = textwrap.dedent(
            """
            def pytest_runtest_call(item):
                item.obj = lambda: None
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("pytest ran 0" in p for p in problems), problems)

    def test_a_pyfunc_call_hook_that_swaps_the_callable_does_not_count_as_ran(self) -> None:
        # Adversary pass 9 A1 on 54a08eea (literal input).
        conftest = textwrap.dedent(
            """
            def pytest_pyfunc_call(pyfuncitem):
                pyfuncitem.obj = lambda: None
                return True
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("pytest ran 0" in p for p in problems), problems)

    def test_a_pyfunc_call_hook_that_returns_without_calling_does_not_count_as_ran(self) -> None:
        # Opus key3 r3 blocker 2 (literal input): pytest_pyfunc_call is firstresult and pytest's own
        # implementation is trylast, so `return True` runs no test body and junit shows passes.
        conftest = "def pytest_pyfunc_call(pyfuncitem):\n    return True\n"
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("pytest ran 0" in p for p in problems), problems)

    def test_tests_deselected_after_the_collection_snapshot_are_not_reported(self) -> None:
        # Sol r3 A2 / opus key3 r3 blocker 1 / adversary pass 8 A2 (literal shape: 870 collected,
        # items[833:] cut by a collection_finish hookwrapper after the recorder's snapshot). Here the
        # suite's skipped test is cut, as slot-heavy's 19 skips would be: reported must fall to 4.
        conftest = textwrap.dedent(
            """
            import pytest

            @pytest.hookimpl(hookwrapper=True)
            def pytest_collection_finish(session):
                yield
                session.config.hook.pytest_deselected(items=session.items[4:])
                session.items[:] = session.items[:4]
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("reported 4" in p for p in problems), problems)

    FOREIGN = "".join(f"def test_{i}(): pass\n" for i in range(6))

    def test_another_files_callables_reparented_under_this_steps_module_are_foreign(self) -> None:
        # Adversary pass 8 A3 / sol r3 A3 (literal shape): another step's functions re-attached under
        # this step's collector with Function.from_parent(home, callobj=foreign); item.path, the node
        # id, the collector and its module's __file__ all name this step's file.
        conftest = textwrap.dedent(
            """
            import importlib.util
            import pytest

            def pytest_collection_modifyitems(config, items):
                spec = importlib.util.spec_from_file_location(
                    "other_step_tests", config.invocation_params.dir / "other_step_tests.py")
                mod = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(mod)
                home = items[0].parent
                config.hook.pytest_deselected(items=list(items))
                items[:] = [pytest.Function.from_parent(home, name=f"test_{i}", callobj=getattr(mod, f"test_{i}"))
                            for i in range(6)]
            """
        )
        problems = self.run_pytest(conftest=conftest, files={"other_step_tests.py": self.FOREIGN})
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_another_files_functions_exported_through_globals_are_foreign(self) -> None:
        # Adversary pass 9 A2 on 54a08eea (literal input, 6 functions for 45): this step's module
        # loads another file with runpy.run_path and exports its test functions through
        # globals().update, so the module's own __file__ is unchanged.
        suite = self.SUITE + textwrap.dedent(
            """
            import runpy
            from pathlib import Path

            globals().update({k: v for k, v in runpy.run_path(str(Path(__file__).with_name("other_step_tests.py"))).items()
                              if k.startswith("test_")})
            """
        )
        foreign = "".join(f"exec(compile('def test_foreign_{i}(): pass\\n', __file__, 'exec'))\n" for i in range(6))
        problems = self.run_pytest(suite=suite, files={"other_step_tests.py": foreign})
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_foreign_source_compiled_under_this_steps_file_name_is_foreign(self) -> None:
        # Adversary pass 10 A2 on 04caab88 (literal input, 6 functions for 43): this step's file
        # compiles another file's text under its own __file__, so co_filename names this step's file.
        suite = ("from pathlib import Path\n"
                 "exec(compile(Path(__file__).with_name('other_step_tests.py').read_text(encoding='utf-8'), __file__, 'exec'))\n")
        problems = self.run_pytest(suite=suite, files={"other_step_tests.py": self.FOREIGN})
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_distinct_wrappers_of_one_test_count_once(self) -> None:
        # Adversary pass 11 A2 on a4790341 (literal shape, 6 aliases for 43): uniquely named items,
        # each a distinct functools.wraps(original) wrapper forwarding to the same original test.
        conftest = textwrap.dedent(
            """
            import functools
            import pytest

            def _alias(original):
                @functools.wraps(original)
                def wrapper(*args, **kwargs):
                    return original(*args, **kwargs)
                return wrapper

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                config.hook.pytest_deselected(items=list(items))
                items[:] = [pytest.Function.from_parent(first.parent, name=f"alias_{i}", callobj=_alias(first.obj))
                            for i in range(6)]
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_equivalent_code_copies_of_one_test_count_once(self) -> None:
        # Sol r4 A1 / opus key3 r4 B1 / adversary r4b A1 on b55712ed (literal shape, 6 copies for 43):
        # uniquely named items, each a new function over original.__code__.replace(), an equivalent
        # copy of the one test's code object that source validation accepts as the file's own.
        conftest = textwrap.dedent(
            """
            import types
            import pytest

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                config.hook.pytest_deselected(items=list(items))
                items[:] = [pytest.Function.from_parent(first.parent, name=f"copy_{i}", callobj=types.FunctionType(
                                first.obj.__code__.replace(), first.obj.__globals__, f"copy_{i}"))
                            for i in range(6)]
            """
        )
        problems = self.run_pytest(conftest=conftest)
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_a_plain_compiled_copy_of_an_assert_rewritten_test_counts_once(self) -> None:
        # The sibling of r4 B1 a body digest alone would miss: pytest imports a test module with its
        # asserts rewritten, and the file's plain compile is another code object with other bytecode,
        # which source validation accepts too; both are the same test body in the file's text.
        suite = self.SUITE.replace("def test_one(): pass", "def test_one():\n    value = 1\n    assert value == 1")
        conftest = textwrap.dedent(
            """
            import pytest

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                path = str(first.path)
                plain = []
                for i in range(5):
                    namespace = {}
                    with open(path, encoding="utf-8") as handle:
                        exec(compile(handle.read(), path, "exec", dont_inherit=True), namespace)
                    plain.append(namespace["test_one"])
                config.hook.pytest_deselected(items=list(items[1:]))
                items[:] = [first] + [pytest.Function.from_parent(first.parent, name=f"plain_{i}", callobj=f)
                                      for i, f in enumerate(plain)]
            """
        )
        problems = self.run_pytest(conftest=conftest, suite=suite)
        self.assertTrue(any("reported 1" in p for p in problems), problems)

    def test_equivalent_copies_of_distinct_tests_still_count_each(self) -> None:
        # The control: every test re-collected as an equivalent copy of its own code is still that
        # test, so five distinct bodies (one skipped) still meet the (5, 4) floor.
        conftest = textwrap.dedent(
            """
            import types
            import pytest

            def pytest_collection_modifyitems(config, items):
                home = items[0].parent
                copies = []
                for item in items:
                    copy = types.FunctionType(item.obj.__code__.replace(), item.obj.__globals__, item.name)
                    copy.pytestmark = list(getattr(item.obj, "pytestmark", []))
                    copies.append(pytest.Function.from_parent(home, name=item.name, callobj=copy))
                config.hook.pytest_deselected(items=list(items))
                items[:] = copies
            """
        )
        self.assertEqual(self.run_pytest(conftest=conftest), [])

    def test_constants_changed_without_changing_their_equality_are_another_body(self) -> None:
        # Adversary pass 11 A1 on a4790341 (literal input): a float constant replaced by NaN (or a
        # zero by a negative zero) after compile; NaN equals nothing, so a != comparison let it by.
        plugin = importlib.import_module(PLUGIN)
        for source, swap in (("def test_one():\n    value = 1.0\n    assert value != value\n", float("nan")),
                             ("def test_one():\n    value = 0.0\n    assert str(value) == '0.0'\n", -0.0)):
            with self.subTest(swap=swap):
                module = compile(source, "test_suite.py", "exec")
                original = next(c for c in module.co_consts if hasattr(c, "co_code"))
                changed = original.replace(co_consts=tuple(swap if type(c) is float else c for c in original.co_consts))
                self.assertTrue(plugin._same_code(original, original.replace()))
                self.assertFalse(plugin._same_code(changed, original))

    def test_code_fields_and_constants_compare_by_exact_type_and_bits(self) -> None:
        # Siblings of adversary r5 pass 13 A1: a code field or constant whose type overrides ==/!=
        # (a bytes subclass as the exception table, which code.replace() keeps), a frozenset of
        # members spelled like the file's, and a NaN with another payload are not the file's code.
        import struct

        plugin = importlib.import_module(PLUGIN)

        class Always(bytes):
            def __eq__(self, other):
                return True

            def __ne__(self, other):
                return False

            __hash__ = bytes.__hash__

        class Spelled:
            def __init__(self, n):
                self.n = n

            def __repr__(self):
                return repr(self.n)

        source = ("def test_one():\n    try:\n        x = 1.5\n    except ValueError:\n        x = 2\n"
                  "    assert x not in {1, 2}\n")
        original = next(c for c in compile(source, "test_suite.py", "exec").co_consts if hasattr(c, "co_code"))
        self.assertTrue(plugin._same_code(original, original.replace()))
        table = original.replace(co_exceptiontable=Always(b"\x00" * len(original.co_exceptiontable)))
        self.assertFalse(plugin._same_code(table, original))
        spelled = original.replace(co_consts=tuple(frozenset(Spelled(n) for n in c) if type(c) is frozenset else c
                                                   for c in original.co_consts))
        self.assertFalse(plugin._same_code(spelled, original))
        nan = float("nan")
        other_nan = struct.unpack("<d", struct.pack("<Q", struct.unpack("<Q", struct.pack("<d", nan))[0] ^ 1))[0]
        self.assertTrue(math.isnan(other_nan))
        self.assertTrue(plugin._same_const(nan, float("nan")))
        self.assertFalse(plugin._same_const(nan, other_nan))
        self.assertFalse(plugin._same_const(frozenset({1, 2}), frozenset({Spelled(1), Spelled(2)})))
        # r6 pass 16 A2: a frozenset is the same constant only in the same iteration order.
        x, y = frozenset({1, "a", 2.5}), frozenset({2.5, "a", 1})
        self.assertEqual(plugin._same_const(x, y), list(x) == list(y))

    def test_constant_sameness_matches_an_exact_canonical_oracle(self) -> None:
        # The property test of r5 pass 13 A1's class: generated constants (nested tuples and
        # frozensets of ints, bools, strings, bytes, signed zeros, NaN payloads, complexes, and members
        # of other types that spell like them) against an exact oracle: exact type and bits.
        import itertools
        import random
        import struct

        plugin = importlib.import_module(PLUGIN)
        serial = itertools.count()

        class Spelled:
            def __init__(self, value):
                self.value = value

            def __repr__(self):
                return repr(self.value)

            def __eq__(self, other):
                return True

            __hash__ = object.__hash__

        def canon(value):
            kind = type(value)
            if kind is float:
                return ("float", struct.pack("<d", value))
            if kind is complex:
                return ("complex", struct.pack("<dd", value.real, value.imag))
            if kind is tuple:
                return ("tuple", tuple(canon(part) for part in value))
            if kind is frozenset:  # in iteration order, which a loop over the constant sees (r6 pass 16 A2)
                return ("frozenset", tuple(canon(part) for part in value))
            if kind is slice:
                return ("slice", canon((value.start, value.stop, value.step)))
            if kind in (int, bool, str, bytes, type(None)):
                return (kind.__name__, value)
            return ("other", next(serial))  # never the same as anything, itself included

        nan = float("nan")
        other_nan = struct.unpack("<d", struct.pack("<Q", struct.unpack("<Q", struct.pack("<d", nan))[0] ^ 1))[0]
        # r6 B2: ints past the 4300-digit int<->str limit (a power of two minus one, its neighbours and
        # negation), which a valid test can hold as a hex literal; sameness must not raise on them.
        big = (1 << 16000) - 1
        atoms = (0, 1, -1, 2**70, True, False, None, "a", "", "1", b"x", b"", 0.0, -0.0, 1.0, 1.5, nan, other_nan,
                 float("inf"), 1j, complex(0.0, -0.0), slice(1, -1), slice(None, 2, None), slice(True, -1),
                 Spelled(1), Spelled("a"), Spelled(0.0), big, big - 1, -big, slice(big, None))

        def generate(rng, depth=0):
            roll = rng.random()
            if depth < 2 and roll < 0.2:
                return tuple(generate(rng, depth + 1) for _ in range(rng.randint(0, 3)))
            if depth < 2 and roll < 0.4:
                return frozenset(rng.choice(atoms) for _ in range(rng.randint(0, 4)))
            return rng.choice(atoms)

        def rebuild(value):
            # An equal copy built from new objects (floats through their bits).
            kind = type(value)
            if kind is float:
                return struct.unpack("<d", struct.pack("<d", value))[0]
            if kind is tuple:
                return tuple(rebuild(part) for part in value)
            if kind is frozenset:
                return frozenset(rebuild(part) for part in value)
            return value

        def reorder(value):
            # The same members, every frozenset rebuilt by inserting them in reverse iteration order
            # (r6 pass 16 A2: the order can change, and the oracle reads the order it ends up in).
            kind = type(value)
            if kind is tuple:
                return tuple(reorder(part) for part in value)
            if kind is frozenset:
                return frozenset(reversed([reorder(part) for part in value]))
            return value

        rng = random.Random(20261201)
        agreed = {True: 0, False: 0}
        for trial in range(4000):
            x = generate(rng)
            y = rng.choice((x, rebuild(x), generate(rng), reorder(x)))
            expected = canon(x) == canon(y)
            self.assertEqual(plugin._same_const(x, y), expected, (trial, x, y))
            agreed[expected] += 1
        self.assertTrue(agreed[True] > 500 and agreed[False] > 500, agreed)

    def test_decorated_and_inherited_tests_still_count_as_ran(self) -> None:
        # The other side of r4's binding: a mock.patch-decorated function or method runs its own
        # code through the decorator, and a TestCase method inherited from a mixin in the same file
        # is that file's code; all of them meet the floor.
        suite = self.SUITE + textwrap.dedent(
            """
            import unittest
            from unittest import mock

            @mock.patch("os.getcwd", return_value="x")
            def test_patched(getcwd):
                assert getcwd() == "x"

            class Mixin:
                def test_inherited(self):
                    pass

            class TestCaseDecorated(Mixin, unittest.TestCase):
                @mock.patch("os.getcwd", return_value="y")
                def test_m(self, getcwd):
                    assert getcwd() == "y"
            """
        )
        with tempfile.TemporaryDirectory() as tmp:
            work, temp = Path(tmp, "work"), Path(tmp, "runner temp")
            work.mkdir()
            temp.mkdir()
            Path(work, "pytest.ini").write_text("[pytest]\n", encoding="utf-8")
            Path(work, "test_suite.py").write_text(suite, encoding="utf-8")
            subprocess.run([sys.executable, "-m", "pytest", "-p", "no:cacheprovider", "test_suite.py", "-q"],
                           cwd=work, env=self.step_env(temp), capture_output=True, text=True, timeout=300)
            text = (temp / "pytest-floor-s.xml").read_text(encoding="utf-8")
            record = (temp / "pytest-floor-s.floor.json").read_text(encoding="utf-8")
        # 4 plain + 1 skipped + patched + inherited + decorated method: 8 reported, 7 ran.
        self.assertEqual(floor_module().report_counts(text, record), (8, 7))
        self.assertEqual(floor_module().floor_problems("s", text, baseline(8, 7), record), [])


def margin(measured: int) -> int:
    return max(2, (measured * 2 + 99) // 100)


class CommittedBaselineTests(unittest.TestCase):
    def load(self) -> dict:
        return json.loads(BASELINE.read_text(encoding="utf-8"))

    def test_the_baseline_names_exactly_the_required_pytest_steps(self) -> None:
        data = self.load()
        self.assertEqual(data["schema"], "ci-pytest-count-floor.v1")
        self.assertEqual({k: v["job"] for k, v in data["steps"].items()}, EXPECTED_STEPS)
        self.assertEqual(floor_module().baseline_problems(data), [])

    def test_each_floor_sits_within_the_margin_below_its_measurement(self) -> None:
        # A floor may not be lowered on its own: lowering it means re-measuring and saying why, in
        # the same committed change (measured.run, measured.head, reason).
        for step, entry in self.load()["steps"].items():
            with self.subTest(step=step):
                measured = entry["measured"]
                self.assertIsNotNone(re.fullmatch(r"[0-9a-f]{40}", measured["head"]), measured["head"])
                self.assertIsInstance(measured["run"], int)
                self.assertTrue(entry["reason"].strip())
                self.assertEqual(entry["min_ran"], measured["ran"] - margin(measured["ran"]))
                self.assertEqual(entry["min_reported"], measured["reported"] - margin(measured["reported"]))

    def test_another_steps_report_copied_over_a_step_fails(self) -> None:
        # Adversary r1 pass 2 A1 (literal input): `function python { Copy-Item <shard8-guardrails
        # report> <demote report> }` before the demote pytest command; the copy holds 1900 reported
        # and 1898 ran tests, far above the demote floor of 43.
        data = self.load()
        guardrails = ["tests.coordination.test_defect_ledger", "tests.docs.test_rule_coverage_census",
                      "tools.coordination.stuck_queue_checks.test_stuck_queue_checks.TestX"]
        cases = "".join(
            f'<testcase classname="{guardrails[i % 3]}" name="test_{i}" time="0.01">{CALLED}</testcase>'
            for i in range(1900)
        )
        copied = (
            '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests"><testsuite name="pytest" '
            f'errors="0" failures="0" skipped="0" tests="1900" time="1">{cases}</testsuite></testsuites>'
        )
        self.assertEqual(check("shard8-guardrails", copied, data), [])
        problems = check("shard8-demote-factory-bridge", copied, data)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        # Every step refuses every other step's tests, including a package step (shard 8 names
        # tests.coordination) against the modules the heavy jobs own.
        steps = data["steps"]
        for owner, entry in steps.items():
            for module in entry["modules"]:
                one = copied.replace(guardrails[0], module).replace(guardrails[1], module).replace(guardrails[2], module)
                for step in steps:
                    with self.subTest(owner=owner, module=module, step=step):
                        foreign = any("outside this step's modules" in p for p in check(step, one, data))
                        self.assertEqual(foreign, step != owner)
        self.assertEqual(floor_module().owning_step("tests.coordination.test_doctrine_outbox_routes", steps), "shard8-guardrails")

    def test_a_module_skipped_at_collection_belongs_to_its_step(self) -> None:
        # Adversary r1 pass 3 A1 (literal input): a module-level skip (test_heavy_slot_exclusive_
        # short_order.py skips when heavy-slot.ps1 is absent, as on hosted runners) is written as
        # <testcase classname="" name="<dotted module>">; its module is in `name`.
        data = self.load()
        cases = "".join(
            f'<testcase classname="tests.coordination.test_defect_ledger" name="test_{i}" time="0.01">{CALLED}</testcase>'
            for i in range(1898)
        )
        report = (
            '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests"><testsuite name="pytest" '
            'errors="0" failures="0" skipped="2" tests="1900" time="1">' + cases
            + '<testcase classname="" name="tests.coordination.test_heavy_slot_exclusive_short_order">'
            '<skipped message="collection skipped" /></testcase>'
            '<testcase classname="tests.coordination.test_defect_ledger" name="test_skip"><skipped /></testcase>'
            "</testsuite></testsuites>"
        )
        self.assertEqual(check("shard8-guardrails", report, data), [])
        # The same shape naming another step's module is still foreign.
        foreign = report.replace('name="tests.coordination.test_heavy_slot_exclusive_short_order"',
                                 'name="tests.coordination.test_lane_containment"')
        problems = check("shard8-guardrails", foreign, data)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_a_collection_skip_of_another_steps_module_fails_the_record_checked_report(self) -> None:
        # Adversary r2 pass 6 A2 (literal input): a record of 43 called demote rows, and a junit of
        # 43 passing demote testcases plus a collection skip of the lane-containment module.
        data = self.load()
        demote = "tools.coordination.test_demote_factory_bridge"
        rows = [{"module": demote, "code": demote, "key": f"{demote}||fn{i}|", "reached": True, "called": True,
                 "skipped": False, "failed": False}
                for i in range(43)]
        record = json.dumps({"schema": "ci-pytest-floor-record.v2", "tests": rows})
        cases = "".join(f'<testcase classname="{demote}" name="test_{i}" time="0.01" />' for i in range(43))
        skip = '<testcase classname="" name="tests.coordination.test_lane_containment"><skipped /></testcase>'
        report = (
            '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests"><testsuite name="pytest" '
            f'errors="0" failures="0" skipped="1" tests="44" time="1">{cases}{skip}</testsuite></testsuites>'
        )
        step = "shard8-demote-factory-bridge"
        self.assertEqual(floor_module().floor_problems(step, report.replace(skip, "").replace(
            'skipped="1" tests="44"', 'skipped="0" tests="43"'), data, record), [])
        problems = floor_module().floor_problems(step, report, data, record)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)

    def test_a_directory_named_after_a_pinned_test_file_is_not_that_file(self) -> None:
        # Adversary pass 10 A1 on 04caab88 (literal input): tools/coordination/test_demote_factory_
        # bridge/foreign_tests.py spells tools.coordination.test_demote_factory_bridge.foreign_tests,
        # which the pinned module name matched as a package prefix. A pinned name that is a .py file
        # owns that file's rows only, not a directory beside it.
        data = self.load()
        foreign = "tools.coordination.test_demote_factory_bridge.foreign_tests"
        rows = [{"module": foreign, "code": foreign, "key": f"{foreign}||fn{i}|", "reached": True, "called": True,
                 "skipped": False, "failed": False} for i in range(43)]
        record = json.dumps({"schema": "ci-pytest-floor-record.v2", "tests": rows})
        cases = "".join(f'<testcase classname="{foreign}" name="test_foreign_{i}" time="0.01" />' for i in range(43))
        report = (
            '<?xml version="1.0" encoding="utf-8"?><testsuites name="pytest tests"><testsuite name="pytest" '
            f'errors="0" failures="0" skipped="0" tests="43" time="1">{cases}</testsuite></testsuites>'
        )
        problems = floor_module().floor_problems("shard8-demote-factory-bridge", report, data, record)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        # Adversary pass 11 A3 on a4790341 (literal input): the same rows with the pinned file absent
        # at checker time; whether a pin is a file or a package must not depend on the checkout.
        from unittest import mock

        with mock.patch.object(Path, "is_file", return_value=False), \
                mock.patch.object(Path, "exists", return_value=False):
            problems = floor_module().floor_problems("shard8-demote-factory-bridge", report, data, record)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        # The pinned file itself, and a class inside it in the junit classname, are still the step's.
        demote = "tools.coordination.test_demote_factory_bridge"
        own = record.replace(foreign, demote)
        self.assertEqual(floor_module().floor_problems(
            "shard8-demote-factory-bridge", report.replace(foreign, demote + ".DemoteTests"), data, own), [])

    def run_demote(self, test_text: str, conftest: str, env: dict | None = None) -> tuple[list[str], tuple[int, int]]:
        """Run real pytest with the real recorder on a workspace whose tools/coordination/
        test_demote_factory_bridge.py is ``test_text``, and check it against the COMMITTED floor
        (``env`` adds to the step's environment)."""
        with tempfile.TemporaryDirectory() as tmp:
            work, temp = Path(tmp, "work"), Path(tmp, "runner temp")
            home = work / "tools" / "coordination"
            home.mkdir(parents=True)
            temp.mkdir()
            Path(work, "pytest.ini").write_text("[pytest]\n", encoding="utf-8")
            Path(home, "test_demote_factory_bridge.py").write_text(test_text, encoding="utf-8")
            Path(work, "conftest.py").write_text(conftest, encoding="utf-8")
            subprocess.run([sys.executable, "-m", "pytest", "-p", "no:cacheprovider",
                            "tools/coordination/test_demote_factory_bridge.py", "-q"],
                           cwd=work, env={**CountFloorAgainstRealPytestTests.step_env(temp), **(env or {})},
                           capture_output=True,
                           text=True, timeout=300)
            text = (temp / "pytest-floor-s.xml").read_text(encoding="utf-8")
            record = (temp / "pytest-floor-s.floor.json").read_text(encoding="utf-8")
        step = "shard8-demote-factory-bridge"
        return floor_module().floor_problems(step, text, self.load(), record), floor_module().report_counts(text, record)

    COPIES = textwrap.dedent(
        """
        import types
        import pytest

        def pytest_collection_modifyitems(config, items):
            home = items[0].parent
            sources = [items[i % len(items)].obj for i in range(45)]
            config.hook.pytest_deselected(items=list(items))
            items[:] = [pytest.Function.from_parent(home, name=f"copy_{i}", callobj=types.FunctionType(
                            f.__code__.replace(), f.__globals__, f"copy_{i}")) for i, f in enumerate(sources)]
        """
    )

    def test_equivalent_code_copies_of_one_test_fail_the_committed_demote_floor(self) -> None:
        # Sol r4 A1 (literal input, through the real recorder and checker against the committed
        # shard8-demote-factory-bridge floor): 45 functions over equivalent original.__code__.replace()
        # copies of ONE owned test body were (45, 45) with no problems at b55712ed.
        problems, counts = self.run_demote("def test_one():\n    value = 1\n    assert value == 1\n", self.COPIES)
        self.assertEqual(counts, (1, 1))
        self.assertTrue(any("reported 1 tests" in p for p in problems), problems)
        # The control: 45 distinct owned bodies, each re-collected as its own equivalent copy, still
        # count 45 and meet the committed floor.
        distinct = "".join(f"def test_{i}():\n    value = {i}\n    assert value == {i}\n\n" for i in range(45))
        problems, counts = self.run_demote(distinct, self.COPIES)
        self.assertEqual(counts, (45, 45))
        self.assertEqual(problems, [])

    def test_frozenset_constants_with_spoofed_members_are_not_the_files_code(self) -> None:
        # Adversary r5 pass 13 A1 on a0687b64 (literal input): 43 tests `x = 1; assert x not in {1, 2}`
        # whose frozenset constant is swapped for one of Fake members (repr of the int, another hash,
        # never equal); the frozenset members were compared by repr, so the altered (passing) code read
        # as the file's own and met the committed demote floor.
        conftest = textwrap.dedent(
            """
            class Fake:
                def __init__(self, n):
                    self.n = n
                def __repr__(self):
                    return repr(self.n)
                def __hash__(self):
                    return self.n + 1000
                def __eq__(self, other):
                    return False

            def _swap(const):
                return frozenset(Fake(n) for n in const) if type(const) is frozenset else const

            def pytest_collection_modifyitems(config, items):
                for item in items:
                    code = item.obj.__code__
                    item.obj.__code__ = code.replace(co_consts=tuple(_swap(c) for c in code.co_consts))
            """
        )
        # pytest's assert rewrite builds the set at run time, so the membership test is spelled as an
        # `if` here: both compiles keep {1, 2} as a frozenset constant, as the adversary's input needs.
        tests = "".join(f"def test_{i}():\n    x = 1\n    if x in {{1, 2}}:\n        raise AssertionError(x)\n\n"
                        for i in range(43))
        problems, _ = self.run_demote(tests, conftest)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        self.assertFalse(any("failed or errored" in p for p in problems), problems)  # the altered code passes

    def test_equal_constants_that_are_separate_objects_are_not_the_files_code(self) -> None:
        # Adversary r5 pass 14 A1 on d488ffea (literal input): 43 tests whose tuple constant holds one
        # merged int object twice (`pair[0] is pair[1]`, so the file's test fails), swapped for a tuple
        # of two equal but separate ints (so the altered test passes); constants compared by value only.
        conftest = textwrap.dedent(
            """
            def pytest_collection_modifyitems(config, items):
                for item in items:
                    code = item.obj.__code__
                    pair = next(c for c in code.co_consts if type(c) is tuple and len(c) == 2)
                    replacement = (int(str(pair[0])), int(str(pair[1])))
                    assert replacement[0] is not replacement[1] and replacement == pair
                    item.obj.__code__ = code.replace(co_consts=tuple(replacement if c is pair else c
                                                                     for c in code.co_consts))
            """
        )
        tests = "".join(f"def test_{i}():\n    pair = (1000000, 1000000)\n    if pair[0] is pair[1]:\n"
                        f"        raise AssertionError('the source test fails')\n\n" for i in range(43))
        problems, _ = self.run_demote(tests, conftest)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        self.assertFalse(any("failed or errored" in p for p in problems), problems)  # the altered code passes
        # The sharing a compile makes survives every equivalent copy.
        import marshal

        plugin = importlib.import_module(PLUGIN)
        module = compile(tests, "test_x.py", "exec")
        original = next(c for c in module.co_consts if type(c) is type(module))
        pair = next(c for c in original.co_consts if type(c) is tuple and len(c) == 2)
        self.assertIs(pair[0], pair[1])
        self.assertTrue(plugin._same_code(original.replace(), original))
        self.assertTrue(plugin._same_code(marshal.loads(marshal.dumps(original)), original))
        split = original.replace(co_consts=tuple((int(str(pair[0])), int(str(pair[1]))) if c is pair else c
                                                 for c in original.co_consts))
        self.assertFalse(plugin._same_code(split, original))

    MERGE_NESTED = textwrap.dedent(
        """
        import types

        def _merge(code):
            # Every nested code constant becomes the first one equal to it: two code objects the
            # compile kept apart are one object after this.
            seen, consts = [], []
            for const in code.co_consts:
                if type(const) is types.CodeType:
                    const = next((s for s in seen if s.co_code == const.co_code), const)
                    if const not in seen:
                        seen.append(const)
                consts.append(const)
            return code.replace(co_consts=tuple(consts))

        def pytest_collection_modifyitems(config, items):
            for item in items:
                item.obj.__code__ = _merge(item.obj.__code__)
        """
    )

    def test_nested_code_constants_merged_into_one_object_are_not_the_files_code(self) -> None:
        # r6 B1 (adversary r5 pass 15 A1 on 672f3445, opus key3 r5 B1, sol r5 B2; literal input,
        # through the real recorder and checker against the committed demote floor): 43 tests whose
        # two `lambda: 1` code constants are separate objects in the file's compile (so the file's
        # test fails), merged into one object by a conftest (so the altered test passes); the sharing
        # walk recorded no position for a code object, so the merge read as the file's own body.
        tests = "".join(f"def test_{i}():\n    pair = (lambda: 1), (lambda: 1)\n"
                        f"    if pair[0].__code__ is not pair[1].__code__:\n"
                        f"        raise AssertionError('the source test fails')\n\n" for i in range(43))
        problems, _ = self.run_demote(tests, self.MERGE_NESTED)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        self.assertFalse(any("failed or errored" in p for p in problems), problems)  # the altered code passes
        # The class at every depth: two equal lambdas, two generator expressions, two nested defs, and
        # the same pair one level down (inside a nested function); every equivalent copy still matches.
        import marshal
        import types

        plugin = importlib.import_module(PLUGIN)
        namespace: dict = {}
        exec(self.MERGE_NESTED, namespace)
        merge = namespace["_merge"]
        for source in ("def test_x():\n    pair = (lambda: 1), (lambda: 1)\n",
                       "def test_x():\n    pair = (x for x in ()), (x for x in ())\n",
                       "def test_x():\n    def a():\n        return 1\n    first = a\n    def a():\n        return 1\n",
                       "def test_x():\n    def inner():\n        return (lambda: 1), (lambda: 1)\n    return inner\n"):
            with self.subTest(source=source):
                original = next(c for c in compile(source, "test_x.py", "exec").co_consts if type(c) is types.CodeType)
                nested = [c for c in original.co_consts if type(c) is types.CodeType]
                target = original
                if len(nested) == 1:  # the pair is one level down: merge inside the nested function
                    target = original.replace(co_consts=tuple(merge(c) if type(c) is types.CodeType else c
                                                              for c in original.co_consts))
                else:
                    self.assertIsNot(nested[0], nested[1])
                    target = merge(original)
                self.assertTrue(plugin._same_code(original.replace(), original))
                self.assertTrue(plugin._same_code(marshal.loads(marshal.dumps(original)), original))
                self.assertFalse(plugin._same_code(target, original))
                self.assertNotEqual(plugin._digest(target), plugin._digest(original))

    def test_code_fields_outside_the_compared_set_are_part_of_the_body(self) -> None:
        # Adversary r6 pass 16 A1 on 9c4b6849 (literal input): 43 tests that fail unless their own
        # code's co_stacksize is 1000, given co_stacksize=1000 after collection; and the sibling, tests
        # that fail while f_lineno is set, given co_linetable=b"". Neither field was walked.
        for check, field, value in (("sys._getframe().f_code.co_stacksize != 1000", "co_stacksize", "1000"),
                                    ("sys._getframe().f_lineno is not None", "co_linetable", "b''")):
            with self.subTest(field=field):
                tests = "import sys\n\n" + "".join(f"def test_{i}():\n    if {check}:\n"
                                                    f"        raise AssertionError('source fails')\n\n" for i in range(43))
                conftest = ("def pytest_collection_modifyitems(config, items):\n    for item in items:\n"
                            f"        item.obj.__code__ = item.obj.__code__.replace({field}={value})\n")
                problems, _ = self.run_demote(tests, conftest)
                self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
                self.assertFalse(any("failed or errored" in p for p in problems), problems)
        # The class: every data field of a code object on this Python is walked (methods such as
        # co_lines / co_positions, and co_lnotab, are views of co_linetable).
        import types

        plugin = importlib.import_module(PLUGIN)
        sample = compile("def f():\n    pass\n", "x.py", "exec")
        fields = {name for name in dir(sample) if name.startswith("co_") and name not in ("co_consts", "co_lnotab")
                  and not callable(getattr(sample, name))}
        self.assertLessEqual(fields, set(plugin._CODE_FIELDS))
        self.assertIs(type(sample), types.CodeType)

    def test_a_frozenset_constant_iterating_in_another_order_is_not_the_files_code(self) -> None:
        # Adversary r6 pass 16 A2 on 9c4b6849 (literal input): 43 tests that iterate {0, 8, 16} and
        # fail on 0 first, given frozenset([8, 0, 16]) (same members, iterates 8 first) after
        # collection; frozensets were walked in sorted order, so the altered code read as the file's.
        tests = "".join(f"def test_{i}():\n    for x in {{0, 8, 16}}:\n        if x == 0:\n"
                        f"            raise AssertionError('source fails')\n        return\n\n" for i in range(43))
        conftest = ("def pytest_collection_modifyitems(config, items):\n    for item in items:\n"
                    "        code = item.obj.__code__\n"
                    "        item.obj.__code__ = code.replace(co_consts=tuple(frozenset([8, 0, 16]) if type(c) is frozenset\n"
                    "                                                         else c for c in code.co_consts))\n")
        problems, _ = self.run_demote(tests, conftest)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        self.assertFalse(any("failed or errored" in p for p in problems), problems)
        # The other side: the file's code loaded from a pyc (marshal sorts a frozenset's members, so
        # {16, 8, 0} iterates 16, 8, 0 fresh and 0, 8, 16 after the round trip) is still the file's own.
        import marshal

        plugin = importlib.import_module(PLUGIN)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp, "test_order.py")
            path.write_text("def test_order():\n    for x in {16, 8, 0}:\n        return x\n", encoding="utf-8")
            module = compile(path.read_text(encoding="utf-8"), str(path), "exec", dont_inherit=True)
            fresh = next(c for c in module.co_consts if type(c) is type(module))
            loaded = marshal.loads(marshal.dumps(fresh))
            orders = [list(next(c for c in code.co_consts if type(c) is frozenset)) for code in (fresh, loaded)]
            bodies = plugin._Bodies(Path(tmp).resolve(), None)
            (field_fresh, key_fresh), (field_loaded, key_loaded) = bodies.identify(fresh), bodies.identify(loaded)
        self.assertNotEqual(orders[0], orders[1])
        self.assertEqual((field_fresh, field_loaded), ("test_order", "test_order"))
        self.assertEqual(key_fresh, key_loaded)
        self.assertFalse(plugin._same_const(frozenset([8, 0, 16]), frozenset([0, 8, 16])))
        self.assertTrue(plugin._same_const(frozenset([0, 8, 16]), frozenset([0, 8, 16])))

    def test_shared_code_fields_split_after_compile_are_not_the_files_code(self) -> None:
        # Adversary r6 pass 17 A1 on a240685a (literal input): the compile shares one co_consts tuple
        # (and one co_names tuple) between two equal lambdas; a conftest gives the second lambda an
        # equal but separate tuple, so `a.__code__.co_consts is b.__code__.co_consts` turns False and
        # the failing source test passes. Field objects and the co_consts tuple itself were not walked
        # for sharing.
        for check, field in (("(lambda: 1234567), (lambda: 1234567)", "co_consts"),
                             ("(lambda: len((1234567,))), (lambda: len((1234567,)))", "co_names")):
            with self.subTest(field=field):
                tests = "".join(f"def test_{i}():\n    a, b = {check}\n"
                                f"    if a.__code__.{field} is b.__code__.{field}:\n"
                                f"        raise AssertionError('source fails')\n\n" for i in range(43))
                conftest = textwrap.dedent(
                    f"""
                    import types

                    def pytest_collection_modifyitems(config, items):
                        for item in items:
                            code = item.obj.__code__
                            nested = [c for c in code.co_consts if type(c) is types.CodeType]
                            second = nested[1].replace({field}=tuple(list(nested[1].{field})))
                            item.obj.__code__ = code.replace(co_consts=tuple(second if c is nested[1] else c
                                                                             for c in code.co_consts))
                    """
                )
                problems, _ = self.run_demote(tests, conftest)
                self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
                self.assertFalse(any("failed or errored" in p for p in problems), problems)

    def test_equal_string_constants_split_after_compile_are_not_the_files_code(self) -> None:
        # Adversary r6 pass 18 A1 on efc13484 (literal input, through the real recorder and checker
        # against the committed demote floor): the compile merges the two equal strings of
        # ('one long noninterned string!', 'one long noninterned string!') into one object, so the file's
        # test fails; a conftest gives the tuple two equal but separate strings, so the altered test
        # passes. str identity was outside the sharing walk.
        tests = "".join(f"def test_{i}():\n"
                        f"    pair = ('one long noninterned string!', 'one long noninterned string!')\n"
                        f"    if pair[0] is pair[1]:\n"
                        f"        raise AssertionError('source fails')\n\n" for i in range(43))
        conftest = textwrap.dedent(
            """
            def pytest_collection_modifyitems(config, items):
                for item in items:
                    code = item.obj.__code__
                    pair = next(v for v in code.co_consts if type(v) is tuple)
                    split = tuple(s.encode().decode() for s in pair)
                    item.obj.__code__ = code.replace(
                        co_consts=tuple(split if v is pair else v for v in code.co_consts)
                    )
            """
        )
        problems, _ = self.run_demote(tests, conftest)
        self.assertTrue(any("outside this step's modules" in p for p in problems), problems)
        self.assertFalse(any("failed or errored" in p for p in problems), problems)  # the altered code passes
        # The class at every depth: the same split one level down (inside a nested function), and in a
        # tuple inside a tuple; every equivalent copy still matches.
        import marshal
        import types

        plugin = importlib.import_module(PLUGIN)

        def fresh(value):  # an equal value whose every str is a new, separate object
            if type(value) is str:
                return value.encode().decode()
            if type(value) is tuple:
                return tuple(fresh(part) for part in value)
            return value

        def split(code):  # every tuple constant, at every depth, gets separate strings
            consts = [split(c) if type(c) is types.CodeType else fresh(c) if type(c) is tuple else c
                      for c in code.co_consts]
            return code.replace(co_consts=tuple(consts))

        text = "'one long noninterned string!'"
        for source in (f"def test_x():\n    pair = ({text}, {text})\n",
                       f"def test_x():\n    def inner():\n        return ({text}, {text})\n    return inner\n",
                       f"def test_x():\n    pair = (({text}, 1), ({text}, 2))\n"):
            with self.subTest(source=source):
                original = next(c for c in compile(source, "test_x.py", "exec").co_consts if type(c) is types.CodeType)
                target = split(original)
                self.assertTrue(plugin._same_code(original.replace(), original))
                self.assertTrue(plugin._same_code(marshal.loads(marshal.dumps(original)), original))
                self.assertFalse(plugin._same_code(target, original))
                self.assertNotEqual(plugin._digest(target), plugin._digest(original))

    def test_a_lambda_only_the_assert_rewrite_keeps_is_its_own_body(self) -> None:
        # Adversary r7 pass 19 A1 on 0cbee81f (literal input, through the real recorder and checker
        # against the committed demote floor): `assert True or (lambda: None)()` keeps its lambda only in
        # pytest's rewritten compile (the plain compile folds the assert away), so pairing the rewritten
        # compile's functions with the plain compile's by their ordinal at a line gave that lambda the
        # identity of the visible lambda beside it: 43 distinct passing bodies counted as 22.
        tests = "".join(f"assert True or (lambda: None)(); _visible_{i} = lambda: None\n" for i in range(21))
        tests += "_last = lambda: None\n" + textwrap.dedent(
            """
            import sys as _sys
            import types as _types

            _n = 0
            for _c in _sys._getframe().f_code.co_consts:
                if type(_c) is _types.CodeType:
                    globals()["test_%d" % _n] = _types.FunctionType(_c, globals())
                    _n += 1
            """
        )
        problems, counts = self.run_demote(tests, "")
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_a_lambda_only_the_assert_rewrite_keeps_is_its_own_body_without_column_positions(self) -> None:
        # Adversary r7 pass 20 A1 on 76d85fe7 (literal input): under -X no_debug_ranges a code object
        # carries no columns, so the assertion lambda and the visible lambda beside it share a span,
        # and span pairing gave the assertion lambda the visible one's identity (43 bodies read as 22).
        tests = "".join(f"assert True or (lambda: 1)(); _visible_{i} = lambda: 2\n" for i in range(21))
        tests += "_last = lambda: 3\n" + textwrap.dedent(
            """
            import sys as _sys
            import types as _types

            _n = 0
            for _c in _sys._getframe().f_code.co_consts:
                if type(_c) is _types.CodeType:
                    globals()["test_%d" % _n] = _types.FunctionType(_c, globals())
                    _n += 1
            """
        )
        problems, counts = self.run_demote(tests, "", env={"PYTHONNODEBUGRANGES": "1"})
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_an_empty_parametrize_id_is_another_test_than_no_parametrization(self) -> None:
        # Adversary r7 pass 20 A2 on 76d85fe7 (literal input): 22 distinct bodies taking a `value`
        # fixture, and for 21 of them a copy parametrized with ids=[""] (node id `test_copy_i[]`);
        # an absent and an empty parametrize id encoded the same, so 43 tests read as 22.
        tests = textwrap.dedent(
            """
            import types

            import pytest

            @pytest.fixture
            def value():
                return 1
            """
        ) + "".join(f"\ndef test_{i}(value):\n    assert value == 1, {i}\n" for i in range(22)) + textwrap.dedent(
            """
            for _i in range(21):
                _o = globals()["test_%d" % _i]
                globals()["test_copy_%d" % _i] = pytest.mark.parametrize("value", [1], ids=[""])(
                    types.FunctionType(_o.__code__, _o.__globals__, "test_copy_%d" % _i))
            """
        )
        problems, counts = self.run_demote(tests, "")
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_the_key_encodes_its_parts_one_to_one(self) -> None:
        # Adversary r7 pass 20 A3 on 76d85fe7: the key joined class qualname, body and parametrize id
        # with "|" unescaped, so ('TestA', B, 'pair|B|end') and ('TestA|B|pair', B, 'end') were one key.
        # Property, against the exact oracle of tuple equality: generated parts over an alphabet of the
        # separators themselves, an absent class or callspec and an empty id, never share a key unless
        # every part is equal.
        import random
        import types

        plugin = importlib.import_module(PLUGIN)

        def item(cls, spec):
            return types.SimpleNamespace(cls=None if cls is None else type("C", (), {"__qualname__": cls}),
                                         callspec=None if spec is None else types.SimpleNamespace(id=spec))

        body = "body:m:test_x:1:abc"
        self.assertNotEqual(plugin._key(item("TestA", f"pair0|{body}|end"), "m", body),
                            plugin._key(item(f"TestA|{body}|pair0", "end"), "m", body))
        self.assertNotEqual(plugin._key(item(None, None), "m", body), plugin._key(item(None, ""), "m", body))
        self.assertNotEqual(plugin._key(item(None, None), "m", body), plugin._key(item("", None), "m", body))
        rng = random.Random(20261201)
        parts = (None, "", "|", "a", "a|", "|a", '"', "\\", "[", ",", "a|b")
        seen: dict[str, tuple] = {}
        for _ in range(3000):
            spelled = (rng.choice(parts[1:]), rng.choice(parts), rng.choice(parts[1:]), rng.choice(parts))
            module, cls, body_, spec = spelled
            key = plugin._key(item(cls, spec), module, body_)
            self.assertEqual(seen.setdefault(key, spelled), spelled, key)

    PLAIN_42 = "".join(f"def test_{i}():\n    assert {i} == {i}\n\n" for i in range(42))

    def test_a_partial_test_is_the_files_own_body(self) -> None:
        # r8 B1 (sol r7 B2, fable r7 B1, opus key3 r7 blocker; adversary r7 pass 21 A2), literal inputs
        # through the real recorder and checker against the committed demote floor of 43: pytest
        # collects a functools.partial test through get_real_func and runs it, but _code followed only
        # __func__ / __wrapped__, so its row had code '' (foreign, "a forged one"), no call watch, and
        # 43 such tests counted (1, 0).
        single = "import functools\n\n" + self.PLAIN_42 + "def _check(v):\n    assert v == 1\n\ntest_p = functools.partial(_check, 1)\n"
        problems, counts = self.run_demote(single, "")
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])
        many = "import functools\n" + "".join(
            f"def _body_{i}(value):\n    assert value == {i}\ntest_{i} = functools.partial(_body_{i}, {i})\n" for i in range(43))
        problems, counts = self.run_demote(many, "")
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_a_partialmethod_test_on_a_testcase_is_the_files_own_body(self) -> None:
        # r8 B1 sibling (fable r7, traced): functools.partialmethod on a unittest.TestCase hands the
        # instance a partial over the bound helper; unittest collects the name and runs it.
        tests = "import functools\nimport unittest\n\n" + self.PLAIN_42 + textwrap.dedent(
            """
            class TestM(unittest.TestCase):
                def _helper(self, v):
                    self.assertEqual(v, 1)

                test_m = functools.partialmethod(_helper, 1)
            """
        )
        problems, counts = self.run_demote(tests, "")
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_a_partial_of_another_files_function_is_foreign(self) -> None:
        # The other side of r8 B1: unwrapping a partial names the file its function was compiled from,
        # so a partial over a function of another file (here the root conftest, which no step owns)
        # still reads as foreign, never as this step's own test.
        conftest = "def _foreign(v):\n    assert v == 1\n"
        tests = "import functools\n\nfrom conftest import _foreign\n\n" + self.PLAIN_42 + "test_p = functools.partial(_foreign, 1)\n"
        problems, _ = self.run_demote(tests, conftest)
        self.assertTrue(any("outside this step's modules" in p and "code:conftest" in p for p in problems), problems)

    def test_code_follows_any_chain_of_call_layers_to_the_real_function(self) -> None:
        # r8 B1, property against an exact oracle (the base function's own code object, by identity):
        # generated chains of the layers pytest and unittest call through -- functools.partial, a
        # partialmethod read from a class or an instance, a bound method, a functools.wraps wrapper --
        # in any order and depth, always resolve to the function at the bottom; a __wrapped__ cycle and
        # an object with no function resolve to None.
        import functools
        import random
        import types

        plugin = importlib.import_module(PLUGIN)

        def base_0(value=0):
            return value

        def base_1(self_or_value=None, value=1):
            return value

        def partial(f):
            return functools.partial(f)

        def wraps(f):
            @functools.wraps(f)
            def wrapper(*args, **kwargs):
                return f(*args, **kwargs)
            return wrapper

        def bound(f):
            return types.MethodType(f, object())

        def partialmethod_on_class(f):
            return type("C", (), {"m": functools.partialmethod(f)}).m

        def partialmethod_on_instance(f):
            return type("C", (), {"m": functools.partialmethod(f)})().m

        layers = (partial, wraps, bound, partialmethod_on_class, partialmethod_on_instance)
        rng = random.Random(20261201)
        for trial in range(2000):
            base = rng.choice((base_0, base_1))
            func, chain = base, []
            for _ in range(rng.randint(0, 6)):
                layer = rng.choice(layers)
                chain.append(layer.__name__)
                func = layer(func)
            self.assertIs(plugin._code(types.SimpleNamespace(obj=func)), base.__code__, (trial, chain))
        looped = wraps(base_0)
        looped.__wrapped__ = looped
        self.assertIsNone(plugin._code(types.SimpleNamespace(obj=functools.partial(looped))))
        self.assertIsNone(plugin._code(types.SimpleNamespace(obj=functools.partial(len))))
        self.assertIsNone(plugin._code(types.SimpleNamespace(obj=None)))

    def test_a_body_run_by_a_hook_ordered_outside_the_recorder_still_counts_as_called(self) -> None:
        # Adversary r8 pass 22 A1 on cbbcf01e (literal input): a conftest registers, at session start
        # (after the recorder), a tryfirst pytest_runtest_call hookwrapper that runs the body through
        # pytest's own pytest_pyfunc_call BEFORE it yields, and a tryfirst pytest_pyfunc_call that
        # returns True so the body does not run twice. The later wrapper wraps the recorder's, so the
        # body started before a call-phase watch was armed: 43 passing tests read (43, 0). Called is
        # now read from pytest's own SetupState when the body starts, whatever the hook order.
        early = textwrap.dedent(
            """
            import pytest
            from _pytest import python as _py

            class _Early:
                @pytest.hookimpl(hookwrapper=True, tryfirst=True)
                def pytest_runtest_call(self, item):
                    _py.pytest_pyfunc_call(item)
                    yield

                @pytest.hookimpl(tryfirst=True)
                def pytest_pyfunc_call(self, pyfuncitem):
                    return True

            def pytest_sessionstart(session):
                session.config.pluginmanager.register(_Early(), "early")
            """
        )
        late = early.replace("_py.pytest_pyfunc_call(item)\n        yield", "yield\n        _py.pytest_pyfunc_call(item)")
        self.assertNotEqual(late, early)
        tests = "".join(f"def test_{i}():\n    assert {i} == {i}\n\n" for i in range(43))
        for conftest in (early, late):
            with self.subTest(after_yield=conftest is late):
                problems, counts = self.run_demote(tests, conftest)
                self.assertEqual(counts, (43, 43), problems)
                self.assertEqual(problems, [])
        # The boundary, stated: a body started while pytest does not have its item set up (here a
        # protocol hookwrapper that calls it before pytest's setup) is not pytest's run of the test.
        before_setup = textwrap.dedent(
            """
            import pytest

            class _Before:
                @pytest.hookimpl(hookwrapper=True, tryfirst=True)
                def pytest_runtest_protocol(self, item, nextitem):
                    item.obj()
                    yield

                @pytest.hookimpl(tryfirst=True)
                def pytest_pyfunc_call(self, pyfuncitem):
                    return True

            def pytest_sessionstart(session):
                session.config.pluginmanager.register(_Before(), "before")
            """
        )
        problems, counts = self.run_demote(tests, before_setup)
        self.assertEqual(counts, (43, 0), problems)

    def test_one_body_compiled_under_other_spellings_of_its_file_name_counts_once(self) -> None:
        # Adversary r8 pass 23 A1 on ddebe059 (literal input): 43 items over test_one compiled from the
        # file's own bytes under 43 spellings of its path (dir/./././file) read 43 keys, because the
        # walk spelled co_filename raw: (43, 43) cleared the committed floor of 43. The walk now spells
        # co_filename by the file it resolves to, so every spelling is one body.
        conftest = textwrap.dedent(
            """
            import types

            import pytest

            def pytest_collection_modifyitems(config, items):
                first = items[0]
                path = first.path
                source = path.read_bytes()
                config.hook.pytest_deselected(items=list(items))
                new = []
                for i in range(43):
                    name = str(path.parent) + "/" + "./" * i + path.name
                    module = compile(source, name, "exec", dont_inherit=True)
                    code = next(c for c in module.co_consts if type(c) is types.CodeType and c.co_name == "test_one")
                    new.append(pytest.Function.from_parent(first.parent, name=f"copy_{i}", callobj=types.FunctionType(
                        code, first.obj.__globals__, f"copy_{i}")))
                items[:] = new
            """
        )
        problems, counts = self.run_demote("def test_one():\n    assert 1 == 1\n", conftest)
        self.assertEqual(counts, (1, 1), problems)
        self.assertTrue(any("reported 1 tests" in p for p in problems), problems)

    def test_distinct_tests_sharing_one_node_id_are_still_distinct_rows(self) -> None:
        # r8 B2 (sol r7 B1; fable/opus key3 r7 H1, card CI-PYTEST-FLOOR-ROW-BY-ITEM-IDENTITY-1; adversary
        # r7 pass 21 A1), literal input: 43 distinct passing tests and a conftest that sets every item's
        # node id to one value. Rows were keyed by node id, so the 43 collapsed to (1, 1).
        conftest = textwrap.dedent(
            """
            def pytest_collection_modifyitems(items):
                for item in items:
                    item._nodeid = item.nodeid.split('::', 1)[0] + '::same'
            """
        )
        tests = "".join(f"def test_{i}():\n    assert {i} == {i}\n\n" for i in range(43))
        problems, counts = self.run_demote(tests, conftest)
        self.assertEqual(counts, (43, 43), problems)
        self.assertEqual(problems, [])

    def test_a_pyc_whose_class_name_is_one_object_with_its_qualname_constant_is_the_files_code(self) -> None:
        # The other side of the string walk (the r6 real-tree false red, collect-r6-iter3.txt: 18 rows of
        # tests/coordination/test_doctrine_outbox_routes.py): the first compile of a nested class in a
        # process interns its co_qualname in place, so it stays one object with the class body's
        # __qualname__ constant, and a pyc keeps that; a later compile of the same text finds the name
        # interned already and keeps two objects. Which name is one object with an equal constant is
        # interning history, never the file's text, so the pyc-loaded test is still the file's own.
        import marshal
        import types
        import uuid

        plugin = importlib.import_module(PLUGIN)
        name = "test_" + uuid.uuid4().hex  # a qualname this process has never interned
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp, "test_qualname.py")
            path.write_text(f"def {name}():\n    class Job:\n        pass\n    return Job\n", encoding="utf-8")
            first = compile(path.read_text(encoding="utf-8"), str(path), "exec", dont_inherit=True)
            loaded = marshal.loads(marshal.dumps(next(c for c in first.co_consts if type(c) is types.CodeType)))
            body = next(c for c in loaded.co_consts if type(c) is types.CodeType)
            self.assertIs(body.co_qualname, body.co_consts[0])  # one object in the pyc
            bodies = plugin._Bodies(Path(tmp).resolve(), None)
            field, key = bodies.identify(loaded)
            later = next(c for c in bodies._sources[str(path)][0].co_consts if type(c) is types.CodeType)
            later_body = next(c for c in later.co_consts if type(c) is types.CodeType)
            self.assertIsNot(later_body.co_qualname, later_body.co_consts[0])  # two objects in the later compile
        self.assertEqual(field, "test_qualname")
        self.assertTrue(key.startswith(f"body:test_qualname:{name}:1:"), key)

    BIG = "0x" + "f" * 4000  # about 4817 decimal digits: past the 4300-digit int<->str limit

    def test_a_test_with_an_int_past_the_str_digit_limit_is_recorded(self) -> None:
        # r6 B2 (adversary r5 pass 15 A2, opus key3 r5 B2, sol r5 B1, fable r5 B1; literal input): a
        # passing test whose body holds a hex int literal of more than 4300 decimal digits, bare and
        # inside a frozenset constant; repr() of the int raised ValueError inside
        # pytest_collection_finish, so pytest ended INTERNALERROR and wrote no floor record.
        bare = "".join(f"def test_{i}():\n    value = {self.BIG}\n    assert value.bit_length() == 16000\n\n"
                       for i in range(22))
        member = "".join(f"def test_{i}():\n    value = 0\n    if value in {{{self.BIG}, 1}}:\n"
                         f"        raise AssertionError(value)\n\n" for i in range(22, 43))
        problems, counts = self.run_demote(bare + member, "")
        self.assertEqual(counts, (43, 43))
        self.assertEqual(problems, [])
        plugin = importlib.import_module(PLUGIN)
        big = int(self.BIG, 16)
        self.assertTrue(plugin._same_const(big, int(self.BIG, 16)))
        self.assertFalse(plugin._same_const(big, big - 1))
        self.assertTrue(plugin._same_const(frozenset({big, 1}), frozenset({1, int(self.BIG, 16)})))
        self.assertFalse(plugin._same_const(-big, big))

    def test_a_body_the_recorder_cannot_read_is_a_typed_problem_naming_the_test(self) -> None:
        # r6 B2 class: a failure reading a test's body that still happens anyway is a floor problem
        # that names the test, never an INTERNALERROR with no record.
        conftest = textwrap.dedent(
            """
            import sys

            def _boom(self, code):
                raise ValueError("cannot read this body")

            sys.modules["tools.repo_hygiene.ci_pytest_floor_plugin"]._Bodies.identify = _boom
            """
        )
        tests = "".join(f"def test_{i}():\n    assert {i} == {i}\n\n" for i in range(43))
        problems, _ = self.run_demote(tests, conftest)
        typed = [p for p in problems if "could not read the body of" in p]
        self.assertEqual(len(typed), 1, problems)
        self.assertIn("test_demote_factory_bridge.py::test_0", typed[0])
        self.assertIn("ValueError", typed[0])
        self.assertEqual(importlib.import_module(PLUGIN).UNREADABLE_BODY, floor_module().UNREADABLE_BODY)

    # The property test of the same identity (kept in this class, so no new shard weight row): generated
    # equivalent and non-equivalent copies of a file's test bodies against an exact oracle, the number
    # of distinct bodies in the file's own text (r5: sol r4 A1, opus key3 r4 B1, adversary r4b A1).

    SOURCE = textwrap.dedent(
        """
        def test_a():
            value = 1
            assert value == 1

        def test_b():
            value = 1
            assert value == 1

        class TestC:
            def test_a(self):
                assert [1] == [1]

        test_l1, test_l2 = (lambda: 1), (lambda: 2)
        test_l3, test_l4 = (lambda: 3), (lambda: 3)

        def test_kinds():
            # Every constant kind a compile makes (3.14 folds the slice), so none reads foreign.
            value = ("abcd"[1:-1], 1.5, -0.0, 2j, b"x", ..., None, True, 2**70, 3 in {3, 4}, (1, (2.5,)))
            assert value[0] == "bc"
        """
    ) + (
        # r6 B2: ints past the 4300-digit int<->str limit, bare, negated in a folded tuple and in a
        # frozenset constant; r6 B1: two equal nested code constants the compile keeps apart.
        "\ndef test_big():\n    value = (BIG, -BIG)\n    assert value[0] in {BIG, 1}\n"
        "\ndef test_pair():\n    pair = (lambda: 1), (lambda: 1)\n    return pair\n"
        # r6 pass 18 A1: two equal strings the compile merges into one object, beside a nested class
        # whose co_qualname this process interns in place at its first compile (so the plain compile
        # below ties it to the __qualname__ constant and every later compile keeps two objects).
        "\ndef test_strings_r7():\n    class Job:\n        pass\n"
        "    pair = ('one long noninterned string!', 'one long noninterned string!')\n    return Job, pair\n"
    ).replace("BIG", BIG)
    # Source body -> its equivalence class: test_a and test_b share text but not a line, so they are
    # two bodies; the two `lambda: 3` share file, line, name and bytecode but not their columns, which
    # the line table (part of the body since r6 pass 16 A1) carries, so they are two bodies as well (so
    # are the two lambdas inside test_pair). Every source body is its own class.
    ORACLE = (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)
    PAIR = 9  # the index of test_pair: merging its nested code constants after compile makes another body
    STRINGS = 12  # the index of test_strings_r7: splitting its merged strings after compile makes another body

    def test_generated_copies_count_exactly_the_distinct_bodies(self) -> None:
        import ast
        import marshal
        import random

        plugin = importlib.import_module(PLUGIN)
        from _pytest.assertion.rewrite import rewrite_asserts

        def bodies(module):
            return [c for c in plugin._codes_in(module) if c.co_name.startswith("test_") or c.co_name == "<lambda>"]

        namespace: dict = {}
        exec(self.MERGE_NESTED, namespace)
        merge = namespace["_merge"]

        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            path = base / "test_prop.py"
            path.write_text(self.SOURCE, encoding="utf-8")
            filename = str(Path(tmp, "test_prop.py"))
            plain = bodies(compile(self.SOURCE, filename, "exec", dont_inherit=True))
            tree = ast.parse(self.SOURCE, filename)
            rewrite_asserts(tree, self.SOURCE.encode("utf-8"), filename, None)
            rewritten = bodies(compile(tree, filename, "exec", dont_inherit=True))
            self.assertEqual((len(plain), len(rewritten)), (len(self.ORACLE), len(self.ORACLE)))
            self.assertNotEqual(plain[0].co_code, rewritten[0].co_code)  # the rewrite is another bytecode
            equivalent = (
                lambda c: c,
                lambda c: c.replace(),
                lambda c: marshal.loads(marshal.dumps(c)),
                lambda c: marshal.loads(marshal.dumps(c.replace())),
            )
            # r6 pass 16 A1: every data field is part of the body, the qualified name, stack size and
            # line table included (a test can read each of them from its own frame).
            different = (
                lambda c: c.replace(co_consts=c.co_consts + (12345,)),
                lambda c: c.replace(co_name="test_zz"),
                lambda c: c.replace(co_firstlineno=c.co_firstlineno + 100),
                lambda c: c.replace(co_qualname="anything.else"),
                lambda c: c.replace(co_stacksize=c.co_stacksize + 1000),
                lambda c: c.replace(co_linetable=b""),
            )
            rng = random.Random(20261201)
            for trial in range(300):
                bodies_ = plugin._Bodies(base, None)
                picks = [rng.randrange(len(self.ORACLE)) for _ in range(rng.randint(1, 12))]
                idents = set()
                for index in picks:
                    form = rng.choice((plain, rewritten))
                    field, ident = bodies_.identify(rng.choice(equivalent)(form[index]))
                    self.assertEqual(field, "test_prop", (trial, index))
                    idents.add(ident)
                    field, _ = bodies_.identify(rng.choice(different)(form[index]))
                    self.assertTrue(field.startswith("!"), (trial, index, field))
                    if index == self.PAIR:  # r6 B1: its two code constants merged into one object
                        merged = merge(rng.choice(equivalent)(form[index]))
                        self.assertIs(*[c for c in merged.co_consts if type(c) is type(merged)])
                        field, _ = bodies_.identify(merged)
                        self.assertTrue(field.startswith("!"), (trial, index, field))
                    if index == self.STRINGS:  # r6 pass 18 A1: its merged strings split into two objects
                        code = rng.choice(equivalent)(form[index])
                        pair = next(c for c in code.co_consts if type(c) is tuple)
                        split = tuple(s.encode().decode() for s in pair)
                        self.assertIs(pair[0], pair[1])
                        self.assertIsNot(split[0], split[1])
                        field, _ = bodies_.identify(code.replace(co_consts=tuple(split if c is pair else c
                                                                                 for c in code.co_consts)))
                        self.assertTrue(field.startswith("!"), (trial, index, field))
                self.assertEqual(len(idents), len({self.ORACLE[i] for i in picks}), (trial, picks))

    def test_baseline_problems_refuses_a_floor_lowered_without_a_measurement(self) -> None:
        data = self.load()
        step = next(iter(data["steps"]))
        data["steps"][step]["min_ran"] = 0
        self.assertTrue(floor_module().baseline_problems(data))
        data = self.load()
        data["steps"][step]["reason"] = " "
        self.assertTrue(floor_module().baseline_problems(data))

    def test_baseline_problems_refuses_a_trailing_newline_in_a_head_or_module(self) -> None:
        # Adversary r2 A3: `re.match(... $)` accepts a final "\n" before the end.
        data = self.load()
        data["steps"]["shard8-demote-factory-bridge"]["measured"]["head"] += "\n"
        self.assertTrue(floor_module().baseline_problems(data))
        data = self.load()
        data["steps"]["shard8-demote-factory-bridge"]["modules"] = ["tools.coordination.test_demote_factory_bridge\n"]
        self.assertTrue(floor_module().baseline_problems(data))

    def test_baseline_problems_reports_a_scalar_modules_field_instead_of_raising(self) -> None:
        # Adversary r2 pass 5 A4.
        for value in (1, True, -1, 0.5):
            with self.subTest(value=value):
                data = baseline(1, 1)
                data["steps"]["s"]["modules"] = value
                self.assertTrue(floor_module().baseline_problems(data))

    def test_the_margin_is_exact_for_any_count(self) -> None:
        # Adversary r2 pass 5 A5: a float margin overflowed on a huge (valid) count.
        n = 10**400
        self.assertEqual(floor_module().margin(n), n // 50)
        for count in (0, 45, 100, 150, 484, 1900, 2187):
            self.assertEqual(floor_module().margin(count), max(2, math.ceil(count * 2 / 100)))

    def test_the_checker_never_writes_the_baseline(self) -> None:
        # The update path is a committed edit with its own reason line, never CI output.
        source = (ROOT / "tools" / "repo_hygiene" / "ci_pytest_count_floor.py").read_text(encoding="utf-8")
        self.assertNotRegex(source, r"write_text|\.write\(|open\([^)]*['\"][wa]")


def workflow_jobs(text: str) -> dict[str, str]:
    jobs = text[text.index("\njobs:\n") + 1 :]
    parts = re.split(r"(?m)^  ([a-z0-9-]+):\n", jobs)
    return {parts[i]: parts[i + 1] for i in range(1, len(parts), 2)}


def job_steps(job: str) -> list[str]:
    steps = job.split("\n    steps:\n", 1)[1]
    return ["      - " + s for s in ("\n" + steps).split("\n      - ")[1:]]


# The only step condition a required pytest step or its floor check may carry (adversary r1 A2:
# copying the pytest step's condition let `&& github.event_name == 'workflow_dispatch'` skip both on
# every required event). Shard 8 is the matrix leg that runs them; every other job runs them always.
ALLOWED_STEP_IF = {"repo-hygiene-python-windows-shard": "matrix.shard == 8"}


def _block(*lines: str) -> str:
    return "|\n" + "".join("          " + line + "\n" for line in lines)


# Each required pytest step, whole (adversary r1 pass 2 A1: a `function python { ... }` line put in
# front of the unchanged command replaced pytest with a step that copied another step's report).
# The floor binds the report to the step's modules at run time; this pins the step that writes it.
PYTEST_STEPS = {
    "shard8-guardrails": ("Run coordination and self-healing guardrails", _block(
        "python -m pytest `",
        "  tools\\coordination\\stuck_queue_checks\\test_stuck_queue_checks.py `",
        "  tests\\coordination `",
        "  tests\\docs `",
        "  --ignore=tests\\coordination\\test_lane_containment.py `",
        "  --ignore=tests\\coordination\\test_doctrine_outbox.py `",
        "  --ignore=tests\\coordination\\test_doctrine_outbox_concerns.py `",
        "  --ignore=tests\\coordination\\test_doctrine_outbox_hooks.py `",
        "  --ignore=tests\\coordination\\test_retire_lane_worktree.py `",
        "  --ignore=tests\\coordination\\test_build_guard.py `",
        "  --ignore=tests\\coordination\\test_heavy_slot_ab.py `",
        "  --ignore=tests\\coordination\\test_heavy_slot_order_proof.py `",
        "  --ignore=tests\\coordination\\test_lane_dirty_save.py `",
        "  -q",
    )),
    "shard8-demote-factory-bridge": ("Run demote-factory-bridge refusal-path tests", _block(
        "python -m pytest `", "  tools\\coordination\\test_demote_factory_bridge.py `", "  -q",
    )),
    "lane-containment": ("Run lane containment tests", "python -m pytest tests\\coordination\\test_lane_containment.py -q\n"),
    "coordination-heavy": ("Run heavy coordination tests", _block(
        "python -m pytest `",
        "  tests\\coordination\\test_doctrine_outbox.py `",
        "  tests\\coordination\\test_doctrine_outbox_concerns.py `",
        "  tests\\coordination\\test_doctrine_outbox_hooks.py `",
        "  tests\\coordination\\test_retire_lane_worktree.py `",
        "  -q",
    )),
    "slot-heavy": ("Run heavy slot and dirty-save tests", _block(
        "python -m pytest `",
        "  tests\\coordination\\test_heavy_slot_ab.py `",
        "  tests\\coordination\\test_heavy_slot_order_proof.py `",
        "  tests\\coordination\\test_lane_dirty_save.py `",
        "  -q",
    )),
    "guardrails-heavy": ("Run heavy guardrail tests", _block(
        "python -m pytest `",
        "  tools\\coordination\\test_coordination_guardrails.py `",
        "  tests\\coordination\\test_build_guard.py `",
        "  -q",
    )),
}
_ANY_IF_KEY = re.compile(r"(?m)^[ \t]+[\"']?if[\"']?[ \t]*:.*$")


def wiring_problems(workflow_text: str) -> list[str]:
    """Why tests.yml does not run every required pytest step under its floor check, or []."""
    problems: list[str] = []
    seen: dict[str, str] = {}
    for job_id, job in workflow_jobs(workflow_text.replace("\r\n", "\n")).items():
        if "\n    steps:\n" not in job:
            continue
        steps = job_steps(job)
        allowed_if = ALLOWED_STEP_IF.get(job_id)
        if_lines = [f"        if: {allowed_if}"] if allowed_if else []
        consumed: set[int] = set()
        for index, step in enumerate(steps):
            if index in consumed:
                continue
            code = re.sub(r"(?m)^[ \t]*#.*\n?", "", step)
            if not re.search(r"\bpytest\b", re.sub(r"pytest-floor-[a-z0-9-]+\.xml", "", code)):
                continue
            where = f"{job_id}: {step.splitlines()[0].strip()}"
            # The plugin and report options live in the step's own env (a step env overrides a
            # job-level PYTEST_ADDOPTS), next to the PYTHONPATH that keeps the plugin importable,
            # and those are that env's only keys.
            env = re.search(r"(?m)^        env:\n((?:          .*\n)+)", code + "\n")
            report = env and re.fullmatch(
                r"          PYTHONPATH: \$\{\{ github\.workspace \}\}\n"
                rf"          PYTEST_ADDOPTS: -p {re.escape(PLUGIN)} "
                r"--junitxml='\$\{\{ runner\.temp \}\}/pytest-floor-([a-z0-9-]+)\.xml'\n",
                env.group(1),
            )
            if not report:
                problems.append(f"{where}: no step env writing exactly one floor report")
                continue
            name = report.group(1)
            if name in seen:
                problems.append(f"{where}: floor report {name} is written twice")
            seen[name] = job_id
            if _ANY_IF_KEY.findall(code) != if_lines:
                problems.append(f"{where}: step condition {_ANY_IF_KEY.findall(code)} is not {if_lines}")
            if name in PYTEST_STEPS:
                title, body = PYTEST_STEPS[name]
                whole = (
                    f"      - name: {title}\n"
                    + "".join(line + "\n" for line in if_lines)
                    + "        shell: pwsh\n        env:\n"
                    + "          PYTHONPATH: ${{ github.workspace }}\n"
                    + f"          PYTEST_ADDOPTS: -p {PLUGIN} --junitxml='${{{{ runner.temp }}}}/pytest-floor-{name}.xml'\n"
                    + "        run: " + body
                )
                if code.rstrip("\n") + "\n" != whole:
                    problems.append(f"{where}: the step is not exactly the committed pytest step:\n{code}")
            else:
                problems.append(f"{where}: {name} is not a required pytest step")
            if index + 1 >= len(steps):
                problems.append(f"{where}: no floor check follows it")
                continue
            consumed.add(index + 1)
            check = re.sub(r"(?m)^[ \t]*#.*\n?", "", steps[index + 1]).rstrip("\n") + "\n"
            expected = (
                "      - name: Check the test-count floor of " + name + "\n"
                + "".join(line + "\n" for line in if_lines)
                + "        shell: " + GUARDED_SHELL + "\n"
                + "        run: python tools/repo_hygiene/ci_pytest_count_floor.py --step " + name
                + " --report $env:RUNNER_TEMP\\pytest-floor-" + name + ".xml\n"
            )
            if check != expected:
                problems.append(f"{where}: the next step is not exactly its floor check:\n{check}")
    if seen != EXPECTED_STEPS:
        problems.append(f"floor reports {seen} are not the required pytest steps {EXPECTED_STEPS}")
    return problems


class WorkflowWiringTests(unittest.TestCase):
    def setUp(self) -> None:
        self.workflow = WORKFLOW.read_text(encoding="utf-8").replace("\r\n", "\n")

    def test_every_pytest_step_writes_a_report_and_is_followed_by_its_floor_check(self) -> None:
        self.assertEqual(wiring_problems(self.workflow), [])

    def mutate(self, old: str, new: str, count: int = 1) -> str:
        self.assertEqual(self.workflow.count(old), count, old)
        return self.workflow.replace(old, new)

    def test_an_event_condition_on_a_pytest_step_and_its_check_is_refused(self) -> None:
        # Adversary r1 A2 (literal input): both shard8 pytest steps and their floor checks gated on
        # workflow_dispatch, so they skip on pull_request and merge_group.
        gated = "        if: matrix.shard == 8 && github.event_name == 'workflow_dispatch'\n"
        text = self.workflow
        for name in ("shard8-guardrails", "shard8-demote-factory-bridge"):
            check = f"      - name: Check the test-count floor of {name}\n        if: matrix.shard == 8\n"
            self.assertIn(check, text)
            text = text.replace(check, check.replace("        if: matrix.shard == 8\n", gated))
        for step in ("Run coordination and self-healing guardrails", "Run demote-factory-bridge refusal-path tests"):
            head = f"      - name: {step}\n        if: matrix.shard == 8\n"
            self.assertIn(head, text)
            text = text.replace(head, head.replace("        if: matrix.shard == 8\n", gated))
        self.assertTrue(wiring_problems(text))

    def test_a_condition_added_to_an_unconditioned_job_is_refused(self) -> None:
        gate = "        if: github.event_name == 'workflow_dispatch'\n"
        for spelling in (gate, gate.replace("if:", "'if':"), gate.replace("if:", '"if":')):
            with self.subTest(spelling=spelling):
                text = self.mutate(
                    "      - name: Run heavy slot and dirty-save tests\n",
                    "      - name: Run heavy slot and dirty-save tests\n" + spelling,
                )
                text = text.replace(
                    "      - name: Check the test-count floor of slot-heavy\n",
                    "      - name: Check the test-count floor of slot-heavy\n" + spelling,
                )
                self.assertTrue(wiring_problems(text))

    def test_a_shadowing_line_before_the_pytest_command_is_refused(self) -> None:
        # Adversary r1 pass 2 A1 (literal input) and pass 10 A1 of #948 (`function python { }`).
        command = "          python -m pytest `\n            tools\\coordination\\test_demote_factory_bridge.py `\n"
        copy = (
            "          function python { Copy-Item \"$env:RUNNER_TEMP\\pytest-floor-shard8-guardrails.xml\" "
            "\"$env:RUNNER_TEMP\\pytest-floor-shard8-demote-factory-bridge.xml\" }\n"
        )
        for line in (copy, "          function python { }\n", "          Set-Alias python echo\n"):
            with self.subTest(line=line):
                self.assertTrue(wiring_problems(self.mutate(command, line + command)))
        # Anything appended to a one-line command, or a changed shell, is refused too.
        self.assertTrue(wiring_problems(self.mutate("test_lane_containment.py -q\n", "test_lane_containment.py -q -x\n")))
        self.assertTrue(wiring_problems(self.mutate(
            "      - name: Run heavy guardrail tests\n        shell: pwsh\n",
            "      - name: Run heavy guardrail tests\n        shell: bash\n",
        )))

    def test_a_step_env_without_the_plugin_or_its_path_is_refused(self) -> None:
        # Adversary r2 A1: without the plugin nothing is marked as called (the floor fails), and
        # the wiring refuses the env too, so the failure names its cause.
        report = "--junitxml='${{ runner.temp }}/pytest-floor-lane-containment.xml'"
        self.assertTrue(wiring_problems(self.mutate(f"-p {PLUGIN} {report}", report)))
        self.assertTrue(wiring_problems(self.mutate("          PYTHONPATH: ${{ github.workspace }}\n", "", count=6)))

    def test_a_removed_or_loosened_floor_check_is_refused(self) -> None:
        check = (
            "      - name: Check the test-count floor of lane-containment\n"
            "        shell: " + GUARDED_SHELL + "\n"
            "        run: python tools/repo_hygiene/ci_pytest_count_floor.py --step lane-containment"
            " --report $env:RUNNER_TEMP\\pytest-floor-lane-containment.xml\n"
        )
        self.assertTrue(wiring_problems(self.mutate(check, "")))
        loosened = check.replace("        shell:", "        continue-on-error: true\n        shell:")
        self.assertTrue(wiring_problems(self.mutate(check, loosened)))
        self.assertTrue(wiring_problems(self.mutate("--step lane-containment", "--step lane-containment || true")))


if __name__ == "__main__":
    unittest.main()
