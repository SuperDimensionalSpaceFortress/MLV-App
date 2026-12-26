"""Tests for tools/repo_hygiene/runtime_floor_suites.py and tools/coordination/runtime-floors.json.

RUNTIME-FLOOR-LOCAL-MATRIX-1 (CoS FWO-DEFECT-PREVENT-1 item 5). Two halves:

* the checked-in manifest: valid schema, every declared floor cites a real line that still contains the quoted
  text, every named suite file exists;
* the runner, against throwaway git repos: a suite that passes on pwsh 7 but fails on Windows PowerShell 5.1
  exits 1 when both are declared and present (RED), the same suite without the 7-only operator exits 0
  (GREEN); an absent runtime prints SKIP_ABSENT and is not a pass; an unmapped diff exits 0 "none mapped";
  a row naming a missing suite file exits 2.
"""

from __future__ import annotations

import base64
import contextlib
import importlib.util
import io
import itertools
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import runtime_floor_suites as rfs

REPO_ROOT = Path(__file__).resolve().parents[2]
MANIFEST = REPO_ROOT / rfs.DEFAULT_MANIFEST
HAVE_5_1 = rfs.detect_runtime("powershell-5.1")["argv"] is not None
HAVE_PWSH = rfs.detect_runtime("pwsh")["argv"] is not None
HAVE_PYTEST = importlib.util.find_spec("pytest") is not None
THIS_PY = "python-%d.%d" % sys.version_info[:2]
EVIDENCE = [{"file": "x", "line": 1, "contains": "x"}]
GIT = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false", "-c", "core.autocrlf=false"]


def row(row_id, globs, runtimes, suites, **extra):
    base = {"id": row_id, "globs": globs, "floor": "declared" if runtimes else "undeclared", "runtimes": runtimes,
            "suites": suites}
    if runtimes:
        base["evidence"] = EVIDENCE
    else:
        base["note"] = "searched; nothing stated"
    base.update(extra)
    return base


def manifest_of(*rows):
    return {"schema": rfs.SCHEMA, "rows": list(rows)}


class FixtureRepo:
    """A throwaway git repo: `base` tag holds base_files, HEAD holds base_files + head_files."""

    def __init__(self, test: unittest.TestCase, manifest: dict, base_files: dict, head_files: dict):
        self.root = Path(tempfile.mkdtemp(prefix="rfs-fixture-"))
        test.addCleanup(shutil.rmtree, str(self.root), True)
        self._git("init", "-q")
        self._write(base_files)
        self._write({"manifest.json": json.dumps(manifest)})
        self._commit("base")
        self._git("tag", "base")
        self._write(head_files)
        self._commit("head")

    def _write(self, files: dict) -> None:
        for rel, text in files.items():
            target = self.root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, encoding="utf-8", newline="\n")

    def _git(self, *args: str) -> str:
        done = subprocess.run(GIT + list(args), cwd=str(self.root), capture_output=True, text=True)
        if done.returncode != 0:
            raise AssertionError(done.stderr)
        return done.stdout

    def _commit(self, message: str) -> None:
        self._git("add", "-A")
        self._git("commit", "-q", "-m", message)

    def run(self, *extra: str, detect=rfs.detect_runtime) -> tuple[int, str]:
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", str(self.root), "--base", "base", "--manifest",
                             str(self.root / "manifest.json"), "--timeout", "120", *extra], detect=detect)
        return code, buffer.getvalue()

    def porcelain(self) -> str:
        return self._git("status", "--porcelain", "--ignored")


SEVEN_ONLY = "$a = $null\n$b = $a ?? 'fallback'\nexit 0\n"
PORTABLE = "$a = $null\nif ($null -eq $a) { $b = 'fallback' }\nexit 0\n"


class CheckedInManifestTests(unittest.TestCase):
    def setUp(self):
        self.data = json.loads(MANIFEST.read_text(encoding="utf-8"))

    def test_schema_is_valid(self):
        self.assertEqual([], rfs.validate_manifest(self.data))

    def test_every_declared_floor_cites_a_real_line(self):
        self.assertEqual([], rfs.check_evidence(self.data, REPO_ROOT))

    def test_every_named_suite_file_exists(self):
        missing = [f"{r['id']}: {s['path']}" for r in self.data["rows"] for s in r["suites"]
                   if s.get("path") and not (REPO_ROOT / s["path"].split("::", 1)[0]).is_file()]
        self.assertEqual([], missing)

    def test_undeclared_rows_are_listed_not_invented(self):
        undeclared = [r for r in self.data["rows"] if r["floor"] == "undeclared"]
        self.assertTrue(undeclared)
        for r in undeclared:
            self.assertEqual([], r["runtimes"], r["id"])
            self.assertNotIn("evidence", r, r["id"])

    def test_the_two_hosts_that_broke_in_468_are_both_represented(self):
        runtimes = {rt for r in self.data["rows"] for rt in r["runtimes"]}
        self.assertTrue({"powershell-5.1", "pwsh"} <= runtimes)
        self.assertTrue(any(rt.startswith("python-") for rt in runtimes))

    def test_ci_python_pin_matches_the_declared_python(self):
        pin = (REPO_ROOT / ".python-version").read_text(encoding="utf-8").strip()
        for r in self.data["rows"]:
            for rt in r["runtimes"]:
                if rt.startswith("python-"):
                    self.assertTrue(pin.startswith(rt.split("-", 1)[1] + "."), f"{r['id']}: {rt} vs .python-version {pin}")


CITED_MODULE = (
    "function Invoke-DvOther {\n"
    "    $exe = 'C:\\Program Files\\PowerShell\\7\\pwsh.exe'\n"
    "}\n"
    "\n"
    "function Invoke-DvLeg {\n"
    "    param($Path)\n"
    "    $exe = 'C:\\Program Files\\PowerShell\\7\\pwsh.exe'\n"
    "    $unique = 'only-here'\n"
    "}\n"
    "\n"
    "function Invoke-DvTail {\n"
    "    $tail = 1\n"
    "}\n"
)


class AnchorCitationTests(unittest.TestCase):
    """A floor is cited by a unique text anchor, so an edit above it never turns the checked manifest red."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="rfs-anchor-"))
        self.addCleanup(shutil.rmtree, str(self.root), True)
        self.module = self.root / "mod.psm1"
        self.module.write_text(CITED_MODULE, encoding="utf-8", newline="\n")

    def problems(self, **item):
        evidence = {"file": "mod.psm1", "line": 1, **item}
        data = manifest_of(row("a", ["mod.psm1"], ["pwsh"], [{"kind": "ps-parse"}], evidence=[evidence]))
        self.assertEqual([], rfs.validate_manifest(data))
        return rfs.check_evidence(data, self.root)

    def test_an_edit_above_the_cited_text_keeps_the_citation_clean(self):
        cited = {"line": 8, "contains": "'only-here'"}
        scoped = {"line": 7, "contains": "pwsh.exe", "within": "function Invoke-DvLeg"}
        self.assertEqual([], self.problems(**cited))
        self.assertEqual([], self.problems(**scoped))
        self.module.write_text("# new header\n" * 40 + CITED_MODULE, encoding="utf-8", newline="\n")
        self.assertEqual([], self.problems(**cited))
        self.assertEqual([], self.problems(**scoped))

    def test_a_stale_line_hint_is_never_a_problem(self):
        self.assertEqual([], self.problems(line=9999, contains="'only-here'"))

    def test_the_resolved_line_is_reported(self):
        lines = CITED_MODULE.splitlines()
        item = {"contains": "pwsh.exe", "within": "function Invoke-DvLeg"}
        self.assertEqual((7, None), rfs.resolve_evidence(item, lines))

    def test_a_contains_that_matches_twice_in_its_scope_is_a_problem(self):
        found = self.problems(contains="pwsh.exe")
        self.assertEqual(1, len(found), found)
        self.assertIn("mod.psm1", found[0])
        self.assertIn("matches 2 lines", found[0])

    def test_within_scopes_a_repeated_literal_down_to_one_match(self):
        self.assertEqual([], self.problems(contains="pwsh.exe", within="function Invoke-DvOther"))

    def test_a_contains_that_matches_nowhere_is_a_problem(self):
        found = self.problems(contains="no-such-text")
        self.assertEqual(1, len(found), found)
        self.assertIn("matches 0 lines", found[0])

    def test_a_contains_outside_its_within_block_is_a_problem(self):
        found = self.problems(contains="$tail", within="function Invoke-DvLeg")
        self.assertEqual(1, len(found), found)
        self.assertIn("matches 0 lines", found[0])

    def test_a_missing_within_anchor_is_a_problem(self):
        found = self.problems(contains="pwsh.exe", within="function Invoke-Gone")
        self.assertEqual(1, len(found), found)
        self.assertIn("mod.psm1", found[0])
        self.assertIn("'function Invoke-Gone'", found[0])
        self.assertIn("matches 0 lines", found[0])

    def test_an_ambiguous_within_anchor_is_a_problem(self):
        found = self.problems(contains="$tail", within="function Invoke-Dv")
        self.assertEqual(1, len(found), found)
        self.assertIn("matches 3 lines", found[0])

    def test_validate_manifest_accepts_the_old_shape_and_the_anchor_shape(self):
        old = {"file": "x", "line": 1, "contains": "x"}
        for evidence in (old, {**old, "within": "y"}, {"file": "x", "contains": "x"}):
            data = manifest_of(row("a", ["x"], ["pwsh"], [{"kind": "ps-parse"}], evidence=[evidence]))
            self.assertEqual([], rfs.validate_manifest(data), evidence)
        for evidence in ({**old, "within": ""}, {**old, "within": 3}, {**old, "line": "1"}, {**old, "line": True},
                         {"file": "x", "line": 1}):
            data = manifest_of(row("a", ["x"], ["pwsh"], [{"kind": "ps-parse"}], evidence=[evidence]))
            self.assertTrue(rfs.validate_manifest(data), evidence)


YAML_JOBS = (
    "jobs:\n"
    "  route:\n"
    "    runs-on: x\n"
    "    steps:\n"
    "      - name: Set up\n"
    "        with:\n"
    "          python-version-file: \".python-version\"\n"
    "      # deeper comment\n"
    "      - name: Derive\n"
    "        run: |\n"
    "          python tools/x.py\n"
    "\n"
    "  # sibling comment\n"
    "  other:\n"
    "    runs-on: y\n"
    "    steps:\n"
    "      - run: other-step\n"
)
YAML_BLANK_LINE = (
    "jobs:\n"
    "  route:\n"
    "    steps:\n"
    "      - run: before-blank\n"
    "\n"
    "      - run: after-blank\n"
    "  other:\n"
    "    steps:\n"
    "      - run: other-step\n"
)
YAML_COMMENT_SPLIT = (
    "jobs:\n"
    "  route:\n"
    "    steps:\n"
    "      - run: before\n"
    "  # same-indent comment\n"
    "      - run: after\n"
)
HERE_STRING = "function Foo {\n    $x = @'\ncol-zero text\n'@\n    $after = 1\n}\n"
ALLMAN = "function Bar\n{\n    $body = 1\n}\n"
BLANKS = "function Baz {\n    $a = 1\n\n   \n    $b = 2\n}\n"


class ScopeBoundaryTests(unittest.TestCase):
    """RUNTIME-FLOOR-CITE-ANCHOR-FOLLOWUPS-1: the ``within`` scope ends at the first non-blank line indented no deeper
    than the anchor line. Rows marked PIN record that behaviour; each one is an EARLY end, which can only turn a
    citation red (``matches 0 lines``) and can never resolve it to a different line, because ``contains`` must still
    be unique inside the shorter scope. An early end at a comment is seen through, so a duplicate past it is red;
    one past a column-zero code line is not (the PIN marked known limit)."""

    def resolve(self, text, contains, within):
        return rfs.resolve_evidence({"contains": contains, "within": within}, text.splitlines())

    def assertUnresolved(self, result):
        line, problem = result
        self.assertIsNone(line)
        self.assertIn("matches 0 lines", problem)

    def test_yaml_job_scope_resolves_a_line_in_the_job(self):
        self.assertEqual((7, None), self.resolve(YAML_JOBS, "python-version-file", "  route:"))

    def test_yaml_deeper_indented_comment_stays_inside_the_job(self):  # PIN
        self.assertEqual((11, None), self.resolve(YAML_JOBS, "python tools/x.py", "  route:"))

    def test_yaml_blank_line_does_not_end_the_job_scope(self):  # PIN
        # the cited line sits AFTER the blank line, so the scope must have run through it
        self.assertEqual((6, None), self.resolve(YAML_BLANK_LINE, "after-blank", "  route:"))

    def test_yaml_sibling_job_is_outside_the_scope(self):  # PIN
        self.assertUnresolved(self.resolve(YAML_JOBS, "other-step", "  route:"))
        self.assertEqual((17, None), self.resolve(YAML_JOBS, "other-step", "  other:"))

    def test_yaml_same_indent_comment_ends_the_scope_early(self):  # PIN
        self.assertEqual((4, None), self.resolve(YAML_COMMENT_SPLIT, "before", "  route:"))
        self.assertUnresolved(self.resolve(YAML_COMMENT_SPLIT, "after", "  route:"))

    def test_column_zero_line_ends_the_scope_early(self):  # PIN
        self.assertEqual((2, None), self.resolve(HERE_STRING, "$x", "function Foo"))
        self.assertUnresolved(self.resolve(HERE_STRING, "$after", "function Foo"))

    def test_next_line_opening_brace_leaves_an_empty_scope(self):  # PIN
        self.assertUnresolved(self.resolve(ALLMAN, "$body", "function Bar"))

    def test_blank_and_whitespace_only_lines_stay_inside_the_scope(self):  # PIN
        self.assertEqual((5, None), self.resolve(BLANKS, "$b", "function Baz"))

    def test_an_early_end_never_resolves_to_a_different_line(self):  # PIN
        # the cited text also exists past the early end; the scoped lookup must report a problem, not that other hit
        text = "function Foo {\n    $tag = 1\n# col-zero\n    $tag = 2\n}\n"
        self.assertEqual((2, None), self.resolve(text, "$tag = 1", "function Foo"))
        self.assertUnresolved(self.resolve(text, "$tag = 2", "function Foo"))


    def test_a_duplicate_across_a_comment_early_end_is_ambiguous_not_unique(self):
        # the same-indent comment ends the narrow scope, but the job goes on: a second match after it must keep the
        # cite from resolving as unique to the first
        text = YAML_COMMENT_SPLIT.replace("run: after", "run: before")
        line, problem = self.resolve(text, "run: before", "  route:")
        self.assertIsNone(line)
        self.assertIn("matches 2 lines", problem)
        self.assertIn("early", problem)

    def test_a_comment_at_column_zero_does_not_hide_a_duplicate(self):
        text = "function Foo {\n    $tag = 1\n# col-zero\n    $tag = 1\n}\n"
        line, problem = self.resolve(text, "$tag = 1", "function Foo")
        self.assertIsNone(line)
        self.assertIn("matches 2 lines", problem)

    def test_a_comment_before_a_sibling_does_not_widen_the_scope_into_it(self):  # PIN
        text = YAML_JOBS.replace("other-step", "python tools/x.py")
        self.assertEqual((11, None), self.resolve(text, "python tools/x.py", "  route:"))

    def test_a_duplicate_past_a_column_zero_code_line_is_not_seen(self):  # PIN (known limit)
        # a here-string body at column zero cannot be told from the next top-level declaration, so the scope ends
        # there and a second match beyond it is invisible: the cite resolves to the first
        text = "function Foo {\n    $tag = 1\ncol-zero text\n    $tag = 1\n}\n"
        self.assertEqual((2, None), self.resolve(text, "$tag = 1", "function Foo"))


class EvidenceReportTests(unittest.TestCase):
    """The resolved line is reported next to the hint; drift is advice, never a failure."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="rfs-report-"))
        self.addCleanup(shutil.rmtree, str(self.root), True)
        (self.root / "mod.psm1").write_text(CITED_MODULE, encoding="utf-8", newline="\n")

    def manifest(self, *items):
        evidence = [{"file": "mod.psm1", **item} for item in items]
        return manifest_of(row("a", ["mod.psm1"], ["pwsh"], [{"kind": "ps-parse"}], evidence=evidence))

    def test_report_names_resolved_line_beside_each_hint(self):
        data = self.manifest({"line": 8, "contains": "'only-here'"},
                             {"line": 3, "contains": "pwsh.exe", "within": "function Invoke-DvLeg"},
                             {"contains": "$tail"})
        report = rfs.evidence_report(data, self.root)
        self.assertEqual(3, len(report), report)
        self.assertIn("resolved line 8, hint 8 (in sync)", report[0])
        self.assertIn("resolved line 7, hint 3 (drifted by 4)", report[1])
        self.assertIn("resolved line 12, no hint", report[2])
        for line in report:
            self.assertIn("a: mod.psm1: ", line)

    def test_drift_is_not_a_problem(self):
        data = self.manifest({"line": 9999, "contains": "'only-here'"})
        self.assertEqual([], rfs.check_evidence(data, self.root))
        self.assertIn("drifted by", rfs.evidence_report(data, self.root)[0])

    def test_report_lists_an_unresolvable_citation_as_unresolved(self):
        data = self.manifest({"line": 1, "contains": "no-such-text"})
        report = rfs.evidence_report(data, self.root)
        self.assertEqual(1, len(report), report)
        self.assertIn("UNRESOLVED", report[0])
        self.assertIn("matches 0 lines", report[0])

    def run_cli(self, data):
        (self.root / "manifest.json").write_text(json.dumps(data), encoding="utf-8")
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", str(self.root), "--manifest", str(self.root / "manifest.json"),
                             "--check-evidence"])
        return code, buffer.getvalue()

    def test_check_evidence_flag_exits_0_on_drift_and_prints_the_report(self):
        code, out = self.run_cli(self.manifest({"line": 9999, "contains": "'only-here'"}))
        self.assertEqual(0, code, out)
        self.assertIn("resolved line 8, hint 9999 (drifted by 9991)", out)

    def test_check_evidence_flag_exits_1_on_an_unresolvable_citation(self):
        code, out = self.run_cli(self.manifest({"line": 1, "contains": "no-such-text"}))
        self.assertEqual(1, code, out)
        self.assertIn("UNRESOLVED", out)

    def test_check_evidence_flag_counts_problems_not_the_word_unresolved(self):
        data = manifest_of(row("UNRESOLVED-example", ["mod.psm1"], ["pwsh"], [{"kind": "ps-parse"}],
                               evidence=[{"file": "mod.psm1", "line": 8, "contains": "'only-here'"}]))
        self.assertEqual([], rfs.check_evidence(data, self.root))
        code, out = self.run_cli(data)
        self.assertEqual(0, code, out)
        self.assertIn("PASS: 1 citation(s) resolved", out)

    def run_cli_while_the_cited_file_changes(self, reads, *flags):
        """Run ``--check-evidence`` while ``mod.psm1`` returns ``reads[n]`` on its n-th read (the last one repeats)."""
        (self.root / "manifest.json").write_text(json.dumps(self.manifest({"line": 8, "contains": "'only-here'"})),
                                                 encoding="utf-8")
        real, seen = Path.read_text, []

        def read_text(path, *args, **kwargs):
            if path.name != "mod.psm1":
                return real(path, *args, **kwargs)
            seen.append(path)
            return reads[min(len(seen), len(reads)) - 1]

        buffer = io.StringIO()
        with mock.patch.object(Path, "read_text", read_text), contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", str(self.root), "--manifest", str(self.root / "manifest.json"),
                             "--check-evidence", *flags])
        return code, buffer.getvalue(), len(seen)

    def test_report_and_verdict_come_from_one_read_of_the_cited_file(self):
        gone = "# the cited text was edited away\n"
        for name, reads, resolves in (("resolves then vanishes", [CITED_MODULE, gone], True),
                                      ("vanishes then resolves", [gone, CITED_MODULE], False)):
            with self.subTest(name):
                code, out, nreads = self.run_cli_while_the_cited_file_changes(reads)
                self.assertEqual(resolves, "UNRESOLVED" not in out, out)
                self.assertEqual(0 if resolves else 1, code, out)
                self.assertIn("PASS: 1 citation(s) resolved" if resolves else "FAIL: 1 of 1 citation(s) unresolved", out)
                self.assertEqual(1, nreads, out)

    def test_json_evidence_and_verdict_agree_when_the_cited_file_changes_between_reads(self):
        gone = "# the cited text was edited away\n"
        for name, reads, resolves in (("resolves then vanishes", [CITED_MODULE, gone], True),
                                      ("vanishes then resolves", [gone, CITED_MODULE], False)):
            with self.subTest(name):
                code, out, nreads = self.run_cli_while_the_cited_file_changes(reads, "--json")
                result = json.loads(out)
                self.assertEqual(resolves, not any("UNRESOLVED" in line for line in result["evidence"]), out)
                self.assertEqual("PASS" if resolves else "FAIL", result["verdict"], out)
                self.assertEqual(0 if resolves else 1, code, out)
                self.assertEqual(1, nreads, out)

    def test_citations_to_one_file_resolve_against_one_read_of_it(self):
        gone = "# the cited text was edited away\n"
        data = self.manifest({"line": 8, "contains": "'only-here'"}, {"line": 12, "contains": "$tail"})
        real, seen = Path.read_text, []

        def read_text(path, *args, **kwargs):
            if path.name != "mod.psm1":
                return real(path, *args, **kwargs)
            seen.append(path)
            return (CITED_MODULE, gone)[min(len(seen), 2) - 1]

        with mock.patch.object(Path, "read_text", read_text):
            snapshot = rfs.citation_snapshot(data, self.root)
        self.assertEqual([8, 12], [resolved for _, _, resolved, _ in snapshot], snapshot)
        self.assertEqual([None, None], [problem for _, _, _, problem in snapshot], snapshot)
        self.assertEqual(1, len(seen), seen)

    def test_check_evidence_flag_passes_on_the_checked_in_manifest(self):
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", str(REPO_ROOT), "--check-evidence"])
        self.assertEqual(0, code, buffer.getvalue())
        self.assertNotIn("UNRESOLVED", buffer.getvalue())


class ValidateManifestTests(unittest.TestCase):
    def test_rejects_each_malformed_shape(self):
        good = row("a", ["x/*.ps1"], ["pwsh"], [{"kind": "ps-parse"}])
        cases = {
            "wrong schema": {"schema": "other", "rows": [good]},
            "no rows": {"schema": rfs.SCHEMA, "rows": []},
            "duplicate id": manifest_of(good, dict(good)),
            "bad runtime": manifest_of(row("a", ["x"], ["powershell-7"], [])),
            "a second spelling of python-3.9": manifest_of(row("a", ["x"], ["python-3.09"], [])),
            "a digit that is not ASCII": manifest_of(row("a", ["x"], ["python-3.1\u0662"], [])),
            "one digit that is not ASCII": manifest_of(row("a", ["x"], ["python-3.\u0669"], [])),
            "a runtime with a line end": manifest_of(row("a", ["x"], ["python-3.13\n"], [])),
            "declared without runtimes": manifest_of({**good, "runtimes": []}),
            "declared without evidence": manifest_of({k: v for k, v in good.items() if k != "evidence"}),
            "undeclared with runtimes": manifest_of({**good, "floor": "undeclared"}),
            "unknown suite kind": manifest_of(row("a", ["x"], ["pwsh"], [{"kind": "bash"}])),
            "pytest without path": manifest_of(row("a", ["x"], ["pwsh"], [{"kind": "pytest"}])),
            "ps suite without a ps runtime": manifest_of(row("a", ["x"], [THIS_PY], [{"kind": "ps-parse"}])),
            "min_versions on an undeclared runtime": manifest_of({**good, "min_versions": {"powershell-5.1": "5.1"}}),
        }
        for name, data in cases.items():
            with self.subTest(name):
                self.assertTrue(rfs.validate_manifest(data), name)
        self.assertEqual([], rfs.validate_manifest(manifest_of(good)))


class MatchRowsTests(unittest.TestCase):
    def test_declared_row_claims_the_path_before_an_undeclared_catch_all(self):
        data = manifest_of(
            row("catch-all", ["tools/*.ps1"], [], []),
            row("declared", ["tools/a.ps1"], ["pwsh"], [{"kind": "ps-parse"}]),
        )
        matched = {r["id"]: because for r, because in rfs.match_rows(data, ["tools/a.ps1", "tools/b.ps1"])}
        self.assertEqual({"declared": ["tools/a.ps1"], "catch-all": ["tools/b.ps1"]}, matched)

    def test_a_changed_suite_file_maps_back_to_its_row(self):
        data = manifest_of(row("r", ["tools/a.py"], [THIS_PY], [{"kind": "pytest", "path": "tools/test_a.py::Cls"}]))
        self.assertEqual(1, len(rfs.match_rows(data, ["tools/test_a.py"])))


class RunnerTests(unittest.TestCase):
    def test_unmapped_diff_is_none_mapped_exit_0(self):
        data = manifest_of(row("r", ["tools/a.ps1"], ["pwsh"], [{"kind": "ps-parse"}]))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE}, {"docs/readme.md": "hello\n"})
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertIn("none mapped", out)

    def test_missing_suite_file_fails_closed_exit_2(self):
        data = manifest_of(row("r", ["tools/a.py"], [THIS_PY], [{"kind": "pytest", "path": "tools/test_gone.py"}]))
        repo = FixtureRepo(self, data, {"tools/a.py": "x = 1\n"}, {"tools/a.py": "x = 2\n"})
        code, out = repo.run()
        self.assertEqual(2, code, out)
        self.assertIn("suite file that does not exist", out)

    def test_invalid_manifest_and_bad_base_are_exit_2(self):
        data = manifest_of(row("r", ["tools/a.ps1"], ["pwsh"], [{"kind": "ps-parse"}]))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE}, {"tools/a.ps1": PORTABLE + "# c\n"})
        (repo.root / "manifest.json").write_text("{not json", encoding="utf-8")
        self.assertEqual(2, repo.run()[0])
        (repo.root / "manifest.json").write_text(json.dumps(data), encoding="utf-8")
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", str(repo.root), "--base", "no-such-ref", "--manifest",
                             str(repo.root / "manifest.json")])
        self.assertEqual(2, code, buffer.getvalue())
        self.assertIn("UNKNOWN", buffer.getvalue())

    def test_the_py_launcher_is_the_last_route_to_an_exact_minor(self):
        probed = []
        with (mock.patch.object(rfs, "_probe", side_effect=lambda argv, *a: probed.append(argv[0])),
              mock.patch.object(rfs.shutil, "which", side_effect=lambda name: name),
              mock.patch.dict(os.environ, {"LOCALAPPDATA": ""})):
            self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])
        self.assertEqual(["python3.99", "py"], probed)

    def test_a_network_profile_is_never_read_for_a_runtime(self):
        for local in (r"\\server\profiles\u\AppData\Local", "Z:\\Profiles\\u\\AppData\\Local"):
            with (self.subTest(local), mock.patch.object(rfs, "_probe", return_value=None), mock.patch.object(rfs.shutil, "which", return_value=None),
                  mock.patch.object(rfs, "_is_fixed_drive", return_value=False, create=True),
                  mock.patch.object(rfs.Path, "is_file", side_effect=AssertionError("network read")),
                  mock.patch.object(rfs.os, "lstat", side_effect=AssertionError("network read")),
                  mock.patch.dict(os.environ, {"LOCALAPPDATA": local})):
                self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])

    def test_a_second_colon_makes_no_profile_path(self):
        for local in ("C:\\Z:\\Profiles\\alice", "C:\\Profiles\\a:b", "C:\\Profiles\\Z:"):
            with (self.subTest(local), mock.patch.object(rfs, "_probe", return_value=None), mock.patch.object(rfs.shutil, "which", return_value=None),
                  mock.patch.object(rfs, "_IS_NT", True), mock.patch.object(rfs, "_is_fixed_drive", return_value=True),
                  mock.patch.object(rfs.os, "lstat", side_effect=AssertionError("the walk left the checked drive")),
                  mock.patch.dict(os.environ, {"LOCALAPPDATA": local})):
                self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])

    def test_a_route_below_the_rows_floor_leaves_the_next_one(self):
        """python3.99 reports `first`, the launcher `last`; the row needs 3.99.9."""
        data = manifest_of(row("low", ["tools/a.ps1"], ["python-3.99"], [{"kind": "pytest", "path": "tools/test_a.py"}]),
                           row("high", ["tools/a.ps1"], ["python-3.99"], [{"kind": "pytest", "path": "tools/test_b.py"}],
                               min_versions={"python-3.99": "3.99.9"}))
        for first, last, want, asked in (("3.99.1", "3.99.10", ("RUN", "3.99.10"), 2), ("3.99.9", "3.99.10", ("RUN", "3.99.9"), 1),
                                         ("3.99.1", "3.99.8", ("SKIP_ABSENT", "have 3.99.8, need >=3.99.9"), 2),
                                         ("3.99.8", "3.99.1", ("SKIP_ABSENT", "have 3.99.8, need >=3.99.9"), 2),
                                         ("3.99.1", "", ("SKIP_ABSENT", "have 3.99.1, need >=3.99.9"), 2)):
            probed = []

            def probe(argv, *rest):
                probed.append(argv[0])
                version = first if argv[0] == "python3.99" else last
                return argv[-1] + version if version else None

            with (self.subTest(first=first, last=last), tempfile.TemporaryDirectory() as tmp,
                  mock.patch.object(rfs, "_probe", side_effect=probe), mock.patch.object(rfs.shutil, "which", side_effect=lambda name: name),
                  mock.patch.dict(os.environ, {"LOCALAPPDATA": ""})):
                (Path(tmp) / "tools").mkdir()
                for name in ("a.ps1", "test_a.py", "test_b.py"):
                    (Path(tmp) / "tools" / name).write_text("", encoding="utf-8")
                low, high = rfs.build_plan(rfs.match_rows(data, ["tools/a.ps1"]), Path(tmp))
                self.assertEqual(("RUN", first), (low["status"], low["version"]))  # a row without a floor keeps the first answer
                self.assertEqual(want, (high["status"], high.get("version") or high["note"]))
                self.assertEqual(asked, len(probed))  # both rows together: no route is asked twice

    def test_a_plan_asks_each_route_once_whatever_the_floors_and_their_order(self):
        floors = {"3.99.1": "RUN", "3.99.2": "RUN", "3.99.9": "SKIP_ABSENT", "": "RUN"}
        for order in itertools.permutations(floors):
            for names in ("python3.99 py", "py"):  # the launcher has 3.99.3; python3.99, when there is one, 3.99.0
                routes, probed = names.split(), []

                def probe(argv, *rest):
                    probed.append(argv[0])
                    return argv[-1] + ("3.99.3" if argv[0] == "py" else "3.99.0")

                data = manifest_of(*(row(f"r{floor}", ["tools/a.ps1"], ["python-3.99"], [{"kind": "pytest", "path": f"tools/test_{i}.py"}],
                                         min_versions={"python-3.99": floor} if floor else {}) for i, floor in enumerate(order)))
                with (self.subTest(order=order, routes=routes), tempfile.TemporaryDirectory() as tmp,
                      mock.patch.object(rfs, "_probe", side_effect=probe), mock.patch.dict(os.environ, {"LOCALAPPDATA": ""}),
                      mock.patch.object(rfs.shutil, "which", side_effect=lambda name: name if name in routes else None)):
                    (Path(tmp) / "tools").mkdir()
                    for i in range(len(order)):
                        (Path(tmp) / "tools" / f"test_{i}.py").write_text("", encoding="utf-8")
                    plan = rfs.build_plan(rfs.match_rows(data, ["tools/a.ps1"]), Path(tmp))
                    self.assertEqual([floors[floor] for floor in order], [task["status"] for task in plan])
                    self.assertEqual(routes, probed)

    def test_one_interpreter_under_several_routes_is_asked_once(self):
        """The running interpreter, the installed runtime and python3.<N> on PATH can be one file, in any spelling."""
        me, major, minor = sys.executable, *sys.version_info[:2]
        other = str(Path(tempfile.gettempdir()) / "another-python.exe")
        spelled = str(Path(me).parent / "." / ".." / Path(me).parent.name / Path(me).name)
        for core, named, want in ((me, me, 1), (spelled, None, 1), (me, other, 2), (other, me, 2), (None, spelled, 1), (other, other, 2)):
            probed = []

            def probe(argv, *rest):
                probed.append(argv)
                return argv[-1] + f"{major}.{minor}.1"

            with (self.subTest(core=core, named=named), mock.patch.object(rfs, "_probe", side_effect=probe),
                  mock.patch.object(rfs, "_installed_runtime", return_value=core),
                  mock.patch.object(rfs.shutil, "which", side_effect=lambda name: None if name == "py" else named)):
                answers = [first := rfs.detect_runtime(THIS_PY), *first["more"]]
                self.assertEqual((want, want), (len(answers), len(probed)))
        with tempfile.TemporaryDirectory() as tmp:  # two names of one file
            core, named, probed = Path(tmp, "core.exe"), Path(tmp, "named.exe"), []
            core.write_bytes(b"MZ")
            os.link(core, named)
            with (mock.patch.object(rfs, "_probe", side_effect=lambda argv, *a: probed.append(argv) or argv[-1] + "3.99.1"),
                  mock.patch.object(rfs, "_installed_runtime", return_value=str(core)),
                  mock.patch.object(rfs.shutil, "which", side_effect=lambda name: None if name == "py" else str(named))):
                self.assertEqual([], list(rfs.detect_runtime("python-3.99")["more"]))
            self.assertEqual([str(core)], [argv[0] for argv in probed])

    def test_the_version_is_read_whatever_the_output_encoding(self):
        for encoding in ("utf-16-le", "utf-16", "utf-32", "cp037"):
            with self.subTest(encoding), mock.patch.dict(os.environ, {"PYTHONIOENCODING": encoding}):
                self.assertEqual([sys.executable], rfs.detect_runtime(THIS_PY)["argv"])

    def test_output_that_does_not_decode_still_gives_the_version(self):
        code = "import sys; sys.stdout.buffer.write(b'\\x81\\n' + sys.argv[1].encode() + b'3.99.9\\n')"
        self.assertEqual("3.99.9", rfs._marked(rfs._probe([sys.executable, "-c", code, "MARK="]), "MARK="))

    def test_an_unreadable_profile_does_not_stop_the_other_routes(self):
        probed = []
        with (mock.patch.object(rfs, "_probe", side_effect=lambda argv, *a: probed.append(argv[0])),
              mock.patch.object(rfs.shutil, "which", side_effect=lambda name: name),
              mock.patch.object(rfs, "_is_fixed_drive", return_value=True, create=True),
              mock.patch.object(rfs.Path, "is_file", side_effect=PermissionError("denied")),
              mock.patch.object(rfs.os, "lstat", side_effect=PermissionError("denied")),
              mock.patch.dict(os.environ, {"LOCALAPPDATA": "C:\\Profiles\\u\\AppData\\Local"})):
            self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])
        self.assertEqual(["python3.99", "py"], probed)

    def test_the_running_interpreter_is_asked_before_the_profile_is_read(self):
        with (mock.patch.object(rfs, "_is_fixed_drive", side_effect=AssertionError("profile read"), create=True),
              mock.patch.object(rfs.Path, "is_file", side_effect=AssertionError("profile read")),
              mock.patch.dict(os.environ, {"LOCALAPPDATA": "C:\\Profiles\\u\\AppData\\Local"})):
            self.assertEqual([sys.executable], rfs.detect_runtime(THIS_PY)["argv"])

    @unittest.skipUnless(os.name == "nt", "needs Windows junctions")
    def test_a_linked_profile_is_never_probed_for_a_runtime(self):
        import _winapi
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            core = base / "real" / "Local" / "Python" / "pythoncore-3.99-64"
            core.mkdir(parents=True)
            (core / "python.exe").write_bytes(b"MZ")
            _winapi.CreateJunction(str(base / "real"), str(base / "profile"))
            for name, expected in (("real", [str(core / "python.exe")]), ("profile", [])):
                probed = []
                with (self.subTest(name), mock.patch.object(rfs, "_probe", side_effect=lambda argv, *a: probed.append(argv[0])),
                      mock.patch.object(rfs.shutil, "which", return_value=None),
                      mock.patch.dict(os.environ, {"LOCALAPPDATA": str(base / name / "Local")})):
                    self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])
                    self.assertEqual(expected, probed)

    def test_startup_output_is_not_taken_for_the_version(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "sitecustomize.py").write_text("print('3.99.9')\n", encoding="ascii")
            with (mock.patch.object(rfs.sys, "version_info", (3, 99, 0)), mock.patch.object(rfs.shutil, "which", return_value=None),
                  mock.patch.dict(os.environ, {"LOCALAPPDATA": "", "PYTHONPATH": tmp})):
                self.assertIsNone(rfs.detect_runtime("python-3.99")["argv"])

    def test_absent_runtime_prints_skip_absent_and_is_not_a_pass(self):
        data = manifest_of(row("r", ["tools/a.py"], ["python-3.99"], [{"kind": "pytest", "path": "tools/test_a.py"}]))
        repo = FixtureRepo(self, data, {"tools/a.py": "x = 1\n", "tools/test_a.py": "def test_a():\n    assert True\n"},
                           {"tools/a.py": "x = 2\n"})
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertIn("SKIP_ABSENT python-3.99", out)
        self.assertIn("0 task(s) ran and passed", out)
        self.assertNotIn("PASS    pytest", out)
        code, out = repo.run("--strict-absent")
        self.assertEqual(1, code, out)

    def test_runtime_older_than_min_version_is_skip_absent(self):
        data = manifest_of(row("r", ["tools/a.ps1"], ["pwsh"], [{"kind": "ps-parse"}], min_versions={"pwsh": "7.4"}))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE}, {"tools/a.ps1": PORTABLE + "# c\n"})
        old = lambda rid: {"id": rid, "argv": ["never-run"], "version": "7.2.0"}
        code, out = repo.run(detect=old)
        self.assertEqual(0, code, out)
        self.assertIn("SKIP_ABSENT pwsh", out)
        self.assertIn("need >=7.4", out)

    def test_slow_suite_is_skipped_unless_asked(self):
        data = manifest_of(row("r", ["tools/a.py"], [THIS_PY], [{"kind": "pytest", "path": "tools/test_a.py", "slow": True}]))
        repo = FixtureRepo(self, data, {"tools/a.py": "x = 1\n", "tools/test_a.py": "def test_a():\n    assert False\n"},
                           {"tools/a.py": "x = 2\n"})
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertIn("SKIP_SLOW", out)

    def test_undeclared_row_is_listed_and_its_pytest_suite_runs_once(self):
        data = manifest_of(row("u", ["tools/a.ps1"], [], [{"kind": "pytest", "path": "tools/test_a.py"}]))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE, "tools/test_a.py": "def test_a():\n    assert True\n"},
                           {"tools/a.ps1": PORTABLE + "# c\n"})
        code, out = repo.run("--list")
        self.assertEqual(0, code, out)
        self.assertIn("UNDECLARED_FLOOR u", out)
        self.assertIn("WOULD-RUN pytest tools/test_a.py [default]", out)

    @unittest.skipUnless(HAVE_PYTEST, "pytest not installed")
    def test_pytest_suite_red_and_green_on_the_declared_python(self):
        data = manifest_of(row("r", ["tools/a.py"], [THIS_PY], [{"kind": "pytest", "path": "tools/test_a.py::TestA"}]))
        suite = "class TestA:\n    def test_a(self):\n        from tools import a\n        assert a.X == {want}\n"
        files = {"tools/__init__.py": "", "tools/a.py": "X = 1\n", "tools/test_a.py": suite.format(want=1)}
        repo = FixtureRepo(self, data, files, {"tools/a.py": "X = 1\n# edit\n"})
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertIn("PASS", out)
        self.assertIn(f"[{THIS_PY}]", out)
        (repo.root / "tools/a.py").write_text("X = 2\n", encoding="utf-8")
        repo._commit("break")
        code, out = repo.run()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL", out)

    @unittest.skipUnless(HAVE_PYTEST, "pytest not installed")
    def test_run_leaves_the_worktree_untouched(self):
        data = manifest_of(row("r", ["tools/a.py"], [THIS_PY], [{"kind": "pytest", "path": "tools/test_a.py"}]))
        files = {"tools/__init__.py": "", "tools/a.py": "X = 1\n", "tools/test_a.py": "def test_a():\n    assert True\n"}
        repo = FixtureRepo(self, data, files, {"tools/a.py": "X = 2\n"})
        before = repo.porcelain()
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertEqual(before, repo.porcelain())

    @unittest.skipUnless(HAVE_5_1 and HAVE_PWSH, "needs both powershell.exe 5.1 and pwsh 7")
    def test_script_suite_passes_on_pwsh7_fails_on_5_1_red_then_green(self):
        data = manifest_of(row("r", ["tools/a.ps1"], ["powershell-5.1", "pwsh"], [{"kind": "ps-script", "path": "tools/t.ps1"}]))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE, "tools/t.ps1": SEVEN_ONLY}, {"tools/a.ps1": PORTABLE + "# c\n"})
        code, out = repo.run()
        self.assertEqual(1, code, out)
        self.assertRegex(out, r"FAIL\s+ps-script tools/t\.ps1 \[powershell-5\.1\]")
        self.assertRegex(out, r"PASS\s+ps-script tools/t\.ps1 \[pwsh\]")
        (repo.root / "tools/t.ps1").write_text(PORTABLE, encoding="utf-8")
        repo._commit("fix")
        code, out = repo.run()
        self.assertEqual(0, code, out)
        self.assertRegex(out, r"PASS\s+ps-script tools/t\.ps1 \[powershell-5\.1\]")
        self.assertRegex(out, r"PASS\s+ps-script tools/t\.ps1 \[pwsh\]")

    @unittest.skipUnless(HAVE_5_1 and HAVE_PWSH, "needs both powershell.exe 5.1 and pwsh 7")
    def test_parse_suite_catches_a_7_only_operator_in_the_changed_tool(self):
        data = manifest_of(row("r", ["tools/a.ps1"], ["powershell-5.1", "pwsh"], [{"kind": "ps-parse"}]))
        repo = FixtureRepo(self, data, {"tools/a.ps1": PORTABLE}, {"tools/a.ps1": SEVEN_ONLY})
        code, out = repo.run()
        self.assertEqual(1, code, out)
        self.assertRegex(out, r"FAIL\s+ps-parse \(parse\) \[powershell-5\.1\]")
        self.assertIn("PARSE-ERR", out)
        self.assertRegex(out, r"PASS\s+ps-parse \(parse\) \[pwsh\]")
        (repo.root / "tools/a.ps1").write_text(PORTABLE + "# fixed\n", encoding="utf-8")
        repo._commit("fix")
        code, out = repo.run()
        self.assertEqual(0, code, out)

    @unittest.skipUnless(HAVE_5_1 and HAVE_PWSH, "needs both powershell.exe 5.1 and pwsh 7")
    def test_parse_suite_handles_a_quote_and_space_in_the_path(self):
        name = "tools/it's a tool.ps1"
        data = manifest_of(row("r", ["tools/*.ps1"], ["powershell-5.1", "pwsh"], [{"kind": "ps-parse"}]))
        repo = FixtureRepo(self, data, {name: PORTABLE}, {name: PORTABLE + "# c\n"})
        code, out = repo.run()
        self.assertEqual(0, code, out)


class ChangedFilesPathTests(unittest.TestCase):
    """DG-GIT-PATHLIST: git quotes/escapes a special path in --name-only output unless -z is used, and the text
    decode of a non-ASCII name is locale-dependent; the runner must hand back the REAL path so a row can match it."""

    def test_non_ascii_and_spaced_paths_come_back_real_and_map_to_their_row(self):
        committed = "tools/coordination/café tool.ps1"
        uncommitted = "tools/coordination/naïve tool.ps1"
        names = [committed, uncommitted]
        if sys.platform != "win32":
            quoted = 'tools/coordination/say "hi" \\ tool.ps1'
            names.append(quoted)
        data = manifest_of(row("coord", ["tools/coordination/*.ps1"], [], []))
        repo = FixtureRepo(self, data, {uncommitted: PORTABLE}, {name: PORTABLE for name in names if name != uncommitted})
        (repo.root / uncommitted).write_text(PORTABLE + "# edit\n", encoding="utf-8", newline="\n")
        merge_base, changed = rfs.changed_files(repo.root, "base")
        self.assertRegex(merge_base, r"^[0-9a-f]{40}$")
        self.assertEqual(sorted(names), changed)
        matched = rfs.match_rows(data, changed)
        self.assertEqual([("coord", sorted(names))], [(r["id"], because) for r, because in matched])
        plan = rfs.build_plan(matched, repo.root)
        self.assertEqual([sorted(names)], [t["files"] for t in plan if t["kind"] == "row-note"])

    def test_a_backslash_in_a_git_reported_path_is_kept_on_every_os(self):
        """git writes ``/`` as the separator in -z output on every OS, so a ``\\`` in a reported name is a legal
        POSIX filename character; rewriting it names a different, nonexistent file. Reached without creating
        such a file, so the Windows leg covers the defect the ubuntu leg found."""
        real = 'tools/coordination/say "hi" \\ tool.ps1'
        sha = "a" * 40

        def fake_git(worktree, *args, nul=False):
            if args[0] == "merge-base":
                return [sha]
            if args[0] == "diff":
                return [real] if f"{sha}..HEAD" in args else []
            return ["fake-git-dir"]

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(rfs, "_git", fake_git):
            merge_base, changed = rfs.changed_files(Path(tmp), "base")
        self.assertEqual(sha, merge_base)
        self.assertEqual([real], changed)

    def test_nul_records_split_without_touching_a_backslash(self):
        raw = 'tools/a\\b.ps1\0tools/café tool.ps1\0'.encode("utf-8")
        self.assertEqual(['tools/a\\b.ps1', 'tools/café tool.ps1'], rfs._records(raw, nul=True))
        self.assertEqual(['one', 'two'], rfs._records(b"one\ntwo\n", nul=False))


class FakeProc:
    """Stands in for a Popen child: ``communicate`` pops scripted results (an exception is raised, not returned)."""

    def __init__(self, pid=4242, results=(("ok", None),), returncode=0):
        self.pid, self.returncode, self.results, self.killed = pid, returncode, list(results), 0

    def communicate(self, timeout=None):
        result = self.results.pop(0)
        if isinstance(result, BaseException):
            raise result
        return result

    def kill(self):
        self.killed += 1


class RelativeWorktreeTests(unittest.TestCase):
    """CoS B1 (head e5dd4b47): a relative --worktree was kept as given, prefixed onto the PowerShell file
    arguments, AND set as the child cwd, so ``lane/tools/a.ps1`` was looked up under ``lane/lane/tools/a.ps1``."""

    @staticmethod
    def _detect(rid):
        return {"id": rid, "argv": [rid + "-exe"], "version": "9.9.9"}

    @staticmethod
    def _parse_files(argv):
        snippet = base64.b64decode(argv[argv.index("-EncodedCommand") + 1]).decode("utf-16-le")
        listed = re.search(r"foreach \(\$f in @\((.*?)\)\) \{", snippet).group(1)
        return [name.replace("''", "'") for name in re.findall(r"'((?:[^']|'')*)'", listed)]

    def _drive_from_parent(self, suites, runtimes):
        data = manifest_of(row("r", ["tools/a.ps1"], runtimes, suites))
        base = {"tools/a.ps1": PORTABLE, "tools/t.ps1": PORTABLE, "tools/test_a.py": "def test_a():\n    pass\n"}
        repo = FixtureRepo(self, data, base, {"tools/a.ps1": PORTABLE + "# c\n"})
        calls = []

        def fake_spawn(argv, **kwargs):
            calls.append((list(argv), kwargs.get("cwd")))
            return FakeProc()

        before = os.getcwd()
        self.addCleanup(os.chdir, before)
        os.chdir(str(repo.root.parent))
        buffer = io.StringIO()
        with mock.patch.object(rfs, "_spawn", fake_spawn), contextlib.redirect_stdout(buffer):
            code = rfs.main(["--worktree", repo.root.name, "--base", "base", "--manifest",
                             str(repo.root / "manifest.json"), "--timeout", "120"], detect=self._detect)
        self.assertEqual(0, code, buffer.getvalue())
        return repo, calls

    def _assert_resolves(self, repo, cwd, name):
        resolved = Path(os.path.abspath(cwd)) / name
        self.assertTrue(resolved.is_file(), f"{name!r} resolved against child cwd {cwd!r} names {resolved}, not a file")
        self.assertEqual(repo.root.resolve(), Path(os.path.abspath(cwd)).resolve())

    def test_relative_worktree_ps_script_file_argument_names_an_existing_file(self):
        repo, calls = self._drive_from_parent([{"kind": "ps-script", "path": "tools/t.ps1"}], ["pwsh"])
        self.assertEqual(1, len(calls), calls)
        argv, cwd = calls[0]
        self._assert_resolves(repo, cwd, argv[argv.index("-File") + 1])

    def test_relative_worktree_ps_parse_file_arguments_name_existing_files(self):
        repo, calls = self._drive_from_parent([{"kind": "ps-parse"}], ["pwsh"])
        self.assertEqual(1, len(calls), calls)
        argv, cwd = calls[0]
        files = self._parse_files(argv)
        self.assertEqual(1, len(files), files)
        for name in files:
            self._assert_resolves(repo, cwd, name)

    def test_relative_worktree_pytest_path_stays_the_relative_suite_path(self):
        repo, calls = self._drive_from_parent([{"kind": "pytest", "path": "tools/test_a.py"}], [THIS_PY])
        self.assertEqual(1, len(calls), calls)
        argv, cwd = calls[0]
        self.assertIn("tools/test_a.py", argv)
        self._assert_resolves(repo, cwd, "tools/test_a.py")


class TimeoutKillTests(unittest.TestCase):
    """RUNTIME-FLOOR-TASKKILL-TIMEOUT-1: a hung taskkill.exe must not hang the runner, and a POSIX timeout must
    reach grandchildren, so the child starts in its own session and the whole group is killed."""

    TASK = {"kind": "pytest", "suite": "tools/test_a.py", "runtime": None, "row": "r", "argv_prefix": ["py"]}
    EXPIRED = subprocess.TimeoutExpired("suite", 1)

    def _run(self, proc, nt):
        spawned = []

        def fake_spawn(argv, **kwargs):
            spawned.append(kwargs)
            return proc

        with mock.patch.object(rfs, "_spawn", fake_spawn), mock.patch.object(rfs, "_IS_NT", nt):
            return rfs.run_task(self.TASK, Path(tempfile.gettempdir()), 1), spawned[0]

    def test_a_hung_taskkill_is_bounded_and_falls_back_to_killing_the_child(self):
        proc = FakeProc(results=[self.EXPIRED, ("late", None)])
        calls = []

        def hung_taskkill(argv, **kwargs):
            calls.append((argv, kwargs))
            raise subprocess.TimeoutExpired(argv, kwargs.get("timeout"))

        with mock.patch.object(rfs.subprocess, "run", hung_taskkill):
            result, spawn_kwargs = self._run(proc, nt=True)
        self.assertEqual("TIMEOUT", result["status"])
        self.assertEqual(1, len(calls), calls)
        self.assertEqual("taskkill.exe", calls[0][0][0])
        self.assertIsNotNone(calls[0][1].get("timeout"), "taskkill.exe must be run with a timeout")
        self.assertEqual(1, proc.killed)
        self.assertNotIn("start_new_session", spawn_kwargs)

    def test_posix_timeout_kills_the_whole_process_group_of_a_child_in_its_own_session(self):
        proc = FakeProc(pid=777, results=[self.EXPIRED, ("late", None)])
        killpg = mock.Mock()
        with mock.patch.object(rfs.os, "killpg", killpg, create=True):
            result, spawn_kwargs = self._run(proc, nt=False)
        self.assertEqual("TIMEOUT", result["status"])
        self.assertIs(True, spawn_kwargs.get("start_new_session"))
        killpg.assert_called_once_with(777, rfs._KILL_SIGNAL)

    def test_posix_group_kill_falls_back_to_the_child_when_the_group_is_gone(self):
        proc = FakeProc(pid=778, results=[self.EXPIRED, ("late", None)])
        with mock.patch.object(rfs.os, "killpg", mock.Mock(side_effect=ProcessLookupError), create=True):
            result, _ = self._run(proc, nt=False)
        self.assertEqual("TIMEOUT", result["status"])
        self.assertEqual(1, proc.killed)


if __name__ == "__main__":
    unittest.main()
