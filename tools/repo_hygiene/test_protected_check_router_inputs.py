"""CI-TESTS-WALL-TIME-1: the tooling-only N/A route is sound only while no product input reads those trees.

`protected_check_router.TOOLING_ONLY_PREFIXES` lets a pull request that touches nothing but those trees
record an explicit N/A for `Windows Product Oracles` and `Windows GUI Pilot` (merge_group still runs
them for real). That is safe only while nothing the product jobs build or run can see a file there:

* no tracked C, C++, CUDA or qmake file names one of those trees outside a comment (a string literal,
  an `#include`, a qmake SOURCES / HEADERS / INCLUDEPATH line), and
* no step of the product-oracle or GUI-pilot jobs, and no script those steps run (followed
  transitively), names one outside a comment.

Every hit in the tree when this test was written was a comment that points a reader at a hygiene
test. A test of the product that reads a tooling file at run time must move that path off
TOOLING_ONLY_PREFIXES in the same change.
"""

from __future__ import annotations

import posixpath
import re
import subprocess
import unittest
from pathlib import Path

from .protected_check_router import (
    NON_PRODUCT_PREFIXES,
    ROUTER_CONTROL_PATHS,
    TOOLING_ONLY_PREFIXES,
    classify_paths,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "tests.yml"
PRODUCT_JOBS = ("windows-product-oracles-part", "windows-gui-pilot")

C_LIKE = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".cu", ".cuh", ".glsl", ".frag", ".vert", ".qml"}
QMAKE = {".pro", ".pri", ".prf"}
SCRIPT_REF = re.compile(r"(?<![A-Za-z0-9_])(?:tools|tests)[\\/][A-Za-z0-9_.\\/-]+?\.(?:ps1|psm1|py)\b")
SCRIPT_EXT = (".ps1", ".psm1", ".py")
# A script also reaches files through paths relative to itself: `. (Join-Path $PSScriptRoot 'x.ps1')`,
# `"$PSScriptRoot\..\x"`, `Path(__file__).parent / "x.py"`. Every quoted literal and every $PSScriptRoot
# join is resolved against the script's own directory (adversary r1b A2).
QUOTED = re.compile(r"""(['"])([^'"\r\n$`]+)\1""")
JOIN_ROOT = re.compile(r"""Join-Path\s+(?:-Path\s+)?\$PSScriptRoot((?:\s+(?:-ChildPath\s+|-AdditionalChildPath\s+)?['"][^'"\r\n]+['"])+)""")
ROOT_SUFFIX = re.compile(r"""\$(?:PSScriptRoot|\{PSScriptRoot\})((?:[\\/][^'"\s)`;,]+)+)""")
# A bare directory name of a tooling-only tree as its own literal (`parents[2] / "tools" / "coordination"`,
# `Join-Path $root 'repo_hygiene'`): too indirect to resolve, so it is reported rather than guessed at.
TOOLING_LEAVES = {prefix.strip("/").split("/")[-1] for prefix in TOOLING_ONLY_PREFIXES}


def _prefix_pattern(prefixes: tuple[str, ...]) -> re.Pattern[str]:
    """A prefix in any spelling a source could use: `/`, `\\`, `\\\\` or a Python module dot."""
    alternatives = []
    for prefix in prefixes:
        parts = [re.escape(part) for part in prefix.strip("/").split("/")]
        alternatives.append(r"(?<![A-Za-z0-9_])" + r"(?:[\\/.]|\\\\)+".join(parts) + r"(?![A-Za-z0-9_])")
    return re.compile("|".join(alternatives))


TOOLING = _prefix_pattern(TOOLING_ONLY_PREFIXES)


def strip_c_comments(text: str) -> str:
    """The text with every // and /* */ comment blanked; string and char literals are kept whole."""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            end = text.find("\n", i)
            i = n if end == -1 else end
            continue
        if ch == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            out.append(" ")
            continue
        raw = re.match(r'R"([^()\\\s]{0,16})\(', text[i:i + 20]) if ch == "R" else None
        if raw and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            close = ")" + raw.group(1) + '"'
            end = text.find(close, i + raw.end())
            stop = n if end == -1 else end + len(close)
            out.append(text[i:stop])
            i = stop
            continue
        if ch in "\"'":
            j = i + 1
            while j < n and text[j] != ch and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def strip_hash_comments(text: str) -> str:
    """qmake, YAML and PowerShell line comments (and PowerShell <# #> blocks) blanked."""
    text = re.sub(r"<#.*?#>", " ", text, flags=re.DOTALL)
    return "\n".join("" if line.lstrip().startswith("#") else line for line in text.splitlines())


def relative_references(script: str, text: str) -> tuple[set[str], set[str]]:
    """(repo paths `script` names relative to its own directory, bare tooling-tree names it quotes)."""
    here = posixpath.dirname(script)
    literals: list[str] = []
    for match in JOIN_ROOT.finditer(text):
        literals.append("/".join(part for _, part in QUOTED.findall(match.group(1))))
    literals += [match.group(1).lstrip("/\\") for match in ROOT_SUFFIX.finditer(text)]
    bare = set()
    for _, literal in QUOTED.findall(text):
        if literal.strip("/\\") in TOOLING_LEAVES:
            bare.add(literal)
        if "/" in literal or "\\" in literal or literal.lower().endswith(SCRIPT_EXT):
            literals.append(literal)
    paths = set()
    for literal in literals:
        rel = literal.replace("\\", "/").strip()
        if not rel or rel.startswith("/") or re.match(r"[A-Za-z]:", rel):
            continue
        resolved = posixpath.normpath(posixpath.join(here, rel))
        if resolved != "." and not resolved.startswith(".."):
            paths.add(resolved)
    return paths, bare


def tooling_references(text: str) -> list[str]:
    return sorted({match.group(0) for match in TOOLING.finditer(text)})


def _tracked_files() -> list[str]:
    out = subprocess.run(
        ["git", "ls-files", "-z"], cwd=REPO_ROOT, capture_output=True, check=True
    ).stdout.decode("utf-8")
    return [path for path in out.split("\0") if path]


def _job(text: str, job_id: str) -> str:
    jobs = text[text.index("\njobs:"):]
    start = re.search(rf"(?m)^  {re.escape(job_id)}:\r?$", jobs)
    assert start is not None, job_id
    following = re.search(r"(?m)^  [a-z0-9-]+:\r?$", jobs[start.end():])
    return jobs[start.start(): start.end() + following.start() if following else len(jobs)]


def product_job_problems(workflow_text: str, read=lambda rel: (REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace")) -> list[str]:
    """Tooling references in the product jobs' steps and in every script they run, transitively."""
    problems: list[str] = []
    pending: list[tuple[str, str]] = []
    for job_id in PRODUCT_JOBS:
        body = strip_hash_comments(_job(workflow_text, job_id))
        for ref in tooling_references(body):
            problems.append(f"job {job_id} names {ref}")
        pending += [(job_id, ref.replace("\\", "/")) for ref in SCRIPT_REF.findall(body)]
    seen: set[str] = set()
    while pending:
        source, script = pending.pop()
        if script in seen:
            continue
        seen.add(script)
        if TOOLING.search(script):
            problems.append(f"{source} runs {script}, which is under a tooling-only prefix")
            continue
        try:
            text = strip_hash_comments(read(script))
        except FileNotFoundError:
            problems.append(f"{source} runs {script}, which is not in the tree")
            continue
        for ref in tooling_references(text):
            problems.append(f"{script} (run by {source}) names {ref}")
        pending += [(script, ref.replace("\\", "/")) for ref in SCRIPT_REF.findall(text)]
        relative, bare = relative_references(script, text)
        for name in sorted(bare):
            problems.append(f"{script} (run by {source}) quotes the tooling-only tree name {name!r}")
        for path in sorted(relative):
            if TOOLING.match(path):
                problems.append(f"{script} (run by {source}) reaches {path}, which is under a tooling-only prefix")
            elif path.lower().endswith(SCRIPT_EXT) and (REPO_ROOT / path).is_file():
                pending.append((script, path))
    return problems


class ToolingOnlyRouteInputTests(unittest.TestCase):
    def test_no_compiled_or_qmake_source_names_a_tooling_only_tree(self) -> None:
        problems = []
        scanned = 0
        for rel in _tracked_files():
            if rel.startswith(TOOLING_ONLY_PREFIXES + NON_PRODUCT_PREFIXES):
                continue
            suffix = Path(rel).suffix.lower()
            if suffix not in C_LIKE | QMAKE:
                continue
            scanned += 1
            text = (REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace")
            code = strip_c_comments(text) if suffix in C_LIKE else strip_hash_comments(text)
            for ref in tooling_references(code):
                problems.append(f"{rel} names {ref}")
        self.assertGreater(scanned, 500, "the scan found almost no product sources; the file filter is broken")
        self.assertEqual(problems, [], "a product input reads a tooling-only tree; take that tree off TOOLING_ONLY_PREFIXES")

    def test_no_product_or_gui_job_step_or_script_names_a_tooling_only_tree(self) -> None:
        self.assertEqual(product_job_problems(WORKFLOW.read_text(encoding="utf-8")), [])

    def test_the_product_jobs_run_the_scripts_this_scan_follows(self) -> None:
        # If the jobs stopped naming scripts in a way SCRIPT_REF sees, the transitive scan would go blind.
        body = "".join(strip_hash_comments(_job(WORKFLOW.read_text(encoding="utf-8"), job)) for job in PRODUCT_JOBS)
        found = {ref.replace("\\", "/") for ref in SCRIPT_REF.findall(body)}
        for script in (
            "tools/testing/check-expected-failures.ps1",
            "tools/profiling/test-gui-smoke-screenshot-provenance.ps1",
            "tools/profiling/test-gui-smoke-color-artifact-scan.ps1",
        ):
            self.assertIn(script, found)


class ScannerFalsifierTests(unittest.TestCase):
    def test_a_string_literal_or_include_is_caught_and_a_comment_is_not(self) -> None:
        caught = (
            'auto p = QStringLiteral("tools/coordination/x.json");',
            'const char *p = "tools\\\\repo_hygiene\\\\x.py";',
            '#include "../../tools/hooks/x.h"',
            'auto r = R"(doctrine-outbox/a.md)";',
        )
        for line in caught:
            with self.subTest(line=line):
                self.assertTrue(tooling_references(strip_c_comments(line)))
        clean = (
            "// tools/repo_hygiene/test_x.py pins this",
            "/* tools/coordination/ is pinned */ int x;",
            'auto p = "tools/gpu/backend/igpu_recon_cuda.cu"; // tools/coordination',
            'auto s = "a // tools/coordination";',
        )
        self.assertEqual(tooling_references(strip_c_comments(clean[0])), [])
        self.assertEqual(tooling_references(strip_c_comments(clean[1])), [])
        self.assertEqual(tooling_references(strip_c_comments(clean[2])), [])
        # `//` inside a string literal is text, not a comment, so the literal is still caught.
        self.assertTrue(tooling_references(strip_c_comments(clean[3])))

    def test_qmake_and_job_text_comments_are_skipped_and_code_is_not(self) -> None:
        self.assertEqual(tooling_references(strip_hash_comments("# tools.repo_hygiene.extract\nSOURCES += a.cpp")), [])
        self.assertTrue(tooling_references(strip_hash_comments("INCLUDEPATH += ../../tools/workstation")))
        self.assertTrue(tooling_references(strip_hash_comments("  run: python -m tools.repo_hygiene.x")))

    def test_a_job_or_script_that_reads_a_tooling_tree_is_reported(self) -> None:
        text = WORKFLOW.read_text(encoding="utf-8")
        job = _job(text, "windows-gui-pilot")
        injected = text.replace(job, job + "      - name: x\n        run: python tools\\coordination\\y.py\n", 1)
        self.assertTrue(product_job_problems(injected))
        real = lambda rel: (REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace")
        poisoned = lambda rel: real(rel) + ("\n. tools\\hooks\\z.ps1\n" if rel.endswith("check-expected-failures.ps1") else "")
        self.assertTrue(any("check-expected-failures.ps1" in p for p in product_job_problems(text, poisoned)))

    def test_a_script_reached_through_its_own_directory_is_followed(self) -> None:
        # adversary r1b A2: the provenance test dot-sources this file as `. (Join-Path $PSScriptRoot '...')`,
        # with no tools/ prefix in sight. A tooling read added there must still be reported.
        text = WORKFLOW.read_text(encoding="utf-8")
        real = lambda rel: (REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace")
        target = "tools/profiling/gui-smoke-screenshot-provenance.ps1"
        for line in ("Get-Content -LiteralPath tools/coordination/codex-pin.json",
                     "Get-Content (Join-Path $PSScriptRoot '..' 'coordination' 'codex-pin.json')",
                     'Get-Content "$PSScriptRoot\\..\\hooks\\x.json"',
                     "Get-Content (Join-Path $root 'repo_hygiene')"):
            with self.subTest(line=line):
                poisoned = lambda rel, line=line: real(rel) + ("\n" + line + "\n" if rel == target else "")
                self.assertTrue(any(target in p for p in product_job_problems(text, poisoned)), line)

    def test_relative_references_resolve_against_the_script_directory(self) -> None:
        paths, bare = relative_references("tools/profiling/a.ps1", ". (Join-Path $PSScriptRoot 'b.ps1')\n$x = \"$PSScriptRoot\\..\\testing\\c.ps1\"\n")
        self.assertEqual(paths, {"tools/profiling/b.ps1", "tools/testing/c.ps1"})
        self.assertEqual(bare, set())


class ToolingOnlyRouteTests(unittest.TestCase):
    def test_a_tooling_only_diff_is_explicit_na(self) -> None:
        route = classify_paths(["tools/coordination/a.py", "tests/coordination/test_a.py", "tools/repo_hygiene/test_b.py"])
        self.assertEqual((route.product, route.gui, route.reason), (False, False, "EXPLICIT_NA_TOOLING_ONLY"))
        mixed = classify_paths(["tools/hooks/x.py", "tools/provider_control/y.py"])
        self.assertEqual(mixed.reason, "EXPLICIT_NA_TOOLING_ONLY")

    def test_any_product_docs_or_control_path_runs_the_real_jobs(self) -> None:
        for extra in ("src/mlv/video_mlv.c", "platform/qt/MainWindow.cpp", "tests/pipeline/test_x.cpp",
                      "tools/testing/pipeline_test_weights.json", "tools/gpu/backend/igpu_recon_cuda.cu",
                      "docs/roadmap.md", "AGENTS.md", *sorted(ROUTER_CONTROL_PATHS)):
            with self.subTest(extra=extra):
                route = classify_paths(["tools/coordination/a.py", extra])
                self.assertTrue(route.product and route.gui)

    def test_a_prefix_is_matched_on_a_whole_directory_name(self) -> None:
        for near in ("tools/coordination_extra/a.py", "tools/hooks2/a.py", "tests/coordination.py"):
            with self.subTest(near=near):
                self.assertTrue(classify_paths([near]).product)

    def test_the_route_consumers_accept_the_tooling_reason(self) -> None:
        text = WORKFLOW.read_text(encoding="utf-8")
        for job_id in PRODUCT_JOBS:
            self.assertIn("'EXPLICIT_NA_TOOLING_ONLY'", _job(text, job_id))


if __name__ == "__main__":
    unittest.main()
