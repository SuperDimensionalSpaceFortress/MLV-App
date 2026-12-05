"""Runtime test-count floor for the required pytest steps of .github/workflows/tests.yml.

CI-HYGIENE-PYTEST-RUN-PIN-1. Each required pytest step loads ci_pytest_floor_plugin.py and writes a
junit xml report through its own step env (``PYTHONPATH: ${{ github.workspace }}`` and
``PYTEST_ADDOPTS: -p tools.repo_hygiene.ci_pytest_floor_plugin --junitxml='${{ runner.temp }}/pytest-floor-<step>.xml'``;
a step env overrides a job-level PYTEST_ADDOPTS, the quotes keep a Windows path's backslashes
through pytest's shlex split, and PYTHONPATH keeps the plugin importable for a nested pytest that
inherits the env from another directory) and the step after it runs

    python tools/repo_hygiene/ci_pytest_count_floor.py --step <step> --report <that report>

(by path, not ``-m``: the merged #948 text checks refuse a ``-m`` token anywhere after the heavy jobs'
``pytest``; the script imports only the standard library)

which fails the job when the report is missing or unreadable, or when pytest REPORTED (collected and
reached the run loop, so not deselected at any point) or RAN (reported, its own code ran, not skipped
or xfailed) fewer distinct tests than the step's committed floor in ci_pytest_count_floor.json (both
counted from the plugin's record ``<report>.floor.json``, which reads pytest's item objects; a test
counts as ran only when its collected code object started while pytest had that item set up), when the report
records a failed or errored test (the
pytest step's exit code was swallowed), or when it holds a test outside the step's committed
``modules`` (another step's report copied over this one). A step owns a junit classname when one of
its modules or packages is the most specific match for it across all steps. A text pin on the workflow can be dodged by a spelling it does
not read (``function python { }``, ``PYTEST_ADDOPTS: --collect-only``, an attached ``-ktest_x``, a
conftest that deselects or skips); every one of those changes the counts pytest itself reports, so
this check catches them at run time, whatever the YAML says. Its limit: the record is written inside
the pytest process, so committed code in that process that rewrites the record or the report after
they are written is not caught here (see ci_pytest_floor_plugin.py; out-of-process attestation is
a separate card).

The floor of a step is its measured count minus a margin, ``max(2, ceil(2 % of the count))``, so
normal test additions (which only raise the counts) never fail and a few environment-dependent skips
do not either. The baseline is never written by CI and this module has no write path: when a change
removes tests and a count falls under its floor, that change re-measures the step from a hosted run
and edits its entry (``measured.run``, ``measured.head``, the counts, both floors) with a new
``reason`` line saying why, in the same committed diff, where review sees it.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

SCHEMA = "ci-pytest-count-floor.v1"
DEFAULT_BASELINE = Path(__file__).resolve().with_name("ci_pytest_count_floor.json")
_HEAD = re.compile(r"[0-9a-f]{40}")
# The record ci_pytest_floor_plugin.py writes beside the junit report (that module is loaded into
# pytest; this script runs by path and stays standard-library only, so both names are repeated).
RECORD_SCHEMA = "ci-pytest-floor-record.v2"
# ci_pytest_floor_plugin.UNREADABLE_BODY: the ``code`` field of a row whose body the recorder could not
# read, ``<this><exception type>@<node id>`` (r6 B2 class: a typed problem naming the test).
UNREADABLE_BODY = "!unreadable-body="


def record_path(report: Path) -> Path:
    return report.with_suffix(".floor.json")


def margin(measured: int) -> int:
    """How far under its measurement a floor sits: 2 %, at least 2 tests (integer arithmetic)."""
    return max(2, (measured * 2 + 99) // 100)


def _count(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def baseline_problems(data: object) -> list[str]:
    """Why a baseline document is not a valid committed floor, or [] when it is."""
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        return [f"baseline: schema is not {SCHEMA!r}"]
    steps = data.get("steps")
    if not isinstance(steps, dict) or not steps:
        return ["baseline: 'steps' is not a non-empty mapping"]
    problems = []
    for step, entry in steps.items():
        if not isinstance(entry, dict):
            problems.append(f"baseline: step {step!r} is not a mapping")
            continue
        measured = entry.get("measured")
        if not isinstance(entry.get("job"), str) or not entry["job"]:
            problems.append(f"baseline: step {step!r} names no job")
        if not isinstance(entry.get("reason"), str) or not entry["reason"].strip():
            problems.append(f"baseline: step {step!r} has no reason line")
        if not isinstance(measured, dict):
            problems.append(f"baseline: step {step!r} has no measurement")
            continue
        if not (isinstance(measured.get("run"), int) and not isinstance(measured.get("run"), bool)):
            problems.append(f"baseline: step {step!r} measurement names no run id")
        if not isinstance(measured.get("head"), str) or not _HEAD.fullmatch(measured["head"]):
            problems.append(f"baseline: step {step!r} measurement names no 40-hex head")
        for kind in ("reported", "ran"):
            floor, count = entry.get(f"min_{kind}"), measured.get(kind)
            if not (_count(floor) and _count(count)):
                problems.append(f"baseline: step {step!r} min_{kind} or measured.{kind} is not a count")
            elif floor != count - margin(count):
                problems.append(
                    f"baseline: step {step!r} min_{kind}={floor} is not measured.{kind} {count} minus the "
                    f"margin {margin(count)} (= {count - margin(count)}); re-measure instead of moving the floor"
                )
        if _count(measured.get("ran")) and _count(measured.get("reported")) and measured["ran"] > measured["reported"]:
            problems.append(f"baseline: step {step!r} measured more ran than reported tests")
        modules = entry.get("modules")
        if not (isinstance(modules, list) and modules and all(isinstance(m, str) and _MODULE.fullmatch(m) for m in modules)):
            problems.append(f"baseline: step {step!r} names no dotted test modules or packages")
    owners: dict[str, str] = {}
    for step, entry in steps.items():
        modules = entry.get("modules") if isinstance(entry, dict) else None
        for module in modules if isinstance(modules, list) else []:
            if isinstance(module, str) and owners.setdefault(module, step) != step:
                problems.append(f"baseline: module {module!r} is named by steps {owners[module]!r} and {step!r}")
    return problems


_MODULE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*")


def owning_step(classname: str, steps: dict) -> str | None:
    """The step whose committed module list holds ``classname`` most specifically (a module or
    package matches itself and anything under it), or None when no step's does."""
    best, best_len = None, -1
    for step, entry in steps.items():
        for module in entry["modules"]:
            if (classname == module or classname.startswith(module + ".")) and len(module) > best_len:
                best, best_len = step, len(module)
    return best


def is_test_file_pin(pinned: str) -> bool:
    """A pinned name whose last part has pytest's test file shape (``test_*`` / ``*_test``) names a
    test FILE; any other pinned name is a package. Read from the committed name alone, never from
    the checkout (adversary r4 pass 11 A3: with the pinned file absent, a filesystem test turned it
    back into a package)."""
    last = pinned.rsplit(".", 1)[-1]
    return last.startswith("test_") or last.endswith("_test")


def owning_file_step(module: str, steps: dict) -> str | None:
    """``owning_step`` for a record row, whose name is a test FILE's dotted module: a test file pin
    owns that file only, never a directory beside it with the same name (adversary r4 pass 10 A1:
    test_demote_factory_bridge/foreign_tests.py); a package pin owns its subtree."""
    best, best_len = None, -1
    for step, entry in steps.items():
        for pinned in entry["modules"]:
            if module == pinned or (module.startswith(pinned + ".") and not is_test_file_pin(pinned)):
                if len(pinned) > best_len:
                    best, best_len = step, len(pinned)
    return best


def record_rows(record_text: str) -> list[dict]:
    """The rows of a ci_pytest_floor_plugin.py record; raises ValueError when it is not one."""
    try:
        data = json.loads(record_text)
    except ValueError as exc:
        raise ValueError(f"the floor record is not json ({exc})") from None
    rows = data.get("tests") if isinstance(data, dict) and data.get("schema") == RECORD_SCHEMA else None
    if not isinstance(rows, list) or not all(
        isinstance(row, dict)
        and isinstance(row.get("module"), str)
        and isinstance(row.get("code"), str)
        and isinstance(row.get("key"), str)
        and all(isinstance(row.get(flag), bool) for flag in ("reached", "called", "skipped", "failed"))
        for row in rows
    ):
        raise ValueError(f"the floor record is not a {RECORD_SCHEMA} document")
    return rows


def report_counts(report_text: str, record_text: str) -> tuple[int, int]:
    """(reported, ran): distinct tests of the plugin's record that reached pytest's run loop, and
    those of them whose own code ran and that were not skipped or xfailed; raises ValueError when
    either document is not what it should be.

    The record is read from pytest's item objects, not from junit attributes a conftest can rewrite
    (adversary r2 pass 5 A1-A3), and a test's ``key`` is its identity, so one test collected many
    times is one test (pass 4 A2, pass 5 A2). ``reached`` is set only when pytest runs the item's
    protocol, so a test deselected after the record was read is not reported (r4: pass 8 A2), and
    ``reported`` is further capped by the junit test elements written. ``called`` is set only when
    the test's collected code object starts while pytest has that very item set up (r8), so ``--setup-only`` /
    ``--setup-plan`` call nothing (r1 A1) whatever fixture subtests add (pass 4 A1), and a swapped
    or bypassed callable calls nothing either (r4: pass 8 A1, pass 9 A1). ``ran`` is further capped
    by the junit suites' ``tests`` minus ``skipped`` totals."""
    rows = record_rows(record_text)
    reported = {row["key"] for row in rows if row["reached"]}
    called = {row["key"] for row in rows if row["reached"] and row["called"] and not row["skipped"]}
    suites = _suites(report_text)
    by_totals = 0
    for suite in suites:
        try:
            by_totals += int(suite.attrib["tests"]) - int(suite.attrib["skipped"])
        except (KeyError, ValueError):
            raise ValueError("a <testsuite> has no integer 'tests' and 'skipped' totals") from None
    # A collection report (classname "") is no test; every other element is one test pytest wrote.
    written = sum(1 for suite in suites for case in suite.iter("testcase") if case.get("classname"))
    return min(len(reported), written), max(0, min(len(called), by_totals))


def _failed(report_text: str) -> int:
    cases = [case for suite in _suites(report_text) for case in suite.iter("testcase")]
    return sum(1 for case in cases if case.find("failure") is not None or case.find("error") is not None)


def _suites(report_text: str) -> list[ET.Element]:
    try:
        root = ET.fromstring(report_text)
    except ET.ParseError as exc:
        raise ValueError(f"the report is not well-formed xml ({exc})") from None
    if root.tag == "testsuites":
        suites = root.findall("testsuite")
    elif root.tag == "testsuite":
        suites = [root]
    else:
        raise ValueError(f"the report's root element is <{root.tag}>, not a junit <testsuites>/<testsuite>")
    if not suites:
        raise ValueError("the report holds no <testsuite>")
    return suites


def floor_problems(step: str, report_text: str | None, baseline: object, record_text: str | None = None) -> list[str]:
    """Why ``step``'s report and floor record break its committed floor, or [] when they meet it."""
    problems = baseline_problems(baseline)
    if problems:
        return problems
    entry = baseline["steps"].get(step)  # type: ignore[index]
    if entry is None:
        return [f"{step}: this step has no committed floor in ci_pytest_count_floor.json"]
    if report_text is None:
        return [f"{step}: the junit report is missing: pytest never ran, or something other than pytest ran"]
    if record_text is None:
        return [f"{step}: the floor record is missing: pytest ran without ci_pytest_floor_plugin, or not at all"]
    try:
        reported, ran = report_counts(report_text, record_text)
        rows = record_rows(record_text)
        # A collection report (a module skipped or broken at import) is no test item, so it has no
        # record row; pytest writes it with an empty classname and the module's dotted path as its
        # name (adversary r1 pass 3 A1; r2 pass 6 A2: 8c983803 had dropped this binding).
        addresses = [
            case.get("classname") or case.get("name") or ""
            for suite in _suites(report_text)
            for case in suite.iter("testcase")
        ]
    except ValueError as exc:
        return [f"{step}: {exc}"]
    # Bind the run to this step's own tests twice, and require both: every record row by its test's
    # file as pytest collected and imported it (adversary r1 pass 2 A1: a shadowed `python` copied
    # shard 8's guardrails report over the demote step's; r2 pass 5 A3: a conftest relabelled another
    # step's tests with this step's junit classname; pass 6 A1: a conftest rewrote item.path), and
    # every junit element by its classname, or its name for a collection report (pass 6 A2); and
    # every record row by the file its test's own code was compiled from (r4: pass 8 A3, pass 9 A2:
    # another file's functions re-parented under, or exported through, this step's module).
    steps = baseline["steps"]  # type: ignore[index]
    # A test whose body the recorder could not read is named, with the reason, and owned by no step.
    unreadable = sorted(row["code"][len(UNREADABLE_BODY):] for row in rows if row["code"].startswith(UNREADABLE_BODY))
    if unreadable:
        problems.append(
            f"{step}: the recorder could not read the body of {len(unreadable)} tests, e.g. {unreadable[:3]} "
            "(<exception>@<test>; the run is refused, not counted)"
        )
    foreign = [row["module"] for row in rows if owning_file_step(row["module"], steps) != step]
    foreign += [f"code:{row['code']}" for row in rows
                if owning_file_step(row["code"], steps) != step and not row["code"].startswith(UNREADABLE_BODY)]
    foreign += [address for address in addresses if owning_step(address, steps) != step]
    if foreign:
        problems.append(
            f"{step}: the report holds {len(foreign)} tests outside this step's modules "
            f"{entry['modules']}, e.g. {sorted(set(foreign))[:3]} (another step's report, or a forged one)"
        )
    if reported < entry["min_reported"]:
        problems.append(
            f"{step}: pytest reported {reported} tests, under the committed floor of {entry['min_reported']} "
            "(tests were deselected, filtered or not collected)"
        )
    if ran < entry["min_ran"]:
        problems.append(
            f"{step}: pytest ran {ran} tests, under the committed floor of {entry['min_ran']} "
            "(tests were skipped, collected only, or not run)"
        )
    failed = max(_failed(report_text), sum(1 for row in rows if row["failed"]))
    if failed:
        # The pytest step's own exit code should already have failed the job; a report with failures
        # reaching this step means that exit code was swallowed, so the floor fails it instead.
        problems.append(f"{step}: the report records {failed} failed or errored tests")
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--step", required=True)
    parser.add_argument("--report", required=True, type=Path)
    parser.add_argument("--baseline", type=Path, default=DEFAULT_BASELINE)
    args = parser.parse_args(argv)
    try:
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"COUNT FLOOR FAILED {args.step}: cannot read the baseline {args.baseline}: {exc}")
        return 1
    record = record_path(args.report)
    try:
        report_text = args.report.read_text(encoding="utf-8") if args.report.is_file() else None
        record_text = record.read_text(encoding="utf-8") if record.is_file() else None
    except (OSError, UnicodeDecodeError) as exc:
        print(f"COUNT FLOOR FAILED {args.step}: cannot read the report {args.report} or its record {record}: {exc}")
        return 1
    problems = floor_problems(args.step, report_text, baseline, record_text)
    if problems:
        for problem in problems:
            print(f"COUNT FLOOR FAILED {problem}")
        return 1
    entry = baseline["steps"][args.step]
    reported, ran = report_counts(report_text, record_text)  # type: ignore[arg-type]
    print(
        f"COUNT FLOOR OK {args.step}: reported={reported} (floor {entry['min_reported']}) "
        f"ran={ran} (floor {entry['min_ran']})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
