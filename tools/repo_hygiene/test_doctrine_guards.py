"""Doctrine guards: adopted fleet traps turned into checks that hosted CI runs.

Prose traps on the doctrine bus did not stop recurrence (bus RECEIPT 79f616c: 0 of
20 traps became guards; this board re-diagnosed an acked PowerShell 5.1 leak for
about 3 h on 2026-10-06). Each trap this board adopts and can check mechanically
gets one REGISTRY entry below: its id, the bus commit of the trap card it enforces,
a one-line trap statement and the check. Every guard has a RED fixture (input the
check must FAIL), a GREEN fixture (input it must PASS) and a live-tree assertion.
Template: agent-bridge DOCTRINE-GUARDS-1N (bus receipt 3da63d1) and airmypc G1-G3
(bus receipt e0ed577).

To adopt a trap, add a guard here, or write "Guard: none yet" with the reason in
the fold record (agents/doctrine-consumer.md).

Collected by the Repo Hygiene Python jobs through
``unittest discover -s tools/repo_hygiene -p "test_*.py" -t .``
(tools/repo_hygiene/ci_unittest_shard.py); no workflow step names this file.

NON-PROMISES:
- The PowerShell guards judge the PowerShell AST only (Parser.ParseFile); there is
  no regex over script text, so a trap pattern inside a comment or string is not
  flagged, and a file that does not parse fails the check as could-not-check.
- Only files git tracks are checked; untracked and user-scope files are not
  (user-scope hooks must be proven to fire by a receipt).
- Only the traps in REGISTRY are guarded.
- DG-GIT-PATHLIST reads Python by AST (the string constants of one list, tuple or call must
  carry -z or core.quotepath=false) and PowerShell by one source line with its comment tokens
  blanked first (the PowerShell tokenizer decides what a comment is: a -z or core.quotepath=false
  that sits only in a `#` or `<# #>` comment does not count, and a `#` inside a string is not a
  comment, including one inside the `$( )` of an expandable string or here-string at any depth; the
  remaining text is still split into words by a regex, so a path-list command that
  is not spelled on one source line, and a command assembled from variables or one joined string,
  are not seen). A script that does not parse cannot be tokenized and fails as could-not-check. Test files are not scanned. A call that
  needs no path text (exit code, emptiness, a count) is listed in GIT_PATHLIST_ALLOW with its
  reason; git_paths() and git_paths_committed() in tools/coordination/doctrine_outbox.py add -z themselves. Every ls-tree
  form (long form `ls-tree -r` included; only --object-only is exempt) and `status --short|-s|-sb`
  count, as well as --name-only, --name-status and --porcelain.
  Under tools/repo_hygiene/ and for the Python files directly under tools/ (CHECK-DOC-SIZE-UTF8-1;
  tools/*/** other than repo_hygiene is not) the same guard also flags a Python subprocess call that lists git paths with
  text=True (or universal_newlines=True) and no encoding=, even with -z: the locale codec mangles a
  UTF-8 path (DURATION-SCAN-UTF8-PATHS-1). Calls that build the argument list elsewhere are not seen.
- DG-PS-NULL-COMPARE flags only a literal ``$null`` on the RIGHT of
  -eq/-ne/-ceq/-cne/-ieq/-ine, seen through parentheses and a one-statement ``$( )``
  (``$x -eq $(${null})``); a null reached through a variable, a call or a longer ``$( )`` is not seen.
  The ``-eq $false`` tri-state form on a possibly-null
  value (tools/profiling/compare-machine-perf.ps1, run-release-cuda-playback-ab.ps1)
  cannot be decided statically and is out of scope; review it by hand.
- PS-ONE-TRAP counts catch-all TrapStatementAst nodes per enclosing block (the script's
  begin/process/end, or an if/foreach/try body) and flags EVERY block holding more than
  one. A catch-all is an untyped trap or one typed [System.Exception] or
  [System.Management.Automation.RuntimeException]. A type name is resolved as written, under
  the implicit System. and under every `using namespace` of the script (so [Exception],
  [Management.Automation.RuntimeException], and [RuntimeException] beside
  `using namespace System.Management.Automation` are catch-alls); it counts when ANY of those
  candidates is a catch-all, so an ambiguous name is over-flagged, never under-flagged.
  No type is loaded and no alias beyond `using namespace` is followed; a name that no
  namespace in the script completes to a catch-all (pwsh itself refuses it: Unable to find
  type) is not counted. A trap
  of any other type and a trap in another block are other scopes and are not counted, so two
  traps of the same specific type (trap [IOException] twice) are not flagged; traps inside a
  function or script block are not searched.
- DG-HOOK-WALK-BOUND does not try to prove what a walk's root is. EVERY recursive directory walk in a
  tracked hook script (every file under tools/hooks/ plus tools/session-checkpoint.py) fails unless
  HOOK_WALK_ALLOW names its enclosing function: a hook's root can be reached through a variable, an
  argument or an environment value, so "judge only a walk over fleet-runs or .claude-state" cannot be
  decided statically. Python is read by AST: `.rglob(`, `os.walk(` (or a bare `walk(`), a
  zero-argument `.walk()` (pathlib), and `glob(`/`iglob(` with `recursive=True` or a `**` anywhere
  in a string argument. PowerShell is read as source with its comment tokens blanked (the tokenizer
  decides what a comment is): `-Recurse` and its prefix abbreviations (`-Rec`, `-r`); the same text
  inside a string or here-string IS flagged (over-flagged on purpose, fail closed). NOT seen: a
  hand-written recursion (os.scandir in a loop, a recursive function), a `grep -r`/`find`/`git
  ls-files` subprocess, a shell hook (.sh, .cmd), and a hook script that lives outside tools/hooks/
  (user-scope hooks are never tracked; prove those by a receipt).
- DG-RED-MUTATION-VERDICT checks the CHECKER, not any mutation run: the tracked corpus
  tools/repo_hygiene/red_mutation_verdict_corpus.json pins what red_mutation_verdict.classify() and
  probe_classify() must answer for every tracked case (the PR #705 probes among them, at the readings measured in
  powershell.exe 5.1), and the guard fails when one answer drifts, when a case is answered with a reason CODE other than
  the `code` it records (the checker's own name for the PRIMARY reason, red_mutation_verdict.REASON_CODES; compared as a
  code, never as text, because a reason's text quotes its input: r11; a REFUSED case with no known `code`, or one still
  holding the retired text `reason`, is a malformed corpus), or when the
  corpus holds no PASS or no REFUSED case of a kind. Saved mutation output lives in
  untracked .claude-state run dirs, so there is no live-tree evidence to scan; a lane runs
  `py -3 tools/repo_hygiene/red_mutation_verdict.py verdict --output red.txt --expect <file:line>` on its own
  red.txt. The checker's own limits are its module docstring NON-PROMISES (text only, default unittest and
  pytest layouts, no proof the mutation was restored).

If pwsh is not on PATH the AST guards SKIP with a reason; on a GitHub Actions
runner (whose images carry pwsh) a missing pwsh FAILS instead.
"""

from __future__ import annotations

import ast
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
from typing import Callable

from . import red_mutation_verdict

REPO_ROOT = Path(__file__).resolve().parents[2]
PWSH_TIMEOUT_S = 300

# Copied from agent-bridge tools/doctrine_guards.py at 7a2acc8c (DOCTRINE-GUARDS-1N,
# bus receipt 3da63d1), whose source is https://code.claude.com/docs/en/hooks,
# fetched 2026-10-06. Claude Code ignores an unknown key under "hooks" SILENTLY.
HOOK_EVENTS: frozenset[str] = frozenset((
    "SessionStart", "Setup", "UserPromptSubmit", "UserPromptExpansion",
    "PreToolUse", "PermissionRequest", "PermissionDenied", "PostToolUse",
    "PostToolUseFailure", "PostToolBatch", "Notification", "MessageDisplay",
    "SubagentStart", "SubagentStop", "TaskCreated", "TaskCompleted", "Stop",
    "StopFailure", "TeammateIdle", "InstructionsLoaded", "ConfigChange",
    "CwdChanged", "DirectoryAdded", "FileChanged", "WorktreeCreate",
    "WorktreeRemove", "PreCompact", "PostCompact", "PreModelSwitch",
    "PostModelSwitch", "Elicitation", "ElicitationResult", "SessionEnd",
))


class CouldNotCheck(Exception):
    """The check could not run; a test that hits this fails, it never passes."""


@dataclass(frozen=True)
class Violation:
    guard: str
    path: str
    line: int
    detail: str

    def render(self) -> str:
        return f"{self.guard} {self.path}:{self.line}: {self.detail}"


# ---------------------------------------------------------------------------
# PowerShell AST scan: ONE pwsh process for any number of files.
# Reads a JSON list of absolute paths from -InPath and writes one
# {path, errors, nullRight, trapBlocks, comments} object per path to -OutPath.
# ---------------------------------------------------------------------------
_PS_SCAN = r"""
param([Parameter(Mandatory)][string]$InPath, [Parameter(Mandatory)][string]$OutPath)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$enc = New-Object System.Text.UTF8Encoding($false)
$paths = @([IO.File]::ReadAllText($InPath, $enc) | ConvertFrom-Json)
$ops = @('Ieq', 'Ine', 'Ceq', 'Cne')
$catchAll = @('system.exception', 'system.management.automation.runtimeexception')
$nullName = '^(?:(?:global|script|local|private):)?null$'
function Unwrap($e) {
    while ($true) {
        if ($e -is [System.Management.Automation.Language.ParenExpressionAst]) { $e = $e.Pipeline; continue }
        if ($e -is [System.Management.Automation.Language.PipelineAst] -and $e.PipelineElements.Count -eq 1) {
            $e = $e.PipelineElements[0]; continue
        }
        if ($e -is [System.Management.Automation.Language.CommandExpressionAst]) { $e = $e.Expression; continue }
        if ($e -is [System.Management.Automation.Language.SubExpressionAst] -and $e.SubExpression.Statements.Count -eq 1) {
            $e = $e.SubExpression.Statements[0]; continue
        }
        return $e
    }
}
function IsCatchAllType([string]$name, $prefixes) {
    foreach ($prefix in $prefixes) { if ($catchAll -contains ($prefix + $name)) { return $true } }
    return $false
}
function CommentTokens($toks) {
    foreach ($t in @($toks)) {
        if ($t.Kind -eq [System.Management.Automation.Language.TokenKind]::Comment) {
            [ordered]@{ sl = $t.Extent.StartLineNumber; sc = $t.Extent.StartColumnNumber
                        el = $t.Extent.EndLineNumber; ec = $t.Extent.EndColumnNumber }
        }
        if ($t -is [System.Management.Automation.Language.StringExpandableToken] -and $null -ne $t.NestedTokens) {
            CommentTokens $t.NestedTokens
        }
    }
}
$results = New-Object System.Collections.Generic.List[object]
foreach ($p in $paths) {
    $tokens = $null; $perr = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile([string]$p, [ref]$tokens, [ref]$perr)
    $errs = @(foreach ($pe in @($perr)) { if ($null -ne $pe) { '{0}: {1}' -f $pe.Extent.StartLineNumber, $pe.Message } })
    $nulls = @()
    $hits = $ast.FindAll({
        param($n)
        $n -is [System.Management.Automation.Language.BinaryExpressionAst] -and ($ops -contains $n.Operator.ToString())
    }, $true)
    foreach ($h in @($hits)) {
        $r = Unwrap $h.Right
        if ($r -is [System.Management.Automation.Language.VariableExpressionAst] -and -not $r.Splatted -and
            $r.VariablePath.UserPath -match $nullName) {
            $nulls += $h.ErrorPosition.StartLineNumber
        }
    }
    # PowerShell runs only the first catch-all trap per scope (bus eee0f66). A scope is one statement
    # block (named block or if/foreach/try body), so count catch-all traps per parent block and report
    # EVERY block holding more than one; a catch-all is an untyped trap or one typed with $catchAll, a
    # trap of any other type is a different dispatch, and a function or script block is not entered.
    # A trap type is resolved as native pwsh does: the name as written, under the implicit System. and
    # under every `using namespace`; it is a catch-all when ANY of those candidates is one (fail closed).
    $prefixes = @('', 'system.') + @($ast.UsingStatements | Where-Object { $_.UsingStatementKind -eq 'Namespace' } |
        ForEach-Object { $_.Name.Value.ToLowerInvariant() + '.' })
    $traps = @($ast.FindAll({
        param($n)
        $n -is [System.Management.Automation.Language.TrapStatementAst] -and
            ($null -eq $n.TrapType -or (IsCatchAllType $n.TrapType.TypeName.FullName.ToLowerInvariant() $prefixes))
    }, $false) | Group-Object { $_.Parent.Extent.StartOffset } | Where-Object { $_.Count -gt 1 } |
        ForEach-Object {
            $lines = @($_.Group | ForEach-Object { $_.Extent.StartLineNumber } | Sort-Object)
            [ordered]@{ count = $lines.Count; line = [int]$lines[1] }
        })
    # Comment tokens, so a caller can blank them: (start line, start column, end line, end column), 1-based,
    # columns in UTF-16 units, end column exclusive. A comment inside "$( ... )" of an expandable string or
    # here-string lives only in that string token's NestedTokens (the one token type that carries any), at
    # any depth, so the walk recurses; nested extents are file-absolute like the top-level ones.
    $comments = @(CommentTokens $tokens)
    $results.Add([ordered]@{ path = [string]$p; errors = @($errs); nullRight = @($nulls); trapBlocks = @($traps)
                             comments = @($comments) })
}
[IO.File]::WriteAllText($OutPath, (ConvertTo-Json -InputObject $results.ToArray() -Depth 6 -Compress), $enc)
"""


def find_pwsh() -> str | None:
    return shutil.which("pwsh")


_SCAN_CACHE: dict[tuple[str, tuple[str, ...]], dict[str, dict]] = {}


def ast_scan(root: Path, rel_paths: list[str]) -> dict[str, dict]:
    """Parse every file with the PowerShell AST in one pwsh process; keyed by rel path.

    The live-tree result is cached, so both AST guards share ONE pwsh process.
    """
    if not rel_paths:
        return {}
    key = (str(root.resolve()), tuple(rel_paths))
    if root.resolve() == REPO_ROOT and key in _SCAN_CACHE:
        return _SCAN_CACHE[key]
    out = _ast_scan_uncached(root, rel_paths)
    if root.resolve() == REPO_ROOT:
        _SCAN_CACHE[key] = out
    return out


def _ast_scan_uncached(root: Path, rel_paths: list[str]) -> dict[str, dict]:
    exe = find_pwsh()
    if exe is None:
        raise CouldNotCheck("pwsh (PowerShell 7+) was not found on PATH")
    abs_by_rel = {rel: str((root / rel).resolve()) for rel in rel_paths}
    with tempfile.TemporaryDirectory(prefix="doctrine-guards-") as tmp:
        script, inp, outp = (Path(tmp) / n for n in ("scan.ps1", "in.json", "out.json"))
        script.write_text(_PS_SCAN, encoding="utf-8")
        inp.write_text(json.dumps(list(abs_by_rel.values())), encoding="utf-8")
        try:
            proc = subprocess.run(
                [exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script),
                 "-InPath", str(inp), "-OutPath", str(outp)],
                capture_output=True, check=False, timeout=PWSH_TIMEOUT_S, cwd=tmp)
        except (OSError, subprocess.SubprocessError) as exc:
            raise CouldNotCheck(f"pwsh could not run: {exc}") from exc
        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout).decode("utf-8", "replace").strip()[:600]
            raise CouldNotCheck(f"pwsh scan failed ({proc.returncode}): {err}")
        try:
            results = json.loads(outp.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise CouldNotCheck(f"pwsh scan produced no usable result: {exc}") from exc
    if isinstance(results, dict):
        results = [results]
    by_abs = {}
    for res in results if isinstance(results, list) else []:
        if isinstance(res, dict) and set(res) == {"path", "errors", "nullRight", "trapBlocks", "comments"}:
            by_abs[res["path"]] = res
    out: dict[str, dict] = {}
    for rel, absolute in abs_by_rel.items():
        res = by_abs.get(absolute)
        if res is None:
            raise CouldNotCheck(f"pwsh scan returned no result for {rel}")
        if res["errors"]:
            raise CouldNotCheck(f"{rel} does not parse as PowerShell: {res['errors'][0]}")
        out[rel] = res
    return out


# ---------------------------------------------------------------------------
# File selection (git-tracked only) and the guard checks.
# ---------------------------------------------------------------------------
def tracked_files(root: Path) -> list[str]:
    try:
        proc = subprocess.run(["git", "-C", str(root), "ls-files", "-z"],
                              capture_output=True, check=False, timeout=120)
    except (OSError, subprocess.SubprocessError) as exc:
        raise CouldNotCheck(f"git ls-files could not run: {exc}") from exc
    if proc.returncode != 0:
        raise CouldNotCheck(f"git ls-files failed: {proc.stderr.decode('utf-8', 'replace').strip()}")
    return [p for p in proc.stdout.decode("utf-8", "surrogateescape").split("\0") if p]


def is_powershell(rel: str) -> bool:
    return PurePosixPath(rel).suffix.lower() in (".ps1", ".psm1")


def is_claude_settings(rel: str) -> bool:
    p = PurePosixPath(rel)
    return p.parent.name == ".claude" and p.name.startswith("settings") and p.suffix == ".json"


def check_ps_null_compare(root: Path, rel_paths: list[str]) -> list[Violation]:
    scan = ast_scan(root, rel_paths)
    return [Violation("DG-PS-NULL-COMPARE", rel, line, "$null on the right of -eq/-ne (put $null on the left)")
            for rel in rel_paths for line in scan[rel]["nullRight"]]


def check_ps_one_trap(root: Path, rel_paths: list[str]) -> list[Violation]:
    scan = ast_scan(root, rel_paths)
    out = []
    for rel in rel_paths:
        for block in scan[rel]["trapBlocks"]:
            out.append(Violation("PS-ONE-TRAP", rel, block["line"],
                                 f"{block['count']} catch-all traps in one block; PowerShell runs only the first"))
    return out


def check_hook_event(root: Path, rel_paths: list[str]) -> list[Violation]:
    out = []
    for rel in rel_paths:
        try:
            data = json.loads((root / rel).read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise CouldNotCheck(f"{rel} is not readable JSON: {exc}") from exc
        hooks = data.get("hooks") if isinstance(data, dict) else None
        if hooks is None:
            continue
        if not isinstance(hooks, dict):
            out.append(Violation("DG-HOOK-EVENT", rel, 1, '"hooks" is not an object'))
            continue
        for key in hooks:
            if key not in HOOK_EVENTS and not key.startswith("_comment"):
                out.append(Violation("DG-HOOK-EVENT", rel, 1, f"unknown hook event {key!r} (fails silent)"))
    return out


# ---------------------------------------------------------------------------
# DG-GIT-PATHLIST (bus de09cae): git quotes a non-ASCII path in its plain path-list output
# (core.quotepath defaults to true), so a prefix or equality test on that output misses it.
# ---------------------------------------------------------------------------
# Display-only and emptiness-only call sites, by (tracked path, needle that must occur in the
# flagged call's source text, why it is safe). Each entry is checked for staleness against the
# live tree, so a call site that moves or is fixed leaves a failing entry behind, not a silent one.
GIT_PATHLIST_ALLOW: tuple[tuple[str, str, str], ...] = (
    ("tools/build-release.ps1", "$SourceRoot status --porcelain",
     "dirty-or-clean test on 'any output'; the lines are only echoed back to the console"),
    ("tools/coordination/Invoke-Workstream.ps1", "$existingWt status --porcelain",
     "refuses on a non-zero count and names the lines in a message; no path is tested or opened"),
    ("tools/coordination/Retire-LaneWorktree.ps1", "'status', '--porcelain', '-uall'",
     "refuses on a non-zero count and quotes the first line in the reason; the ignored-entry listing, "
     "whose paths ARE tested and moved, carries core.quotepath=false"),
    ("tools/gen-buildinfo.ps1", "GitOut @('status','--porcelain')",
     "dirty flag from 'any output'; the text is never read as a path"),
    ("tools/profiling/export-release-cuda-dogfood-kit.ps1", "-C $root status --porcelain",
     "dirty flag from a count; the text is never read as a path"),
    ("tools/profiling/export-release-cuda-dogfood-kit.ps1", "-C $root status --short --branch",
     "the lines are echoed into the kit manifest as display text; no path is tested or opened"),
    ("tools/profiling/invoke-ultramagnus-cdng-export-evidence.ps1", "-C $repo status --short --branch",
     "only the '## ' branch-line prefix is tested to tell dirty from clean; the lines are echoed in the refusal and the evidence"),
    ("tools/profiling/invoke-ultramagnus-p3-evidence.ps1", "-C $repo status --short --branch",
     "only the '## ' branch-line prefix is tested to tell dirty from clean; the lines are echoed in the refusal and the evidence"),
    ("tools/profiling/package-local-cuda-proof-result.ps1", "-C $Repo status --short --branch",
     "the lines are echoed into the packaged result as display text; no path is tested or opened"),
    ("tools/profiling/run-ultramagnus-p3-validation.ps1", "-C $Repo status --short --branch",
     "the lines are recorded as evidence text and only the '## ' branch-line prefix is tested; no path is tested or opened"),
    ("tools/release/build_stamp.py", 'git(root, "status", "--porcelain")',
     "refuses on 'any output' and echoes it in the error; no path is tested"),
    ("tools/repo_hygiene/brokered_closeout.py", '"status", "--porcelain=v1", "--", path',
     "one already-known path; only 'any output' is tested, the text is never parsed"),
    ("tools/session-checkpoint.py", '"diff", "--name-only"',
     "the dirty-file list is written to a checkpoint for display and compared only against its own "
     "earlier snapshot in the same quoted form; no prefix test"),
    ("tools/session-checkpoint.py", '"ls-files", "--others"',
     "the dirty-file list is written to a checkpoint for display and compared only against its own "
     "earlier snapshot in the same quoted form; no prefix test"),
)


def is_git_pathlist_scanned(rel: str) -> bool:
    """Python and PowerShell tool code. Test files are not scanned: they list scratch repos they
    populate with ASCII names, and they are the guard's own fixtures' neighbours, not its subject."""
    p = PurePosixPath(rel)
    if p.suffix.lower() not in (".py", ".ps1", ".psm1"):
        return False
    name = p.name.lower()
    is_test = ("tests" in p.parts[:-1] or name.startswith("test_") or name.endswith("_test.py")
               or name.endswith(".tests.ps1"))
    return not is_test


_GIT_STATUS_SHORT = frozenset(("--short", "-s", "-sb", "-bs"))


_PATHLIST_NEGATIVE = frozenset(("--error-unmatch", "--object-only"))


def _git_pathlist_kind(tokens: set[str]) -> str | None:
    """Which path-listing git command a set of argument tokens spells, or None."""
    if "ls-files" in tokens and "--error-unmatch" not in tokens:  # --error-unmatch is read by exit code
        return "ls-files"
    # Every ls-tree form prints a path (long form: `<mode> <type> <id> TAB <path>`) unless it prints ids only.
    if "ls-tree" in tokens and "--object-only" not in tokens:
        return "ls-tree"
    if tokens & {"diff", "log", "diff-tree", "show", "stash"} and tokens & {"--name-only", "--name-status"}:
        return "diff/log/diff-tree --name-only|--name-status"
    if "status" in tokens and (tokens & _GIT_STATUS_SHORT or any(t.startswith("--porcelain") for t in tokens)):
        return "status --short|--porcelain"
    return None


def _git_pathlist_safe(tokens: set[str]) -> bool:
    return "-z" in tokens or any("core.quotepath=false" in t for t in tokens)


_PS_TOKEN = re.compile(r"--?[\w=.:-]+|[\w=.:-]+")
# Calls to these helpers add `-z` themselves (tools/coordination/doctrine_outbox.py git_paths, and
# git_paths_committed, its replace-refs-ignored twin: both insert -z right after the subcommand).
_GIT_PATHLIST_HELPERS = frozenset(("git_paths", "git_paths_committed"))


_HELPER_HOME = "tools/coordination/doctrine_outbox.py"


_HELPER_MODULE = "tools.coordination.doctrine_outbox"


def _holds_name(node: ast.AST, name: str) -> bool:
    """Whether ANY field of this one node holds `name` as a string (whole, or as one part of a dotted name)."""
    for _field, value in ast.iter_fields(node):
        for part in value if isinstance(value, list) else [value]:
            if isinstance(part, str) and name in part.split("."):
                return True
    return False


def _exempt_helper_names(tree: ast.Module, rel: str) -> set[str]:
    """The helper names (_GIT_PATHLIST_HELPERS) whose calls in `rel` are calls of the real helper. A closed rule, not a list
    of the ways Python can bind a name (a list of eight missed the ninth, adversary A1 of adversary-ec5df448.json): the name
    must be bound by exactly one plain top-level statement (its undecorated def in _HELPER_HOME; elsewhere `from
    tools.coordination.doctrine_outbox import <name>` with no alias), and every other node of the file that holds the name in
    ANY field must be a plain load in a call position. A star import could bind anything, so it removes every exemption.
    A name spelled only at run time (exec, a built string) is not seen, as with the rest of this scan."""
    nodes = list(ast.walk(tree))
    if any(isinstance(node, ast.alias) and node.name == "*" for node in nodes):
        return set()
    called = {id(node.func) for node in nodes if isinstance(node, ast.Call)}
    exempt: set[str] = set()
    for name in _GIT_PATHLIST_HELPERS:
        if rel == _HELPER_HOME:
            bindings: list[ast.AST] = [stmt for stmt in tree.body if isinstance(stmt, ast.FunctionDef)
                                       and stmt.name == name and not stmt.decorator_list]
        else:
            bindings = [alias for stmt in tree.body if isinstance(stmt, ast.ImportFrom) and stmt.module == _HELPER_MODULE
                        and stmt.level == 0 for alias in stmt.names if alias.name == name and alias.asname is None]
        mentions = [node for node in nodes if _holds_name(node, name) and not (
            isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and id(node) in called)]
        if len(bindings) == 1 and len(mentions) == 1 and mentions[0] is bindings[0]:
            exempt.add(name)
    return exempt


_PS_NEWLINE = re.compile(r"\r\n|\n|\r")
_UTF16_SPACE = " ".encode("utf-16-le")
_BOM = chr(0xFEFF)


def _ps_source_lines(text: str) -> list[str]:
    """Split as the PowerShell tokenizer numbers lines (CRLF, LF or CR); the BOM is not part of line 1."""
    return _PS_NEWLINE.split(text[1:] if text.startswith(_BOM) else text)


def _ps_code_lines(rel: str, text: str, comments: list[dict]) -> list[str]:
    """The script's source lines with every PowerShell comment token blanked to spaces.

    `comments` are the tokenizer's Comment extents (1-based lines, UTF-16 columns, end exclusive), so a
    `#` inside a string or here-string is not a comment, and a block comment may span lines. A position
    that does not start a comment means the lines disagree with the tokenizer: could-not-check."""
    lines = _ps_source_lines(text)
    for c in comments:
        for number in range(c["sl"], c["el"] + 1):
            if not 1 <= number <= len(lines):
                raise CouldNotCheck(f"{rel}: comment token line {number} is outside the file")
            units = lines[number - 1].encode("utf-16-le", "surrogatepass")
            begin = (c["sc"] - 1) * 2 if number == c["sl"] else 0
            end = min((c["ec"] - 1) * 2, len(units)) if number == c["el"] else len(units)
            if number == c["sl"] and units[begin:begin + 2] not in ("#".encode("utf-16-le"), "<".encode("utf-16-le")):
                raise CouldNotCheck(f"{rel}:{number}: comment token does not start at a '#' or '<#'")
            units = units[:begin] + _UTF16_SPACE * ((end - begin) // 2) + units[end:]
            lines[number - 1] = units.decode("utf-16-le", "surrogatepass")
    return lines


def scan_git_pathlist(root: Path, rel_paths: list[str]) -> list[tuple[Violation, str]]:
    """Every git path-list invocation without `-z` or `core.quotepath=false`, with its source text.

    Python: the string constants of one list/tuple/call spell the command, so `-z` must sit in the
    same list or call. PowerShell: one source line spells it, read with its comment tokens blanked
    (the PowerShell tokenizer decides what a comment is, see _ps_code_lines)."""
    found: list[tuple[Violation, str]] = []
    texts: dict[str, str] = {}
    for rel in rel_paths:
        try:
            texts[rel] = (root / rel).read_text(encoding="utf-8")
        except (OSError, ValueError) as exc:
            raise CouldNotCheck(f"{rel} is not readable text: {exc}") from exc
    # Only a script that holds a '#' (every comment has one) and a line spelling a path-list command needs
    # the tokenizer (a block comment's inner lines carry no '#' of their own); one pwsh process then
    # tokenizes all of them.
    # A negative token (--error-unmatch, --object-only) may itself sit in a comment, so it is left out here.
    needs_tokens = [rel for rel, text in texts.items() if not rel.lower().endswith(".py") and "#" in text
                    and any(_git_pathlist_kind(set(_PS_TOKEN.findall(line)) - _PATHLIST_NEGATIVE)
                            for line in _ps_source_lines(text))]
    comments = ast_scan(root, needs_tokens) if needs_tokens else {}
    for rel in rel_paths:
        text = texts[rel]
        if rel.lower().endswith(".py"):
            try:
                tree = ast.parse(text)
            except SyntaxError as exc:
                raise CouldNotCheck(f"{rel} does not parse as Python: {exc}") from exc
            exempt = _exempt_helper_names(tree, rel)
            for node in ast.walk(tree):
                if isinstance(node, (ast.List, ast.Tuple)):
                    parts = node.elts
                elif isinstance(node, ast.Call):
                    if isinstance(node.func, ast.Name) and node.func.id in exempt:
                        continue
                    parts = node.args
                else:
                    continue
                tokens = {p.value for p in parts if isinstance(p, ast.Constant) and isinstance(p.value, str)}
                kind = _git_pathlist_kind(tokens)
                if kind and not _git_pathlist_safe(tokens):
                    found.append((Violation("DG-GIT-PATHLIST", rel, node.lineno,
                                            f"{kind} without -z or core.quotepath=false"),
                                  ast.get_source_segment(text, node) or ""))
        else:
            source = _ps_source_lines(text)
            code = _ps_code_lines(rel, text, comments[rel]["comments"]) if rel in comments else source
            for number, line in enumerate(code, 1):
                tokens = set(_PS_TOKEN.findall(line))
                kind = _git_pathlist_kind(tokens)
                if kind and not _git_pathlist_safe(tokens):
                    found.append((Violation("DG-GIT-PATHLIST", rel, number,
                                            f"{kind} without -z or core.quotepath=false"), source[number - 1]))
    return found


# DURATION-SCAN-UTF8-PATHS-1 (bus TRAPS.md "A locale decode turned a non-ASCII worktree path into a
# path that named nothing"): git prints UTF-8, and text=True with no encoding decodes with the locale
# codec (cp1252 on Windows outside UTF-8 mode), so even a `-z` path list arrives as mojibake.
GIT_TEXT_DECODE_SCOPE = "tools/repo_hygiene/"
# CHECK-DOC-SIZE-UTF8-1: tools/check-doc-size.py had the same defect outside tools/repo_hygiene/, so
# the Python files directly under tools/ (not tools/*/**) are held to the explicit-encoding rule too.
GIT_TEXT_DECODE_TOP_LEVEL_DIR = PurePosixPath("tools")
_SUBPROCESS_READERS = frozenset(("run", "check_output", "Popen"))


def in_git_text_decode_scope(rel: str) -> bool:
    p = PurePosixPath(rel)
    return (rel.startswith(GIT_TEXT_DECODE_SCOPE) or p.parent == GIT_TEXT_DECODE_TOP_LEVEL_DIR) \
        and p.suffix.lower() == ".py"


def scan_git_text_decode(root: Path, rel_paths: list[str]) -> list[Violation]:
    """A subprocess call under tools/repo_hygiene/ or directly under tools/ that lists git paths with
    text=True (or universal_newlines=True) and no `encoding=`. Calls whose argument list is built
    elsewhere are not seen."""
    found: list[Violation] = []
    for rel in rel_paths:
        if not in_git_text_decode_scope(rel):
            continue
        try:
            text = (root / rel).read_text(encoding="utf-8")
            tree = ast.parse(text)
        except (OSError, ValueError, SyntaxError) as exc:
            raise CouldNotCheck(f"{rel} is not readable Python: {exc}") from exc
        for node in ast.walk(tree):
            if not (isinstance(node, ast.Call) and node.args and isinstance(node.args[0], (ast.List, ast.Tuple))):
                continue
            name = node.func.attr if isinstance(node.func, ast.Attribute) else getattr(node.func, "id", "")
            if name not in _SUBPROCESS_READERS:
                continue
            tokens = {p.value for p in node.args[0].elts if isinstance(p, ast.Constant) and isinstance(p.value, str)}
            kind = _git_pathlist_kind(tokens)
            kwargs = {k.arg: k.value for k in node.keywords if k.arg}
            text_mode = any(isinstance(kwargs.get(k), ast.Constant) and kwargs[k].value is True
                            for k in ("text", "universal_newlines"))
            if "git" in tokens and kind and text_mode and "encoding" not in kwargs:
                found.append(Violation("DG-GIT-PATHLIST", rel, node.lineno,
                                       f"{kind} read with text=True and no encoding= (locale codec mangles non-ASCII paths)"))
    return found


def check_git_pathlist(root: Path, rel_paths: list[str]) -> list[Violation]:
    quoted = [v for v, source in scan_git_pathlist(root, rel_paths)
              if not any(v.path == path and needle in source for path, needle, _why in GIT_PATHLIST_ALLOW)]
    return quoted + scan_git_text_decode(root, rel_paths)


# DG-HOOK-WALK-BOUND (bus TRAPS.md 2d8c6a1, "A per-turn hook that `rglob`s a run-archive tree saturates
# the machine, and a scan-guard on agent tool calls cannot see it"; MLV fix PR #539 bounded
# tools/session-checkpoint.py to depth 0 and 1). The fleet scan-guard is a PreToolUse hook, and a hook
# script runs outside the tool boundary, so only a check on the tracked source can stop a recursive
# walk coming back.
HOOK_WALK_SCOPE_DIR = "tools/hooks/"
HOOK_WALK_SCOPE_FILES = frozenset(("tools/session-checkpoint.py",))
# Recursive walks that are allowed, by (tracked path, ENCLOSING FUNCTION NAME, why). The function name
# is the stable key, never a line number. Each entry is checked for staleness against the live tree.
HOOK_WALK_ALLOW: tuple[tuple[str, str, str], ...] = (
    ("tools/hooks/mlv-never-authorized.py", "_archive_release_ok",
     "archive-release path only (a Write that shrinks a file whose byte-identical copy must sit under "
     ".claude-state/continuity/archive); a rare, small tree, not the per-turn fleet-runs archive"),
)
_PS_RECURSE = re.compile(r"(?<![\w-])-r(?:e(?:c(?:u(?:r(?:s(?:e)?)?)?)?)?)?(?![\w-])", re.IGNORECASE)
_WALK_GLOBS = frozenset(("glob", "iglob"))


def is_hook_walk_scanned(rel: str) -> bool:
    p = PurePosixPath(rel)
    return (rel.startswith(HOOK_WALK_SCOPE_DIR) or rel in HOOK_WALK_SCOPE_FILES) \
        and p.suffix.lower() in (".py", ".ps1", ".psm1")


def _py_walk_shape(node: ast.Call) -> str | None:
    """The recursive-walk shape a Python call spells, or None."""
    func = node.func
    name = func.attr if isinstance(func, ast.Attribute) else getattr(func, "id", "")
    if name == "rglob" and isinstance(func, ast.Attribute):
        return "rglob"
    if name == "walk":
        if isinstance(func, ast.Name):
            return "walk"
        if isinstance(func, ast.Attribute) and isinstance(func.value, ast.Name) and func.value.id == "os":
            return "os.walk"
        if isinstance(func, ast.Attribute) and not node.args and not node.keywords \
                and not (isinstance(func.value, ast.Name) and func.value.id == "ast"):
            return "Path.walk"
    if name in _WALK_GLOBS:
        recursive = any(k.arg == "recursive" and not (isinstance(k.value, ast.Constant) and k.value.value is False)
                        for k in node.keywords)
        doublestar = any(isinstance(c, ast.Constant) and isinstance(c.value, str) and "**" in c.value
                         for arg in node.args for c in ast.walk(arg))
        if recursive or doublestar:
            return f"{name}(recursive/**)"
    return None


class _WalkFinder(ast.NodeVisitor):
    def __init__(self) -> None:
        self.stack: list[str] = []
        self.found: list[tuple[int, str, str]] = []  # (line, shape, enclosing function or "")

    def _scoped(self, node: ast.AST) -> None:
        self.stack.append(node.name)  # type: ignore[attr-defined]
        self.generic_visit(node)
        self.stack.pop()

    visit_FunctionDef = visit_AsyncFunctionDef = visit_ClassDef = _scoped  # noqa: N815

    def visit_Call(self, node: ast.Call) -> None:
        shape = _py_walk_shape(node)
        if shape:
            funcs = [s for s in self.stack]
            self.found.append((node.lineno, shape, funcs[-1] if funcs else ""))
        self.generic_visit(node)


def scan_hook_walks(root: Path, rel_paths: list[str]) -> list[tuple[Violation, str]]:
    """Every recursive directory walk in the given hook scripts, with its enclosing function ("" at
    module level; always "" for PowerShell, which is matched by the line instead)."""
    found: list[tuple[Violation, str]] = []
    texts: dict[str, str] = {}
    for rel in rel_paths:
        try:
            texts[rel] = (root / rel).read_text(encoding="utf-8")
        except (OSError, ValueError) as exc:
            raise CouldNotCheck(f"{rel} is not readable text: {exc}") from exc
    needs_tokens = [rel for rel, text in texts.items() if not rel.lower().endswith(".py") and "#" in text
                    and any(_PS_RECURSE.search(line) for line in _ps_source_lines(text))]
    comments = ast_scan(root, needs_tokens) if needs_tokens else {}
    for rel in rel_paths:
        text = texts[rel]
        if rel.lower().endswith(".py"):
            try:
                tree = ast.parse(text)
            except SyntaxError as exc:
                raise CouldNotCheck(f"{rel} does not parse as Python: {exc}") from exc
            finder = _WalkFinder()
            finder.visit(tree)
            for line, shape, func in finder.found:
                found.append((Violation("DG-HOOK-WALK-BOUND", rel, line,
                                        f"recursive walk ({shape}) in a hook script; bound it to a fixed "
                                        f"depth (e.g. glob depth 0 and 1) or allowlist its function"), func))
        else:
            code = _ps_code_lines(rel, text, comments[rel]["comments"]) if rel in comments else _ps_source_lines(text)
            for number, line in enumerate(code, 1):
                if _PS_RECURSE.search(line):
                    found.append((Violation("DG-HOOK-WALK-BOUND", rel, number,
                                            "-Recurse in a hook script; bound the walk to a fixed depth "
                                            "or allowlist the script"), ""))
    return found


def check_hook_walk_bound(root: Path, rel_paths: list[str]) -> list[Violation]:
    return [v for v, func in scan_hook_walks(root, rel_paths)
            if not any(v.path == path and func == allowed for path, allowed, _why in HOOK_WALK_ALLOW)]


RED_MUTATION_CORPUS = "tools/repo_hygiene/red_mutation_verdict_corpus.json"


def is_red_mutation_corpus(rel: str) -> bool:
    return rel == RED_MUTATION_CORPUS


def check_red_mutation_verdict(root: Path, rel_paths: list[str]) -> list[Violation]:
    """Fail when the checker's answer for any pinned corpus case differs from the recorded one."""
    out: list[Violation] = []
    if not rel_paths:
        # The corpus is one tracked file that every real tree holds. Selecting nothing means it was
        # deleted or renamed, and a guard that checks no input must not answer "no violation".
        raise CouldNotCheck(f"{RED_MUTATION_CORPUS} is not in the selection: the corpus was deleted or "
                            f"renamed, so no case was checked")
    for rel in rel_paths:
        try:
            # parse_float=str keeps a number's spelling: json would read 1e-400 as 0.0 and 1e400 as inf, silently.
            cases = json.loads((root / rel).read_text(encoding="utf-8"), parse_float=str)["cases"]
            if not isinstance(cases, list) or not cases:
                raise ValueError("cases is empty or not a list")
        except (OSError, ValueError, KeyError, TypeError) as exc:
            raise CouldNotCheck(f"{rel} is not a readable corpus: {exc}") from exc
        seen: set[tuple[str, str]] = set()
        for index, case in enumerate(cases, start=1):
            try:
                kind, want = case["kind"], case["expect"]
                if want not in (red_mutation_verdict.PASS, red_mutation_verdict.REFUSED):
                    raise ValueError(f"expect must be PASS or REFUSED, got {want!r}")
                # r11 (r10 adversary A2): a case pins WHY by the checker's reason CODE, never by text. A reason's text
                # quotes its input (an id, a node, repr() of a name), so any substring check of it can be satisfied by
                # that input. `reason` (the r8-r10 text pin) is retired: a case still holding one is malformed.
                if "reason" in case:
                    raise ValueError("`reason` is retired (r11): record the checker's `code` "
                                     "(red_mutation_verdict.REASON_CODES), which no input text can supply")
                code = case.get("code")
                if (want == red_mutation_verdict.REFUSED or code is not None) and (
                        not isinstance(code, str) or code not in red_mutation_verdict.REASON_CODES):
                    # r8 (R7-T1): a REFUSED answer alone is satisfied by a case that is refused for the wrong reason.
                    raise ValueError(f"a REFUSED case needs a `code`, one of red_mutation_verdict.REASON_CODES "
                                     f"(got {code!r})")
                if kind == "verdict":
                    if not isinstance(case["output"], str) or not isinstance(case["expected_assertion"], str):
                        raise TypeError("output and expected_assertion must be strings")
                    # r10 R8-T1: the code is the PRIMARY reason's. The `; also:` diagnostics are shown in a violation
                    # but carry no code, so they never satisfy one.
                    v = red_mutation_verdict.classify(case["output"], case["expected_assertion"])
                elif kind == "probe":
                    window = case["window"]
                    if not isinstance(window, list) or len(window) != 2:
                        raise TypeError(f"window must be a list of two bounds, got {window!r}")
                    v = red_mutation_verdict.probe_classify(case["bug_value"], case["fix_value"], tuple(window))
                else:
                    raise ValueError(f"unknown kind {kind!r}")
            except (KeyError, TypeError, ValueError) as exc:
                raise CouldNotCheck(f"{rel} case {index} is malformed: {exc!r}") from exc
            seen.add((kind, want))
            shown = v.reason + "".join(f"; also: {a}" for a in v.also)
            if v.status != want:
                out.append(Violation("DG-RED-MUTATION-VERDICT", rel, index,
                                     f"case {case.get('id')!r}: expected {want}, checker said {v.status} [{v.code}] "
                                     f"({shown})"))
            elif code is not None and v.code != code:
                out.append(Violation("DG-RED-MUTATION-VERDICT", rel, index,
                                     f"case {case.get('id')!r}: {v.status}, but with code {v.code!r}, not its recorded "
                                     f"code {code!r}; primary reason: {shown}"))
        for kind in ("verdict", "probe"):
            for want in (red_mutation_verdict.PASS, red_mutation_verdict.REFUSED):
                if (kind, want) not in seen:
                    out.append(Violation("DG-RED-MUTATION-VERDICT", rel, 1,
                                         f"corpus holds no {kind} case expecting {want}, so a checker that "
                                         f"always answers the other way would pass"))
    return out


@dataclass(frozen=True)
class Guard:
    id: str
    bus_trap: str  # bus commit sha of the trap card this guard enforces
    trap: str
    selects: Callable[[str], bool]
    check: Callable[[Path, list[str]], list[Violation]]
    needs_pwsh: bool


REGISTRY: tuple[Guard, ...] = (
    Guard("DG-PS-NULL-COMPARE", "99a1354",
          "`$x -eq $null` with an array $x filters the array instead of testing for null",
          is_powershell, check_ps_null_compare, True),
    Guard("DG-HOOK-EVENT", "99a1354",
          "a hook registered under a misspelt event name never runs and raises no error",
          is_claude_settings, check_hook_event, False),
    Guard("PS-ONE-TRAP", "eee0f66",
          "PowerShell runs only the FIRST catch-all trap (untyped, [System.Exception] or [RuntimeException]) in a block; a second one is dead code",
          is_powershell, check_ps_one_trap, True),
    Guard("DG-GIT-PATHLIST", "de09cae",
          "git quotes a non-ASCII path in its plain path-list output, so a path-prefix test on it misses the path",
          is_git_pathlist_scanned, check_git_pathlist, True),
    Guard("DG-HOOK-WALK-BOUND", "2d8c6a1",
          "a per-turn hook script that walks a growing run-archive tree recursively (rglob, os.walk, -Recurse) "
          "saturates the machine, and the PreToolUse scan-guard never sees a hook's own process",
          is_hook_walk_scanned, check_hook_walk_bound, True),
    Guard("DG-RED-MUTATION-VERDICT", "7cf7477",
          "a test whose probe value cannot distinguish the bug from the fix passes under both, and a red-mutation "
          "proof that only shows the suite went red does not show it failed AT the intended assertion",
          is_red_mutation_corpus, check_red_mutation_verdict, False),
)
GUARDS = {g.id: g for g in REGISTRY}


def run_guard(guard: Guard, root: Path, rel_paths: list[str] | None = None) -> list[Violation]:
    """Run one guard over rel_paths, or over every git-tracked file it selects."""
    if rel_paths is None:
        rel_paths = [p for p in tracked_files(root) if guard.selects(p)]
    return guard.check(root, rel_paths)


# ---------------------------------------------------------------------------
# Fixtures and tests.
# ---------------------------------------------------------------------------
FIXTURES: dict[str, dict[str, dict[str, str]]] = {
    "DG-PS-NULL-COMPARE": {
        "red": {
            "a.ps1": "$x = @(1, $null)\nif ($x -eq $null) { 'n' }\n",
            "b.ps1": "$v = @(1) | Where-Object { $_ -ne $null }\n",
            "c.psm1": "function F($y) {\n    if ($y -cne ($null)) { 1 }\n    if ($y -ieq $script:null) { 2 }\n}\n",
            "d.ps1": "if ($x -eq $(${null})) { 1 }\nif ($x -ne $($null)) { 2 }\nif ($x -ieq $(($null))) { 3 }\n",
        },
        "green": {
            "a.ps1": "$x = @(1, $null)\nif ($null -eq $x) { 'n' }\n$v = @(1) | Where-Object { $null -ne $_ }\n",
            "b.ps1": "# $x -eq $null in a comment is not code\n$s = 'if ($x -ne $null) {}'\n"
                     "$h = @'\n$y -eq $null\n'@\n",
            "c.ps1": "$ok = $true\nif ($ok -eq $false) { 'tri-state form is out of scope' }\n"
                     "$nullish = 0\nif ($ok -ne $nullish) { 1 }\n",
            "d.ps1": "$x = @(1)\nif ($x -eq $($y)) { 1 }\nif ($null -eq $(${x})) { 2 }\n",
        },
    },
    "DG-HOOK-EVENT": {
        "red": {
            ".claude/settings.json": json.dumps({"hooks": {"Start": [], "SessionStart": []}}),
            "sub/.claude/settings.local.json": json.dumps({"hooks": {"PretoolUse": []}}),
        },
        "green": {
            ".claude/settings.json": json.dumps(
                {"hooks": {"_comment_x": "note", "SessionStart": [], "PreToolUse": [], "Stop": []}}),
            "sub/.claude/settings.local.json": json.dumps({"permissions": {"allow": []}}),
        },
    },
    "DG-GIT-PATHLIST": {
        # Bus de09cae: `agents/caf<e-acute>.md` read as `"agents/caf\303\251.md"` and passed a prefix test.
        "red": {
            "tools/a.py": "import subprocess\n"
                          "def f(repo):\n"
                          "    subprocess.run(['git', '-C', repo, 'ls-files'])\n"
                          "    subprocess.run(['git', 'diff-tree', '--no-commit-id', '--name-only', '-r', 'HEAD'])\n"
                          "    git(repo, 'log', '--name-status')\n"
                          "    run_git(repo, ['status', '--porcelain=v1'])\n"
                          "    git(repo, 'ls-tree', '-r', '--name-only', 'HEAD')\n"
                          "    git(repo, 'ls-tree', '-r', 'HEAD', '--', 'legs')\n"
                          "    git(repo, 'ls-tree', '--full-tree', '-r', 'HEAD')\n"
                          "    git(repo, 'status', '--short')\n"
                          "    run_git(repo, ['status', '-sb'])\n",
            "tools/b.ps1": "$staged = @(& git -C $root diff --cached --name-only)\n"
                           "$d = @(Run-Git $wd @('status', '--porcelain', '-uall'))\n"
                           "$t = Invoke-Git -GitArgs @('ls-tree', '-r', $commit, '--', $dir)\n"
                           "$s = @(& git -C $root status --short --branch 2>$null)\n"
                           # DG-GIT-PATHLIST-PS-COMMENT-TOKEN-1: a -z or core.quotepath=false that sits in a comment is not an argument.
                           "& git -C $root diff --name-only # add -z later\n"
                           "$q = & git -C $root ls-files # core.quotepath=false\n"
                           "& git -C $root diff --name-only <# -z #>\n"
                           "& git -C $root diff --name-only <# multi-line\n"
                           "-z #>\n"
                           # DG-GIT-PATHLIST-NESTED-COMMENT-1: a comment inside "$( )" of an expandable string or
                           # here-string is a nested token, at any depth; its -z is not an argument either.
                           "$paths = \"$(& git -C $root diff --name-only # add -z later\n"
                           ")\"\n"
                           "$d2 = \"$(& git -C $root diff --name-only \"$(1 # -z\n"
                           ")\")\"\n"
                           "$hs = @\"\n"
                           "$(& git -C $root diff --name-only # -z\n"
                           ")\n"
                           "\"@\n"
                           # A `#` inside a string is not a comment: blanking from it would hide this command.
                           "$h2 = \"a # b\"; & git -C $root diff --name-only\n",
            # DG-GIT-PATHLIST-PREFILTER-NEGATIVE-TOKEN-1: the only line that spells a path-list command also
            # carries a negative token (--error-unmatch) in its comment, so it still has to be tokenized.
            "tools/d.ps1":"$f = & git -C $root ls-files # --error-unmatch\n",
            # CHECK-DOC-SIZE-UTF8-1: a Python file directly under tools/ is held to the explicit-encoding rule.
            "tools/top.py": "import subprocess\n"
                            "def f(repo):\n"
                            "    subprocess.run(['git', '-C', repo, 'ls-files', '-z', '*.md'], capture_output=True, text=True)\n",
            # DURATION-SCAN-UTF8-PATHS-1: -z is present, but text=True decodes the UTF-8 paths with the locale codec.
            "tools/repo_hygiene/c.py": "import subprocess\n"
                                       "def f(repo):\n"
                                       "    subprocess.run(['git', '-C', repo, 'ls-files', '-z'], capture_output=True, text=True)\n"
                                       "    subprocess.check_output(['git', '-C', repo, 'diff', '--name-only', '-z'], universal_newlines=True)\n"
                                       "    subprocess.run(['git', '-C', repo, 'ls-files', '-z'], capture_output=True, text=True, errors='replace')\n",
        },
        "green": {
            "tools/a.py": "import subprocess\n"
                          "from tools.coordination.doctrine_outbox import git_paths, git_paths_committed\n"
                          "def f(repo):\n"
                          "    subprocess.run(['git', '-C', repo, 'ls-files', '-z'])\n"
                          "    subprocess.run(['git', '-c', 'core.quotepath=false', 'diff-tree', '--name-only', '-r', 'HEAD'])\n"
                          "    git(repo, 'diff', '--name-only', '-z', 'a', 'b')\n"
                          "    git_paths(repo, 'ls-tree', '-r', '--name-only', 'HEAD')\n"
                          "    git_paths_committed(repo, 'diff-tree', '--no-commit-id', '--name-only', '-r', 'HEAD')\n"
                          "    run_git(repo, ['ls-files', '--error-unmatch', '--', 'x'])\n"
                          "    run_git(repo, ['worktree', 'list', '--porcelain'])\n"
                          "    run_git(repo, ['blame', '--porcelain', 'f'])\n"
                          "    run_git(repo, ['stash', 'list'])\n"
                          "    note = 'git ls-files is only text here'\n"
                          "    git(repo, 'ls-tree', '-r', '-z', 'HEAD', '--', 'legs')\n"
                          "    git(repo, 'ls-tree', '--object-only', 'HEAD', 'legs/x.json')\n"
                          "    git(repo, 'status', '--short', '-z')\n"
                          "    run_git(repo, ['-c', 'core.quotepath=false', 'status', '-sb'])\n",
            "tools/b.ps1": "# git ls-files in a comment is not a call\n"
                           "$a = @(& git -C $root -c core.quotepath=false status --porcelain)\n"
                           "$b = @(& git -C $root diff --cached --name-only -z)\n"
                           "& git -C $root worktree list --porcelain\n"
                           "$t = Invoke-Git -GitArgs @('ls-tree', '-r', '-z', $commit, '--', $dir)\n"
                           "$s = @(& git -C $root -c core.quotepath=false status --short --branch 2>$null)\n"
                           "& git -C $root diff --name-only -z # the comment may say anything, -z is a real argument\n"
                           "$h = \"a # b\"; & git -C $root diff --name-only -z\n"
                           "$p = @(& git -C $root ls-files -z <# inline #> )\n"
                           "<#\n& git -C $root diff --name-only\n#>\n"
                           # A real -z inside "$( )" still counts, with or without a comment after it.
                           "$np = \"$(& git -C $root diff --name-only -z)\"\n"
                           "$nm = \"$(& git -C $root diff --name-only -z # note\n"
                           ")\"\n"
                           "$hz = @\"\n"
                           "$(& git -C $root ls-files -z # kept\n"
                           ")\n"
                           "\"@\n",
            "tools/repo_hygiene/c.py": "import subprocess\n"
                                       "def f(repo):\n"
                                       "    subprocess.run(['git', '-C', repo, 'ls-files', '-z'], capture_output=True, text=True, encoding='utf-8', errors='surrogateescape')\n"
                                       "    subprocess.run(['git', '-C', repo, 'ls-files', '-z'], capture_output=True)\n"
                                       "    subprocess.run(['git', '-C', repo, 'rev-parse', 'HEAD'], capture_output=True, text=True)\n",
            # CHECK-DOC-SIZE-UTF8-1: the fixed form (explicit encoding) directly under tools/ passes.
            "tools/fixed.py": "import subprocess\n"
                              "subprocess.run(['git', 'ls-files', '-z'], capture_output=True, text=True, encoding='utf-8', errors='surrogateescape')\n",
            # Out of scope: only tools/repo_hygiene/** and the Python files directly under tools/ are held to
            # the explicit-encoding rule; a nested directory such as tools/other/ is not.
            "tools/other/nested.py": "import subprocess\n"
                                     "subprocess.run(['git', 'ls-files', '-z'], capture_output=True, text=True)\n",
        },
    },
    "PS-ONE-TRAP": {
        "red": {
            "a.ps1": "trap { Write-Error 'first'; break }\n'body'\ntrap { 'second, never runs'; break }\n",
            "b.ps1": "trap { 'first catch-all' }\ntrap [System.IO.IOException] { 'typed, legal' }\ntrap { 'second catch-all, dead' }\n",
            "c.ps1": "param($p)\nbegin {\n    trap { 'first' }\n    trap { 'second, dead' }\n}\n",
            "d.ps1": "if ($true) {\n    trap { 'first' }\n    trap { 'second, dead' }\n    1\n}\n",
            # Two offending blocks in one file: both are reported, not only the busiest.
            "e.ps1": "param($p)\nbegin {\n    trap { 'b1' }\n    trap { 'b2, dead' }\n}\n"
                     "process {\n    trap { 'p1' }\n    trap { 'p2, dead' }\n}\n",
            # A typed catch-all matches before an untyped trap, whichever is written first.
            "f.ps1": "trap { 'untyped, dead' }\ntrap [System.Exception] { 'typed catch-all wins' }\n",
            "g.ps1": "trap [System.Exception] { 'first' }\ntrap [System.Management.Automation.RuntimeException] { 'second, dead' }\n",
            "h.ps1": "trap [Exception] { 'short form' }\ntrap { 'untyped, dead' }\n",
            # DG-TRAP-NAMESPACE-RESOLVED-1: native pwsh resolves a short name through `using namespace`
            # (RD native-trap.txt: only the first trap runs), so the guard must resolve it the same way.
            "i.ps1": "using namespace System.Management.Automation\ntrap [RuntimeException] { 'first' }\n"
                     "trap { 'untyped, dead' }\n",
            "j.ps1": "using namespace System.Management\ntrap [Automation.RuntimeException] { 'first' }\n"
                     "trap [Exception] { 'second, dead' }\n",
            "k.ps1": "using namespace System\ntrap [Exception] { 'first' }\ntrap { 'untyped, dead' }\n",
            "l.ps1": "using namespace System.IO\nusing namespace System.Management.Automation\n"
                     "trap [IOException] { 'typed, legal' }\ntrap [RuntimeException] { 'first' }\n"
                     "trap { 'untyped, dead' }\n",
        },
        "green": {
            "a.ps1": "trap { Write-Error 'only'; break }\nfunction F {\n    trap { 'own scope'; continue }\n    1\n}\n"
                     "$sb = { trap { continue }; 2 }\n",
            "b.ps1": "'no trap at all'\n",
            # One catch-all plus typed traps: legal, and not the bus trap eee0f66 (two catch-alls).
            "c.ps1": "trap { 'catch-all'; continue }\ntrap [System.IO.IOException] { 'typed'; continue }\n",
            "d.ps1": "trap [System.IO.IOException] { 'io'; continue }\ntrap [System.ArgumentException] { 'arg'; continue }\n",
            # A trap in an if/foreach/try body is that statement block's own scope, not the script's.
            "e.ps1": "trap { 'script scope'; continue }\nif ($true) {\n    trap { 'if-block scope'; continue }\n    1\n}\n"
                     "foreach ($i in 1) { trap { 'foreach scope'; continue }; $i }\n",
            "f.ps1": "param($p)\nbegin { trap { 'begin scope' }; 1 }\nprocess { trap { 'process scope' }; 2 }\n",
            # One typed catch-all beside specific typed traps, and one in another block, are each legal.
            "g.ps1": "trap [System.Exception] { 'catch-all'; continue }\ntrap [System.IO.IOException] { 'io'; continue }\n"
                     "if ($true) {\n    trap { 'if-block scope'; continue }\n    1\n}\n",
            # A namespace that does not hold a catch-all type leaves the typed trap specific (native: the
            # IOException trap is skipped for a string throw and the untyped one runs).
            "h.ps1": "using namespace System.IO\ntrap [IOException] { 'io'; continue }\ntrap { 'catch-all'; continue }\n",
            "i.ps1": "using namespace System.Management.Automation\ntrap [RuntimeException] { 'only catch-all'; continue }\n"
                     "trap [System.IO.IOException] { 'io'; continue }\n",
            # No candidate resolution of [RuntimeException] is a catch-all without the namespace
            # (native pwsh refuses the script: Unable to find type), so it is not counted.
            "j.ps1": "trap [RuntimeException] { 'unresolvable' }\ntrap { 'untyped' }\n",
        },
    },
    "DG-HOOK-WALK-BOUND": {
        "red": {
            # The shape tools/session-checkpoint.py had before PR #539 (bus 2d8c6a1): line 4.
            "tools/hooks/a.py": "from pathlib import Path\n\ndef newest_receipts(root):\n"
                                "    fleet_runs = Path(root) / '.claude-state' / 'fleet-runs'\n"
                                "    return sorted(fleet_runs.rglob('*-*.receipt.json'))\n",
            "tools/hooks/b.py": "import os, glob\nfrom pathlib import Path\n"
                                "def f(r):\n    for d, _n, _f in os.walk(r):\n        pass\n"
                                "def g(r):\n    return glob.glob(r + '/**/*.json', recursive=True)\n"
                                "def h(r):\n    return list(Path(r).glob('**/*.json'))\n"
                                "def i(r):\n    return glob.iglob(f'{r}/**', recursive=True)\n"
                                "def j(r):\n    return list(Path(r).walk())\n"
                                "from os import walk\nk = walk('x')\n",
            "tools/session-checkpoint.py": "import os\nTOP = [x for x in os.walk('.')]\n",
            "tools/hooks/c.ps1": "$a = Get-ChildItem $root -Recurse -Filter *.json\n"
                                 "$b = gci $root -Rec\n$c = ls $root -r:$true\n"
                                 "# -Recurse in a comment is not code\n$d = gci $x -Recurse # real one\n",
        },
        "green": {
            # The #539 fix: depth 0 and 1 only.
            "tools/hooks/a.py": "from pathlib import Path\n\ndef newest_receipts(root):\n"
                                "    fleet_runs = Path(root) / '.claude-state' / 'fleet-runs'\n"
                                "    return sorted(list(fleet_runs.glob('*-*.receipt.json'))\n"
                                "                  + list(fleet_runs.glob('*/*-*.receipt.json')))\n",
            # A mention in a comment or string is not a call; an assignment to recursive=False is bounded;
            # ast.walk is a tree walk, not a directory walk.
            "tools/hooks/b.py": "import ast, glob\n# fleet_runs.rglob('x') would saturate the host\n"
                                "DOC = 'os.walk and rglob are banned here'\n"
                                "def f(r, src):\n    glob.glob(r + '/*.json', recursive=False)\n"
                                "    return [n for n in ast.walk(ast.parse(src))]\n",
            "tools/hooks/c.ps1": "# gci $root -Recurse is banned\n$a = Get-ChildItem $root -Filter *.json\n"
                                 "$b = Get-Content $f -Raw -Receipt 1\n",
        },
    },
    "DG-RED-MUTATION-VERDICT": {
        "red": {
            # Two cases whose recorded answer is wrong: a red run with no named assertion is not a PASS, and
            # the PR #705 probe as the bus trap records it (the test rounded, so bug and fix both read 3) does not
            # discriminate. No REFUSED case of either
            # kind, so the "always answers PASS" checker would also go unnoticed: line 1 reports that too.
            RED_MUTATION_CORPUS: json.dumps({"cases": [
                {"id": "red-no-assertion", "kind": "verdict", "expect": "PASS",
                 "output": "Ran 1 test in 0.001s\n\nFAILED (failures=1)\n", "expected_assertion": "t.py:1"},
                {"id": "probe-705-display-rounded", "kind": "probe", "expect": "PASS",
                 "bug_value": 3, "fix_value": 3, "window": [3, 3]},
            ]}),
        },
        "green": {
            RED_MUTATION_CORPUS: json.dumps({"cases": [
                {"id": "fails-at-expected-line", "kind": "verdict", "expect": "PASS",
                 "output": ("=" * 70 + "\nFAIL: test_a (t.T.test_a)\n" + "-" * 70 + "\n"
                            "Traceback (most recent call last):\n  File \"t.py\", line 8, in test_a\n"
                            "    self.assertEqual(3, 4)\nAssertionError: 3 != 4\n\n" + "-" * 70
                            + "\nRan 1 test in 0.001s\n\nFAILED (failures=1)\n"),
                 "expected_assertion": "t.py:8"},
                # FORMAT NEGATIVE (r10 R8-T1): the count precheck is the primary refusal; "names no failing assertion"
                # is only its `; also:` diagnostic, which never satisfies a recorded reason.
                {"id": "red-no-assertion", "kind": "verdict", "expect": "REFUSED", "code": "cnc-count",
                 "output": "Ran 1 test in 0.001s\n\nFAILED (failures=1)\n", "expected_assertion": "t.py:8"},
                {"id": "probe-705-display-rounded", "kind": "probe", "expect": "REFUSED", "code": "probe-both-inside",
                 "bug_value": 3, "fix_value": 3, "window": [3, 3]},
                # Measured in powershell.exe 5.1.19041.6456: [Math]::Min(330, 2.2) is Int32 2 and [Math]::Min(330.0, 2.2) is
                # Double 2.2, both inside [2.0, 2.5], so this probe cannot tell the overloads apart.
                {"id": "probe-705-2.2s", "kind": "probe", "expect": "REFUSED", "code": "probe-both-inside",
                 "bug_value": 2, "fix_value": 2.2, "window": [2.0, 2.5]},
                # The separating control: [Math]::Min(330, 2.8) is Int32 3 and [Math]::Min(330.0, 2.8) is Double 2.8.
                {"id": "probe-705-2.8s-raw-readings", "kind": "probe", "expect": "PASS",
                 "bug_value": 3, "fix_value": 2.8, "window": [2.7, 2.9]},
            ]}),
        },
    },
}

_LIVE: dict[str, tuple[list[Violation], float]] = {}


def _write_tree(root: Path, files: dict[str, str]) -> list[str]:
    for rel, text in files.items():
        target = root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8", newline="\n")
    return sorted(files)


class _PwshMixin:
    def require(self, guard: Guard) -> None:
        if guard.needs_pwsh and find_pwsh() is None:
            if os.environ.get("GITHUB_ACTIONS") == "true":
                self.fail(f"{guard.id}: pwsh is missing on a GitHub Actions runner, whose images carry it")
            self.skipTest(f"{guard.id}: pwsh (PowerShell 7+) is not on PATH, so the AST guard cannot run")


class RegistryTests(unittest.TestCase):
    def test_registry_entries_are_complete_and_unique(self) -> None:
        ids = [g.id for g in REGISTRY]
        self.assertEqual(len(ids), len(set(ids)))
        for g in REGISTRY:
            self.assertRegex(g.bus_trap, r"^[0-9a-f]{7,40}$", g.id)
            self.assertTrue(g.trap.strip(), g.id)
            self.assertIn(g.id, FIXTURES, f"{g.id} has no RED/GREEN fixtures")
            self.assertTrue(FIXTURES[g.id]["red"] and FIXTURES[g.id]["green"], g.id)
        self.assertEqual(set(FIXTURES), set(GUARDS))

    def test_selection_is_by_tracked_path(self) -> None:
        self.assertTrue(is_powershell("tools/x/a.PS1"))
        self.assertTrue(is_powershell("m.psm1"))
        self.assertFalse(is_powershell("m.psd1"))
        self.assertTrue(is_claude_settings(".claude/settings.json"))
        self.assertTrue(is_claude_settings("a/b/.claude/settings.local.json"))
        self.assertFalse(is_claude_settings("tools/agent-bridge/settings.example.json"))
        self.assertFalse(is_claude_settings(".claude/hooks/settings.json"))
        self.assertTrue(is_git_pathlist_scanned("tools/coordination/doctrine_outbox.py"))
        self.assertTrue(is_git_pathlist_scanned("tools/dual-lane/lane-guard.ps1"))
        self.assertFalse(is_git_pathlist_scanned("tools/repo_hygiene/test_brokered_closeout.py"))
        self.assertFalse(is_git_pathlist_scanned("tests/coordination/test_doctrine_outbox.py"))
        self.assertFalse(is_git_pathlist_scanned("tools/coordination/doctrine_outbox.md"))
        self.assertTrue(is_hook_walk_scanned("tools/hooks/mlv-never-authorized.py"))
        self.assertTrue(is_hook_walk_scanned("tools/hooks/x.ps1"))
        self.assertTrue(is_hook_walk_scanned("tools/session-checkpoint.py"))
        self.assertFalse(is_hook_walk_scanned("tools/other/session-checkpoint.py"))
        self.assertFalse(is_hook_walk_scanned("tools/hooks/README.md"))
        self.assertFalse(is_hook_walk_scanned("tools/coordination/x.py"))
        self.assertTrue(is_red_mutation_corpus("tools/repo_hygiene/red_mutation_verdict_corpus.json"))
        self.assertFalse(is_red_mutation_corpus("x/tools/repo_hygiene/red_mutation_verdict_corpus.json"))

    def test_untracked_files_are_not_checked(self) -> None:
        if shutil.which("git") is None:
            self.fail("git is required to list tracked files")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q", str(root)], check=True, timeout=60)
            _write_tree(root, {".claude/settings.json": json.dumps({"hooks": {"SessionStart": []}})})
            subprocess.run(["git", "-C", str(root), "add", ".claude/settings.json"], check=True, timeout=60)
            _write_tree(root, {"x/.claude/settings.json": json.dumps({"hooks": {"Start": []}})})
            self.assertEqual(run_guard(GUARDS["DG-HOOK-EVENT"], root), [])


class GuardFixtureTests(_PwshMixin, unittest.TestCase):
    def _run_fixture(self, guard_id: str, colour: str) -> list[Violation]:
        guard = GUARDS[guard_id]
        self.require(guard)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            return run_guard(guard, root, _write_tree(root, FIXTURES[guard_id][colour]))

    def _assert_red(self, guard_id: str, expected: set[tuple[str, int]]) -> None:
        found = {(v.path, v.line) for v in self._run_fixture(guard_id, "red")}
        self.assertEqual(found, expected, f"{guard_id} RED fixture must fail the check at exactly these sites")

    def _assert_green(self, guard_id: str) -> None:
        found = self._run_fixture(guard_id, "green")
        self.assertEqual(found, [], "\n".join(v.render() for v in found))

    def test_ps_null_compare_red_fails(self) -> None:
        self._assert_red("DG-PS-NULL-COMPARE", {("a.ps1", 2), ("b.ps1", 1), ("c.psm1", 2), ("c.psm1", 3),
                                                ("d.ps1", 1), ("d.ps1", 2), ("d.ps1", 3)})

    def test_ps_null_compare_green_passes(self) -> None:
        self._assert_green("DG-PS-NULL-COMPARE")

    def test_hook_event_red_fails(self) -> None:
        found = self._run_fixture("DG-HOOK-EVENT", "red")
        self.assertEqual(sorted((v.path, v.detail) for v in found), [
            (".claude/settings.json", "unknown hook event 'Start' (fails silent)"),
            ("sub/.claude/settings.local.json", "unknown hook event 'PretoolUse' (fails silent)"),
        ])

    def test_hook_event_green_passes(self) -> None:
        self._assert_green("DG-HOOK-EVENT")

    def test_git_pathlist_red_fails(self) -> None:
        self._assert_red("DG-GIT-PATHLIST", {("tools/a.py", 3), ("tools/a.py", 4), ("tools/a.py", 5),
                                             ("tools/a.py", 6), ("tools/a.py", 7), ("tools/a.py", 8),
                                             ("tools/a.py", 9), ("tools/a.py", 10), ("tools/a.py", 11),
                                             ("tools/b.ps1", 1), ("tools/b.ps1", 2),
                                             ("tools/b.ps1", 3), ("tools/b.ps1", 4),
                                             ("tools/b.ps1", 5), ("tools/b.ps1", 6),
                                             ("tools/b.ps1", 7), ("tools/b.ps1", 8),
                                             ("tools/b.ps1", 10), ("tools/b.ps1", 12),
                                             ("tools/b.ps1", 15), ("tools/b.ps1", 18),
                                             ("tools/d.ps1", 1), ("tools/top.py", 3),
                                             ("tools/repo_hygiene/c.py", 3), ("tools/repo_hygiene/c.py", 4),
                                             ("tools/repo_hygiene/c.py", 5)})

    def test_git_pathlist_green_passes(self) -> None:
        self._assert_green("DG-GIT-PATHLIST")

    def test_git_text_decode_scope_is_repo_hygiene_and_top_level_tools(self) -> None:
        self.assertTrue(in_git_text_decode_scope("tools/repo_hygiene/x.py"))
        self.assertTrue(in_git_text_decode_scope("tools/check-doc-size.py"))
        self.assertFalse(in_git_text_decode_scope("tools/coordination/x.py"))
        self.assertFalse(in_git_text_decode_scope("tools/check-doc-size.ps1"))
        self.assertFalse(in_git_text_decode_scope("check-doc-size.py"))

    def test_git_text_decode_flags_top_level_tools_file_and_not_the_fixed_form(self) -> None:
        # CHECK-DOC-SIZE-UTF8-1: the shape tools/check-doc-size.py had at 98960da4.
        broken = ("import subprocess\n"
                  "def f(repo):\n"
                  "    return subprocess.run(['git', '-C', str(repo), 'ls-files', '-z', '*.md'],\n"
                  "                          capture_output=True, text=True)\n")
        fixed = broken.replace("text=True)", "text=True, encoding='utf-8', errors='surrogateescape')")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {"tools/broken.py": broken, "tools/fixed.py": fixed})
            found = scan_git_text_decode(root, rels)
        self.assertEqual([(v.path, v.line) for v in found], [("tools/broken.py", 3)])

    def test_git_pathlist_allowlist_is_keyed_by_path(self) -> None:
        path, needle, _why = GIT_PATHLIST_ALLOW[0]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {"tools/elsewhere.ps1": f"$x = (& git -C {needle})\n"})
            self.assertNotEqual(rels, [path])
            self.assertEqual(len(check_git_pathlist(root, rels)), 1)

    def test_git_pathlist_helper_name_is_trusted_only_when_it_is_bound_to_the_helper(self) -> None:
        """Adversary A2 (adversary-af88250e.json): the helper exemption read the called NAME, so
        `from ...doctrine_outbox import git as git_paths_committed` hid an unsafe `git` call. The rule is closed
        (adversary A1 of adversary-ec5df448.json, sol r7: a match-case capture was a ninth binding form the list of eight
        missed): outside the helpers' own file a name is exempt only through ONE plain top-level import from
        tools.coordination.doctrine_outbox, and ANY other mention of it that is not a plain call makes every call an
        ordinary one, which needs -z in its own arguments."""
        call = "paths = {name}(repo, 'diff-tree', '--no-commit-id', '--name-only', '-r', 'HEAD')\n"
        genuine = "from tools.coordination.doctrine_outbox import {name}\n"
        bound_elsewhere = {
            "alias": "from tools.coordination.doctrine_outbox import git as {name}\n",
            "other_module": "from tools.coordination.other import {name}\n",
            "relative_import": "from .doctrine_outbox import {name}\n",
            "unbound": "",
            "nested_import": "if True:\n    from tools.coordination.doctrine_outbox import {name}\n",
            "renamed_import": "from tools.coordination.doctrine_outbox import {name} as other\n",
            "import_as": "import subprocess as {name}\n",
            "import_dotted": "import {name}.sub\n",
        }
        # Each of these sits beside the genuine import and still removes the exemption.
        rebinding = {
            "second_import": "from tools.coordination.doctrine_outbox import {name}\n",
            "twice_in_one_import": "from tools.coordination.doctrine_outbox import git as {name}\n",
            "star_import": "from tools.coordination.other import *\n",
            "assigned": "{name} = git\n",
            "annotated": "{name}: object = git\n",
            "tuple_assigned": "{name}, other = git, None\n",
            "starred": "*{name}, other = git, git, None\n",
            "walrus": "print({name} := git)\n",
            "local_def": "def {name}(repo, *args):\n    return git(repo, *args)\n",
            "async_def": "async def {name}(repo, *args):\n    return git(repo, *args)\n",
            "class": "class {name}:\n    pass\n",
            "param": "def run({name}, repo):\n    return repo\n",
            "keyword_only_param": "def run(repo, *, {name}=None):\n    return repo\n",
            "vararg": "def run(*{name}):\n    return 1\n",
            "kwarg": "def run(**{name}):\n    return 1\n",
            "lambda_param": "run = lambda {name}: 1\n",
            "loop_var": "for {name} in (git,):\n    pass\n",
            "comprehension": "runs = [1 for {name} in (git,)]\n",
            "with_as": "with ctx() as {name}:\n    pass\n",
            "except_as": "try:\n    pass\nexcept GitCall as {name}:\n    pass\n",
            "match_capture": "match git:\n    case {name}:\n        pass\n",
            "match_as": "match git:\n    case str() as {name}:\n        pass\n",
            "match_star": "match git:\n    case [*{name}]:\n        pass\n",
            "match_mapping_value": "match git:\n    case {{'runner': {name}}}:\n        pass\n",
            "match_mapping_rest": "match git:\n    case {{**{name}}}:\n        pass\n",
            "match_class_keyword": "match git:\n    case C({name}=x):\n        pass\n",
            "global": "def run():\n    global {name}\n",
            "nonlocal": "def run():\n    other = 1\n    def inner():\n        nonlocal {name}\n",
            "del": "del {name}\n",
            "augmented": "{name} += git\n",
            "attribute_store": "ob.{name} = git\n",
            "keyword_argument": "globals().update({name}=git)\n",
            "string_key": "globals()['{name}'] = git\n",
            "passed_as_a_value": "swap({name})\n",
        }
        if sys.version_info >= (3, 12):
            rebinding.update({
                "type_alias": "type {name} = int\n",
                "type_parameter": "def run[{name}](): pass\n",
                "type_parameter_tuple": "def run[*{name}](): pass\n",
                "param_spec": "def run[**{name}](): pass\n",
            })
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in sorted(_GIT_PATHLIST_HELPERS):
                rows = {**bound_elsewhere, **{label: genuine + extra for label, extra in rebinding.items()}}
                for label, binding in rows.items():
                    src = binding.format(name=name) + call.format(name=name)
                    rels = _write_tree(root, {f"tools/coordination/probe_{name}_{label}.py": src})
                    self.assertEqual(len(check_git_pathlist(root, rels)), 1, f"{name} bound by {label} must still be flagged")
                for label, trusted in {"alone": genuine, "beside_another": genuine.replace("{name}", "git, {name}")}.items():
                    src = trusted.format(name=name) + call.format(name=name) + "def f():\n    return " + call.format(name=name).partition("= ")[2]
                    rels = _write_tree(root, {f"tools/coordination/probe_{name}_{label}.py": src})
                    self.assertEqual(check_git_pathlist(root, rels), [], f"{name} via {label} is the real helper")
            # The adversary's literal input, with no import of the helper at all.
            probe = ("from tools.coordination.doctrine_outbox import git\nmatch git:\n    case git_paths_committed:\n"
                     "        paths = git_paths_committed(repo, 'diff-tree', '--name-only', '-r', 'HEAD')\n")
            self.assertEqual(len(check_git_pathlist(root, _write_tree(root, {"tools/coordination/probe.py": probe}))), 1)
            home_def = "def git_paths_committed(repo, *args):\n    return []\n"
            home_call = call.format(name="git_paths_committed")
            home = "tools/coordination/doctrine_outbox.py"
            self.assertEqual(check_git_pathlist(root, _write_tree(root, {home: home_def + home_call})), [])
            for extra in ("git_paths_committed = git\n", "match git:\n    case git_paths_committed:\n        pass\n", home_def):
                self.assertEqual(len(check_git_pathlist(root, _write_tree(root, {home: home_def + extra + home_call}))), 1, extra)

    def test_git_pathlist_helper_exemption_is_removed_by_every_ast_field_that_can_hold_a_name(self) -> None:
        """Generated, not listed: every `identifier` field of every node type in this Python's own grammar (read from the
        ast classes' ASDL signatures) holds the helper name in turn, beside the one genuine import and call, and each one
        removes the exemption. A node type a later Python adds is covered without an edit here."""
        fields: list[tuple[type, str, bool]] = []
        for cls in vars(ast).values():
            if not (isinstance(cls, type) and issubclass(cls, ast.AST) and cls.__doc__):
                continue
            signature = cls.__doc__.split("\n", 1)[0]
            if signature.startswith(cls.__name__ + "("):
                fields.extend((cls, field, mark == "*") for mark, field in re.findall(r"\bidentifier([?*]?) (\w+)", signature))
        seen = {(cls.__name__, field) for cls, field, _many in fields}
        # The enumeration itself is checked, so an empty or partial one cannot pass silently.
        self.assertLessEqual({("Name", "id"), ("FunctionDef", "name"), ("ClassDef", "name"), ("arg", "arg"), ("alias", "name"),
                              ("alias", "asname"), ("ExceptHandler", "name"), ("MatchAs", "name"), ("MatchStar", "name"),
                              ("MatchMapping", "rest"), ("MatchClass", "kwd_attrs"), ("Global", "names"),
                              ("Nonlocal", "names"), ("Attribute", "attr"), ("keyword", "arg")}, seen)
        for name in sorted(_GIT_PATHLIST_HELPERS):
            src = f"from tools.coordination.doctrine_outbox import {name}\n{name}(repo, 'ls-files')\n"
            self.assertEqual(_exempt_helper_names(ast.parse(src), "tools/coordination/probe.py"), {name})
            for cls, field, many in fields:
                node = cls(**{f: None for f in cls._fields})
                if "ctx" in cls._fields:
                    node.ctx = ast.Load()
                setattr(node, field, [name] if many else name)
                tree = ast.parse(src)
                tree.body.append(node)
                self.assertEqual(_exempt_helper_names(tree, "tools/coordination/probe.py"), set(), f"{cls.__name__}.{field}")

    def test_hook_walk_bound_red_fails(self) -> None:
        self._assert_red("DG-HOOK-WALK-BOUND", {
            ("tools/hooks/a.py", 5),
            ("tools/hooks/b.py", 4), ("tools/hooks/b.py", 7), ("tools/hooks/b.py", 9),
            ("tools/hooks/b.py", 11), ("tools/hooks/b.py", 13), ("tools/hooks/b.py", 15),
            ("tools/session-checkpoint.py", 2),
            ("tools/hooks/c.ps1", 1), ("tools/hooks/c.ps1", 2), ("tools/hooks/c.ps1", 3), ("tools/hooks/c.ps1", 5)})

    def test_hook_walk_bound_green_passes(self) -> None:
        self._assert_green("DG-HOOK-WALK-BOUND")

    def test_hook_walk_bound_allowlist_is_keyed_by_path_and_function(self) -> None:
        path, func, _why = HOOK_WALK_ALLOW[0]
        walk = f"import os\ndef {func}(a):\n    return [r for r, _d, _f in os.walk(a)]\n"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.assertEqual(check_hook_walk_bound(root, _write_tree(root, {path: walk})), [])
            self.assertEqual(len(check_hook_walk_bound(root, _write_tree(root, {"tools/hooks/other.py": walk}))), 1)
            renamed = walk.replace(func, func + "_2")
            self.assertEqual(len(check_hook_walk_bound(root, _write_tree(root, {path: renamed}))), 1)
            # A second walk at module level in the allowlisted file is not covered by the function entry.
            both = walk + "TOP = list(os.walk('.'))\n"
            self.assertEqual(len(check_hook_walk_bound(root, _write_tree(root, {path: both}))), 1)

    def test_red_mutation_verdict_red_fails(self) -> None:
        self._assert_red("DG-RED-MUTATION-VERDICT", {(RED_MUTATION_CORPUS, 1), (RED_MUTATION_CORPUS, 2)})

    def test_red_mutation_verdict_green_passes(self) -> None:
        self._assert_green("DG-RED-MUTATION-VERDICT")

    def test_red_mutation_verdict_malformed_corpus_is_could_not_check(self) -> None:
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for text in ("{not json", json.dumps({"cases": []}),
                         json.dumps({"cases": [{"kind": "verdict", "expect": "PASS"}]})):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: text})
                with self.assertRaises(CouldNotCheck, msg=text):
                    run_guard(guard, root, rels)

    def test_red_mutation_verdict_empty_selection_is_could_not_check(self) -> None:
        # A deleted or renamed corpus selects no file; the guard must refuse to answer, not return [].
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with self.assertRaises(CouldNotCheck):
                run_guard(guard, root, [])
            subprocess.run(["git", "init", "-q", str(root)], check=True)
            (root / "unrelated.txt").write_text("x", encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", "unrelated.txt"], check=True)
            with self.assertRaises(CouldNotCheck):
                run_guard(guard, root)

    def test_red_mutation_verdict_null_or_non_string_fields_are_could_not_check(self) -> None:
        # A corpus case with `output: null` or a non-string expected_assertion is a malformed
        # corpus (CouldNotCheck), never an AttributeError out of the checker.
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        good = {"kind": "verdict", "output": "Ran 1 test\n\nOK\n", "expected_assertion": "a.py:1", "expect": "REFUSED"}
        bad = [{**good, "output": None}, {**good, "output": 7}, {**good, "expected_assertion": None},
               {**good, "expected_assertion": ["a.py:1"]}, {**good, "expect": "MAYBE"}, {**good, "expect": None}]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case in bad:
                rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": [case]})})
                with self.assertRaises(CouldNotCheck, msg=repr(case)):
                    run_guard(guard, root, rels)

    def test_red_mutation_verdict_probe_window_must_be_a_list_of_two_bounds(self) -> None:
        # r7 adversary advisory A3: an object (its KEYS became the bounds) or a string ('12') used to read as a window.
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        good = {"kind": "probe", "expect": "PASS", "bug_value": 0, "fix_value": 1, "window": [1, 100]}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for window in ({"1": 100, "2": 200}, "12", [1], [1, 2, 3], None):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": [{**good, "window": window}]})})
                with self.assertRaises(CouldNotCheck, msg=repr(window)):
                    run_guard(guard, root, rels)


    # ---- r8: the PR #705 readings in every fixture are the MEASURED ones (sol r7 blocker; opus RMV-GUARD-FIXTURE-705-READING-1)
    # powershell.exe 5.1.19041.6456, sol r1 (PR comment 6680026607): the Int32 overload reads 2 for the 2.2 s probe and 3 for
    # the 2.8 s probe; the double overload reads the probe itself. "display-rounded" is the shape the bus trap records (the
    # test rounded both readings to 3). Matched in this order, so "2.8s-raw" is not read as the rounded shape.
    PR705_READINGS = (("2.2s", (2, 2.2, [2.0, 2.5], "REFUSED")),
                      ("2.8s-raw", (3, 2.8, [2.7, 2.9], "PASS")),
                      ("rounds-to-3", (3, 3, [3, 3], "REFUSED")),
                      ("display-rounded", (3, 3, [3, 3], "REFUSED")))

    def _pr705_probes(self) -> list[tuple[str, dict]]:
        corpora = [("live corpus", (REPO_ROOT / RED_MUTATION_CORPUS).read_text(encoding="utf-8"), True)]
        for side in ("red", "green"):
            corpora.append((f"{side} fixture", FIXTURES["DG-RED-MUTATION-VERDICT"][side][RED_MUTATION_CORPUS], side != "red"))
        found = []
        for where, text, judge_expect in corpora:
            for case in json.loads(text)["cases"]:
                if case["kind"] == "probe" and "705" in case["id"]:
                    found.append((where, case, judge_expect))
        return found

    def test_pr705_fixture_readings_are_the_measured_ones(self) -> None:
        probes = self._pr705_probes()
        self.assertGreaterEqual(len(probes), 5, "the live corpus and both fixtures hold PR #705 probes")
        seen = set()
        for where, case, judge_expect in probes:
            want = next((v for key, v in self.PR705_READINGS if key in case["id"]), None)
            self.assertIsNotNone(want, f"{where}: {case['id']} is a PR #705 probe with no measured reading to pin it to")
            bug, fix, window, expect = want
            self.assertEqual((case["bug_value"], case["fix_value"], case["window"]), (bug, fix, window), f"{where}: {case['id']}")
            if judge_expect:  # the RED fixture records a WRONG answer on purpose, but never a wrong reading
                self.assertEqual(case["expect"], expect, f"{where}: {case['id']}")
            seen.add((where, bug, fix))
        # the GREEN fixture keeps one separating PASS probe and the 2.2 s REFUSED probe, so both outcomes are covered
        green = {c["id"]: c["expect"] for w, c, _j in probes if w == "green fixture"}
        self.assertEqual(sorted(green.values()), ["PASS", "REFUSED", "REFUSED"], green)

    def test_pr705_2_2_probe_is_refused_by_the_checker_on_the_measured_readings(self) -> None:
        ok, reason = red_mutation_verdict.probe_discriminates(2, 2.2, (2.0, 2.5))
        self.assertFalse(ok, reason)
        self.assertTrue(red_mutation_verdict.probe_discriminates(3, 2.8, (2.7, 2.9))[0])

    # ---- r8 R7-T1: a REFUSED case is pinned to the reason it was written for ------------------------------------
    def test_red_mutation_verdict_refused_case_is_pinned_to_its_reason(self) -> None:
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        # refused, but NOT because the run is green: its summary lists no PASSED line for the pass the runner counts
        text = "=== short test summary info ===\nFAILED t.py::test_x - assert False\n=== 1 failed, 1 passed in 0.1s ===\n"
        wrong = {"id": "wrong-reason", "kind": "verdict", "expect": "REFUSED", "code": "final-green",
                 "output": text, "expected_assertion": "other.py::test_x"}
        right = {**wrong, "id": "right-reason", "code": "cnc-short-summary"}
        others = [{"id": "p", "kind": "verdict", "expect": "PASS", "expected_assertion": "t.py::test_x",
                   "output": "=== short test summary info ===\nFAILED t.py::test_x - assert False\n=== 1 failed in 0.1s ===\n"},
                  {"id": "q", "kind": "probe", "expect": "PASS", "bug_value": 0, "fix_value": 1, "window": [1, 1]},
                  {"id": "r", "kind": "probe", "expect": "REFUSED", "code": "probe-both-inside", "bug_value": 1, "fix_value": 1, "window": [1, 1]}]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": others + [right]})})
            self.assertEqual(run_guard(guard, root, rels), [])
            rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": others + [wrong]})})
            found = run_guard(guard, root, rels)
            self.assertEqual(len(found), 1, found)
            self.assertIn("wrong-reason", found[0].detail)
            self.assertIn("code", found[0].detail)

    # ---- r10 R8-T1 (Dot 6706642324): only the PRIMARY refusal satisfies a recorded reason ---------------------------
    _R8T1_MALFORMED = ("=== short test summary info ===\nFAILED t.py::test_x - assert False\n"
                       "=== 1 failed, 1 passed in 0.1s ===\n")  # the runner counts a pass this summary never lists
    _R8T1_VALID = ("=== short test summary info ===\nPASSED t.py::test_ok\nFAILED t.py::test_x - assert False\n"
                   "=== 1 failed, 1 passed in 0.1s ===\n")  # the same run, with the PASSED line -rA prints

    def _r8t1_corpus(self, case: dict) -> str:
        others = [{"id": "p", "kind": "verdict", "expect": "PASS", "expected_assertion": "t.py::test_x",
                   "output": "=== short test summary info ===\nFAILED t.py::test_x - assert False\n=== 1 failed in 0.1s ===\n"},
                  {"id": "q", "kind": "probe", "expect": "PASS", "bug_value": 0, "fix_value": 1, "window": [1, 1]},
                  {"id": "r", "kind": "probe", "expect": "REFUSED", "code": "probe-both-inside", "bug_value": 1, "fix_value": 1, "window": [1, 1]}]
        return json.dumps({"cases": others + [case]})

    def test_semantic_reason_in_also_does_not_mask_summary_refusal(self) -> None:
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        semantic, fmt_code = "not-at", "cnc-short-summary"
        # (a) MALFORMED: the primary result is the format refusal; the semantic reason is only in the `; also:` text
        malformed = {"id": "r8t1-malformed-semantic", "kind": "verdict", "expect": "REFUSED", "code": semantic,
                     "output": self._R8T1_MALFORMED, "expected_assertion": "other.py::test_x"}
        # (b) VALID-PASSED semantic twin: well formed, so the semantic refusal IS the primary result
        valid = {**malformed, "id": "r8t1-valid-passed-semantic", "output": self._R8T1_VALID}
        # (c) FORMAT-NEGATIVE CONTROL (explicitly labeled): malformed, and its recorded reason IS the format refusal
        fmt = {**malformed, "id": "r8t1-format-negative-control", "code": fmt_code}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {RED_MUTATION_CORPUS: self._r8t1_corpus(malformed)})
            found = run_guard(guard, root, rels)
            self.assertEqual(len(found), 1, found)
            self.assertIn("r8t1-malformed-semantic", found[0].detail)
            self.assertIn("primary", found[0].detail)
            self.assertIn("COULD-NOT-CHECK (short-summary line", found[0].detail)  # the primary refusal is named
            for ok in (valid, fmt):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: self._r8t1_corpus(ok)})
                self.assertEqual(run_guard(guard, root, rels), [], ok["id"])
        # the twin's primary is the semantic refusal itself; the control's primary is the format refusal and nothing else
        self.assertEqual(red_mutation_verdict.classify(self._R8T1_VALID, "other.py::test_x").also, ())
        got = red_mutation_verdict.classify(self._R8T1_MALFORMED, "other.py::test_x")
        self.assertTrue(got.reason.startswith("COULD-NOT-CHECK (short-summary line"), got)
        self.assertEqual(got.code, fmt_code)  # the code is the PRIMARY reason's; the diagnostic carries none
        self.assertTrue(any("the run is red but not at" in a for a in got.also), got)
        self.assertEqual(red_mutation_verdict.classify(self._R8T1_VALID, "other.py::test_x").code, semantic)

    def test_red_mutation_verdict_reason_quoted_from_the_case_input_does_not_count(self) -> None:
        # adversary pass 2 A2 (07087c00): the primary reason quotes the expected id, so "the run is green" recorded as
        # the reason matched the quote of an expected id spelled "the run is green". Since r11 a case records a CODE:
        # an expected id spelled like a reason changes nothing, and a quoted text is not a code at all.
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        out = "=== short test summary info ===\nFAILED t.py::test_x - assert False\n=== 1 failed in 0.1s ===\n"
        bad = {"id": "bad", "kind": "verdict", "expect": "REFUSED", "code": "final-green", "output": out,
               "expected_assertion": "the run is green"}
        spanning = {**bad, "id": "spanning", "code": "green", "expected_assertion": "the run is"}
        good = {**bad, "id": "good", "code": "not-at", "expected_assertion": "other.py::test_x"}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case in (bad, spanning):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: self._r8t1_corpus(case)})
                found = run_guard(guard, root, rels)
                self.assertEqual(len(found), 1, (case["id"], found))
                self.assertIn(case["id"], found[0].detail)
            for quoted in ({**good, "id": "quoted", "code": "t.py::test_x"},
                           {**good, "id": "old-text-pin", "reason": "the run is red but not at"}):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: self._r8t1_corpus(quoted)})
                with self.assertRaises(CouldNotCheck, msg=quoted["id"]):
                    run_guard(guard, root, rels)
            rels = _write_tree(root, {RED_MUTATION_CORPUS: self._r8t1_corpus(good)})
            self.assertEqual(run_guard(guard, root, rels), [])

    def test_red_mutation_verdict_reason_quoted_through_repr_does_not_count(self) -> None:
        # r11, r10 adversary A2 (e2d9dc08): a reason quoting the input through repr() (`'MissingDependency'`) or an
        # escaped node (`t.py::test\\tx`) is not a substring of the raw input, so the old raw-input check let it satisfy
        # the case. The guard compares the checker's reason CODE now, never rendered text: neither witness is accepted.
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        green = json.loads(FIXTURES["DG-RED-MUTATION-VERDICT"]["green"][RED_MUTATION_CORPUS])["cases"]
        repr_case = {"id": "quoted-input", "kind": "verdict", "expect": "REFUSED", "reason": "'MissingDependency'",
                     "output": "=== short test summary info ===\nFAILED t.py::test_x - MissingDependency: boom\n"
                               "=== 1 failed in 0.1s ===\n", "expected_assertion": "other"}
        escaped = {**repr_case, "id": "escaped-node", "reason": "'t.py::test\\tx'",
                   "output": "=== short test summary info ===\nFAILED t.py::test\tx - assert False\n=== 1 failed in 0.1s ===\n"}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case in (repr_case, escaped, {**repr_case, "code": "'MissingDependency'"},
                         {**escaped, "code": "'t.py::test\\tx'"}):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": green + [case]})})
                try:
                    found = run_guard(guard, root, rels)
                except CouldNotCheck:
                    continue  # a case recording no known code is a malformed corpus: refused, never accepted
                self.assertTrue(found, (case, "the guard accepted a reason quoted from the case's own input"))

    def test_red_mutation_verdict_live_corpus_reasons_are_primary(self) -> None:
        # every REFUSED case in the tracked corpus is refused FOR its recorded reason: the reason is in the primary
        # refusal, never only in an `; also:` diagnostic (r10 R8-T1: case ut-red-names-no-assertion was)
        cases = json.loads((Path(__file__).resolve().parents[2] / RED_MUTATION_CORPUS).read_text(encoding="utf-8"),
                           parse_float=str)["cases"]
        for case in cases:
            if case["kind"] == "verdict" and case["expect"] == red_mutation_verdict.REFUSED:
                got = red_mutation_verdict.classify(case["output"], case["expected_assertion"])
                self.assertEqual(case["code"], got.code, case["id"])  # r11: the PRIMARY reason's code

    def test_red_mutation_verdict_refused_case_without_a_reason_is_could_not_check(self) -> None:
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        base = {"id": "x", "kind": "verdict", "expect": "REFUSED", "output": "Ran 1 test\n\nOK\n", "expected_assertion": "a.py:1"}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for case in (base, {**base, "code": ""}, {**base, "code": None}, {**base, "code": ["final-green"]},
                         {**base, "code": "the run is green"}, {**base, "reason": "the run is green"},
                         {**base, "code": "final-green", "reason": "the run is green"},
                         {**base, "kind": "probe", "bug_value": 1, "fix_value": 1, "window": [1, 1]}):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: json.dumps({"cases": [case]})})
                with self.assertRaises(CouldNotCheck, msg=repr(case)):
                    run_guard(guard, root, rels)

    def test_red_mutation_verdict_corpus_number_spelling_is_not_lost_by_json(self) -> None:
        # adversary r5 pass 9 A2: json.loads turns 1e-400 into 0.0 and 1e400 into inf before the checker sees them,
        # so a probe recorded as PASS on a number no float can hold used to satisfy the guard.
        guard = GUARDS["DG-RED-MUTATION-VERDICT"]
        verdicts = [{"kind": "verdict", "expect": "REFUSED", "code": "final-green", "output": "Ran 1 test\n\nOK\n",
                     "expected_assertion": "a.py:1"},
                    {"kind": "verdict", "expect": "PASS", "expected_assertion": "t.py::test_x",
                     "output": "=== short test summary info ===\nFAILED t.py::test_x - assert False\n=== 1 failed in 0.1s ===\n"}]
        refused = {"kind": "probe", "expect": "REFUSED", "code": "probe-both-inside", "bug_value": 1, "fix_value": 1, "window": [1, 1]}

        def corpus(spelled_probe: str) -> str:
            return json.dumps({"cases": verdicts + [refused]})[:-2] + ", " + spelled_probe + "]}"

        control = '{"kind": "probe", "expect": "PASS", "bug_value": 0, "fix_value": 1, "window": [1, 1]}'
        underflow = '{"kind": "probe", "expect": "PASS", "bug_value": 1, "fix_value": 1e-400, "window": [0, 0]}'
        overflow = '{"kind": "probe", "expect": "PASS", "bug_value": 0, "fix_value": 1, "window": [1, 1e400]}'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {RED_MUTATION_CORPUS: corpus(control)})
            self.assertEqual(run_guard(guard, root, rels), [])  # a clean PASS probe is still accepted
            for spelled in (underflow, overflow):
                rels = _write_tree(root, {RED_MUTATION_CORPUS: corpus(spelled)})
                self.assertTrue(run_guard(guard, root, rels), spelled)

    def test_ps_one_trap_red_fails(self) -> None:
        self._assert_red("PS-ONE-TRAP", {("a.ps1", 3), ("b.ps1", 3), ("c.ps1", 4),
                                          ("d.ps1", 3), ("e.ps1", 4), ("e.ps1", 8),
                                          ("f.ps1", 2), ("g.ps1", 2), ("h.ps1", 2),
                                          ("i.ps1", 3), ("j.ps1", 3), ("k.ps1", 3), ("l.ps1", 5)})

    def test_ps_one_trap_green_passes(self) -> None:
        self._assert_green("PS-ONE-TRAP")

    def test_unparseable_powershell_is_could_not_check_not_a_pass(self) -> None:
        guard = GUARDS["DG-PS-NULL-COMPARE"]
        self.require(guard)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rels = _write_tree(root, {"bad.ps1": "if ($x -eq $null {\n"})
            with self.assertRaises(CouldNotCheck):
                run_guard(guard, root, rels)


class LiveTreeTests(_PwshMixin, unittest.TestCase):
    """Every guard is green on the tracked tree at HEAD."""

    def _live(self, guard_id: str) -> list[Violation]:
        guard = GUARDS[guard_id]
        self.require(guard)
        if guard_id not in _LIVE:
            start = time.monotonic()
            found = run_guard(guard, REPO_ROOT)
            _LIVE[guard_id] = (found, time.monotonic() - start)
        return _LIVE[guard_id][0]

    def _assert_live_green(self, guard_id: str) -> None:
        found = self._live(guard_id)
        self.assertEqual(found, [], "\n".join(v.render() for v in found))

    def test_live_tree_has_files_for_every_guard(self) -> None:
        tracked = tracked_files(REPO_ROOT)
        for g in REGISTRY:
            self.assertTrue(any(g.selects(p) for p in tracked), f"{g.id} selects no tracked file")

    def test_live_tree_ps_null_compare(self) -> None:
        self._assert_live_green("DG-PS-NULL-COMPARE")

    def test_live_tree_hook_event(self) -> None:
        self._assert_live_green("DG-HOOK-EVENT")

    def test_live_tree_ps_one_trap(self) -> None:
        self._assert_live_green("PS-ONE-TRAP")

    def test_live_tree_git_pathlist(self) -> None:
        self._assert_live_green("DG-GIT-PATHLIST")

    def test_live_tree_hook_walk_bound(self) -> None:
        self._assert_live_green("DG-HOOK-WALK-BOUND")

    def test_live_tree_red_mutation_verdict(self) -> None:
        # The live input is the tracked corpus; saved mutation runs sit in untracked run dirs (see NON-PROMISES).
        self._assert_live_green("DG-RED-MUTATION-VERDICT")

    def test_hook_walk_allowlist_has_no_stale_entries(self) -> None:
        rels = [p for p in tracked_files(REPO_ROOT) if is_hook_walk_scanned(p)]
        raw = scan_hook_walks(REPO_ROOT, rels)
        stale = [f"{path}: {func}" for path, func, _why in HOOK_WALK_ALLOW
                 if not any(v.path == path and f == func for v, f in raw)]
        self.assertEqual(stale, [], "allowlist entries that match no walk; remove them")

    def test_git_pathlist_allowlist_has_no_stale_entries(self) -> None:
        self.require(GUARDS["DG-GIT-PATHLIST"])
        rels = [p for p in tracked_files(REPO_ROOT) if is_git_pathlist_scanned(p)]
        raw = scan_git_pathlist(REPO_ROOT, rels)
        stale = [f"{path}: {needle}" for path, needle, _why in GIT_PATHLIST_ALLOW
                 if not any(v.path == path and needle in source for v, source in raw)]
        self.assertEqual(stale, [], "allowlist entries that match no call site; remove them")


if __name__ == "__main__":
    unittest.main()
