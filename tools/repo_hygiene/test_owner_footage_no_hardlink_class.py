"""OWNER-FOOTAGE-NO-HARDLINK-1: no tracked tool creates a hard link, and nothing that handles owner
footage can truncate or write through a name of it.

THE CLASS. A hard link is a second, equal NAME of a file's bytes. Any tool that deletes, sweeps or
truncates a path it believes is job scratch -- a recursive scratch delete, a partial-file cleanup, a
lane scratch sweep, a write through a leftover link -- can therefore destroy the owner's footage
through it. PR #200 and PR #203 each narrowed a check ("delete the link only while the link count is
at least two") and four review rounds kept finding the same class in a new place, because the
mechanism -- a hard link to owner footage -- was still there to be found.

THE RULING (hub, 2026-09-30). NO CODE PATH MAY CREATE A HARD LINK TO OWNER FOOTAGE. The app still gets
one job-private directory of neutral names, but each entry is a file symbolic link to the original
where the venue can create one, else a verified byte copy; the originals are pinned read-only for the
run; and every delete of a name this repository made goes through an identity check on the deleting
handle (Remove-AttrCudaFileById). This file is the static guard for the first two clauses:

  1. NO HARD-LINK CREATION ANYWHERE UNDER tools/. Any spelling -- CreateHardLink, New-Item
     -ItemType HardLink, fsutil hardlink create, mklink /H, os.link, Path.hardlink_to / link_to --
     in any tracked non-test source fails this test unless it is one of the named exceptions below,
     which carry the reason it cannot reach footage. Test files are exempt (a test needs a hard link
     to reproduce the hostile state on a synthetic folder); this file's own scan of them is not
     needed because a test never ships to a venue.
  2. NO WRITE, TRUNCATE OR APPEND THROUGH A NAME OF OWNER FOOTAGE. Every source that can reach an
     owner original, a view entry or a staged copy is scanned for each primitive that can write or
     truncate a file (FileMode.Create / Truncate / OpenOrCreate / Append, FileAccess.Write /
     ReadWrite, File.WriteAll* / AppendAll* / Create / Replace, Set-Content, Out-File, Add-Content,
     Clear-Content, Copy-Item -Force, New-Item -Force, and their aliases), and a hit fails unless
     it is one of the named exceptions. An exception is an exact source line with the reason its
     target cannot be an owner original or a view entry; a changed or added line is a failure until
     reviewed and listed, and an exception that matches nothing is a failure too.

The delete / rename class is pinned separately, for the same sources, by the I/O inventory
(test_attr3_footage_io_inventory.py), and the identity-checked delete itself is exercised on real
NTFS by test_owner_footage_identity_delete.py.
"""

from __future__ import annotations

import ast
import json
import re
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "tools"
BACHELOR = TOOLS / "profiling" / "bachelor"
THIS_FILE = Path(__file__).resolve()

# ---- 1. hard-link creation --------------------------------------------------------------------

SCANNED_SUFFIXES = {
    ".ps1", ".psm1", ".py", ".cs", ".cmd", ".bat", ".sh", ".js", ".mjs", ".yml", ".yaml",
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hpp",
}

HARD_LINK_TEXT_PATTERNS = (
    r"\bCreateHardLink\w*",
    # -ItemType and every unambiguous prefix PowerShell binds to it (-I, -It, -Ite, -Item, -ItemT ...), plus the
    # -Type alias and its prefixes (-T, -Ty, -Typ).
    r"-(?:I(?:t(?:e(?:m(?:T(?:y(?:p(?:e)?)?)?)?)?)?)?|T(?:y(?:p(?:e)?)?)?)\s*:?\s*['\"]?HardLink\b",
    r"['\"]HardLink['\"]",
    r"\bcreate_hard_link\b",
    r"\bfs\.link(?:Sync)?\b",
    r"\bcp\s+(?:-\w*\s+)*-\w*l\w*\b",
    r"(?<![\w$.\-])ln\s+(?!-\w*s)[\w./\"'$~-]+\s+[\w./\"'$~-]+",
    r"\bNew-HardLink\b",
    r"\bfsutil(?:\.exe)?\s+hardlink\b",
    r"\bmklink(?:\.exe)?\s+/[hH]\b",
    r"\bFileLinkInformation\b",
    r"\bNtSetInformationFile\b",
)
HARD_LINK_TEXT_RE = re.compile("|".join(f"(?:{p})" for p in HARD_LINK_TEXT_PATTERNS), re.IGNORECASE)
HARD_LINK_PY_ATTRIBUTES = {"link", "hardlink_to", "link_to", "CreateHardLink", "CreateHardLinkW"}

# (repo-relative path) -> why the hard link it creates can never be a name of owner footage.
HARD_LINK_ALLOWED = {
    "tools/coordination/record_workstream_completion.py":
        "atomic no-overwrite publish of a workstream-completion record: os.link(temporary, output) links a "
        "temp file THIS call just created (mkstemp, beside the output, holding only the record's own JSON) "
        "onto the output name, then the temp name is unlinked. It operates only on the ledger record under "
        ".claude-state; it never reads, names or is handed a footage path.",
    "tools/release/windows_cuda_dll_package.py":
        "release-packaging validator. The only hit is the text of SYSTEM_IMPORT_BASELINE, a table of "
        "Windows API NAMES that the MSVC runtime redistributables import (msvcp140.dll imports kernel32's "
        "CreateHardLinkW for std::filesystem::create_hard_link), read as data to judge a DLL's imports. "
        "It calls nothing, creates no link and is never handed a footage path; "
        "test_the_cuda_package_validator_names_the_api_only_inside_its_symbol_table pins that.",
    "tools/coordination/hub/watch-pr-asks.ps1":
        "reads LinkType to refuse a hard-linked state file; creates no link and never touches owner footage. "
        "The only hit is Test-StateHardLinked's `(Get-Item ...).LinkType -eq 'HardLink'` comparison on the "
        "watcher's own JSON state file; "
        "test_the_pr_ask_watcher_only_reads_link_type pins that.",
}

# watch-pr-asks.ps1 may only COMPARE its own state file's LinkType to 'HardLink'; any other hit in that file is a
# creation, and a read of any other path is not what the allowance covers (adversary r8 A9).
LINK_TYPE_READ_RE = re.compile(r"\(Get-Item\s+-LiteralPath\s+\$stateFull\s+-Force\)\.LinkType\s+-eq\s+'HardLink'\)")

# Adversary r8 A10: the read must also MEAN the state file. The function holding it is pinned verbatim, and
# $stateFull may be bound only by its two unindented script-scope assignments, so no function, loop or
# -*Variable parameter rebinds it to another path before the read.
WATCHER_LINK_TYPE_FUNCTION = (
    "function Test-StateHardLinked {",
    "try { return [bool]((Test-Path -LiteralPath $stateFull -PathType Leaf) -and (Get-Item -LiteralPath $stateFull "
    "-Force).LinkType -eq 'HardLink') } catch { return $true }",
    "}",
)
WATCHER_STATE_ASSIGNMENTS = (
    "$stateFull = Get-PlainFullPath $StateFile",
    "$stateFull = Resolve-RealPath $stateFull",
)
STATE_FULL_BINDING_RE = re.compile(
    r"\$(?:script:|global:|local:|private:)?stateFull\b\s*(?:[-+*/%]|\?\?)?=(?!=)"
    r"|\bforeach\s*\(\s*\$stateFull\b"
    r"|\b(?:Set|New)-Variable\b[^\n]*\bstateFull\b"
    r"|-(?:Out|Pipeline|Error|Warning|Information)Variable\s*:?\s*['\"]?stateFull\b"
    r"|\[ref\]\s*\$stateFull\b"
    # (parameter lists and tuple assignments span brackets and lines: _state_full_list_binding_lines reads those)
    # sol r8 hardening (r11): a variable cmdlet or its alias can bind any name (computed, splatted), so the watcher
    # may use none of them; a common -*Variable parameter (any abbreviation or alias) must name a literal other
    # than stateFull; the braced, variable: provider and PSVariable API spellings are bindings too.
    r"|(?<![\w$-])(?:Set-Variable|New-Variable|Clear-Variable|Remove-Variable|sv|nv|set|clv|rv)(?![\w-])"
    r"|-(?:ov|pv|ev|wv|iv|(?:Out|Pipeline|Error|Warning|Information)V\w*)\b"
    r"(?!\s*:?\s*(['\"]?)\+?(?!stateFull\b)[A-Za-z_]\w*\1(?=[\s;)}|]|$))"
    r"|\$\{(?:\w+:)?stateFull\}"
    r"|\bvariable:\\?stateFull\b"
    r"|\bPSVariable\b",
    re.IGNORECASE,
)


_PARAMETER_LIST_RE = re.compile(r"\bparam\s*\(|\b(?:function|filter)\s+[\w:.\\-]+\s*\(", re.IGNORECASE)
_STATE_FULL_NAME_RE = re.compile(r"\$(?:\w+:)?stateFull\b", re.IGNORECASE)
_TYPE = r"(?:\[(?:[^\[\]]|\[[^\[\]]*\])*\]\s*)*"
# a statement that assigns a LIST of targets (or a parenthesized one) with $stateFull anywhere in it
_STATE_FULL_TUPLE_RE = re.compile(
    r"(?:^|[;{|])[ \t]*\(?\s*(?:" + _TYPE + r"\$[\w:]+\s*,\s*)*" + _TYPE + r"(\$(?:\w+:)?stateFull)\b"
    r"(?:\s*,\s*" + _TYPE + r"\$[\w:]+)*\s*\)?\s*(?:[-+*/%]|\?\?)?=(?!=)",
    re.IGNORECASE | re.MULTILINE,
)


def _state_full_list_binding_lines(code: list[str]) -> set[int]:
    """The line numbers where $stateFull is bound by a parameter list (function, filter or param) or by a list assignment."""
    text = "\n".join(line or "" for line in code)
    offsets = [match.start(1) for match in _STATE_FULL_TUPLE_RE.finditer(text)]
    for opening in _PARAMETER_LIST_RE.finditer(text):
        depth, quote, position = 1, "", opening.end()
        while position < len(text) and depth:
            char = text[position]
            if quote:
                if char == "`" and quote == '"':
                    position += 1
                elif char == quote:
                    quote = ""
            elif char in "'\"":
                quote = char
            elif char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
            position += 1
        offsets += [opening.end() + match.start() for match in _STATE_FULL_NAME_RE.finditer(text[opening.end():position])]
    return {text.count("\n", 0, offset) + 1 for offset in offsets}


def watcher_link_type_pin_violations(text: str) -> list[str]:
    """Why the watcher's one hard-link hit is not the read of its own state file ([] when it is)."""
    raw = text.splitlines()
    code = _strip_hash_comments(text)
    found = []
    hits = [(number, line) for number, line in _join_backtick_continuations(code) if line and HARD_LINK_TEXT_RE.search(line)]
    if len(hits) != 1:
        found.append(f"expected exactly one hard-link hit, got {hits}")
    for number, line in hits:
        if not LINK_TYPE_READ_RE.search(line) or HARD_LINK_TEXT_RE.search(LINK_TYPE_READ_RE.sub(")", line)):
            found.append(f"line {number} is not only the state file's LinkType read: {line}")
        if tuple(code[number - 2: number + 1]) != WATCHER_LINK_TYPE_FUNCTION:
            found.append(f"line {number} is not the verbatim body of Test-StateHardLinked")
    listed = _state_full_list_binding_lines(code)
    bindings = [(number, code[number - 1], raw[number - 1]) for number in range(1, len(code) + 1)
                if code[number - 1] and (number in listed or STATE_FULL_BINDING_RE.search(code[number - 1]))]
    for number, line, physical in bindings:
        if line not in WATCHER_STATE_ASSIGNMENTS or physical != physical.lstrip():
            found.append(f"line {number} binds $stateFull outside its two script-scope assignments: {physical}")
    if sorted(line for _, line, _ in bindings) != sorted(WATCHER_STATE_ASSIGNMENTS):
        found.append(f"expected the two script-scope $stateFull assignments, got {[line for _, line, _ in bindings]}")
    return found


def _strip_hash_comments(text: str) -> list[str]:
    """Source lines with '#' comments (quotes respected) and <# #> blocks removed, numbering kept."""
    text = re.sub(r"<#.*?#>", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.DOTALL)
    out = []
    for line in text.splitlines():
        quote = None
        cut = len(line)
        for index, char in enumerate(line):
            if quote:
                if char == quote:
                    quote = None
            elif char in ("'", '"'):
                quote = char
            elif char == "#":
                cut = index
                break
        out.append(line[:cut].strip())
    return out


def _join_backtick_continuations(lines: list[str]) -> list[tuple[int, str]]:
    """(first line number, statement) with PowerShell backtick continuations joined onto their first line."""
    joined: list[tuple[int, str]] = []
    pending: tuple[int, str] | None = None
    for number, line in enumerate(lines, start=1):
        if pending is not None:
            first, text = pending
            text = text.rstrip("`").rstrip() + " " + line
            if line.endswith("`"):
                pending = (first, text)
            else:
                joined.append((first, text))
                pending = None
            continue
        if line.endswith("`"):
            pending = (number, line)
        else:
            joined.append((number, line))
    if pending is not None:
        joined.append(pending)
    return joined


def _is_test_source(path: Path) -> bool:
    return path.name.startswith("test_") or "tests" in path.relative_to(ROOT).parts


HARD_LINK_SCAN_ROOTS = (TOOLS, ROOT / "platform", ROOT / "src", ROOT / ".github")


def _tool_sources() -> list[Path]:
    found = []
    for scan_root in HARD_LINK_SCAN_ROOTS:
        if not scan_root.is_dir():
            continue
        for path in sorted(scan_root.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in SCANNED_SUFFIXES:
                continue
            if {"__pycache__", "node_modules", ".git", "third_party", "3rdparty"} & set(path.parts):
                continue
            if path.resolve() == THIS_FILE or _is_test_source(path):
                continue
            found.append(path)
    return found


def _subscript_slice_value(node: ast.Subscript):
    sl = node.slice
    return sl.value if isinstance(sl, ast.Index) else sl


def _python_hard_link_hits(text: str) -> list[tuple[int, str]] | None:
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return None
    hits: list[tuple[int, str]] = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Call):
            func = node.func
            name = func.attr if isinstance(func, ast.Attribute) else func.id if isinstance(func, ast.Name) else ""
            if name in HARD_LINK_PY_ATTRIBUTES:
                hits.append((node.lineno, ast.unparse(node)))
            # getattr(os, "link") and friends
            if name == "getattr" and any(
                    isinstance(arg, ast.Constant) and arg.value in HARD_LINK_PY_ATTRIBUTES for arg in node.args):
                hits.append((node.lineno, ast.unparse(node)))
        if isinstance(node, ast.Subscript):
            sl = _subscript_slice_value(node)
            if isinstance(sl, ast.Constant) and sl.value in HARD_LINK_PY_ATTRIBUTES:
                hits.append((node.lineno, ast.unparse(node)))
        # `os.link` passed as a reference (shutil.copytree(copy_function=os.link))
        if (isinstance(node, ast.Attribute) and node.attr in HARD_LINK_PY_ATTRIBUTES
                and isinstance(node.value, ast.Name) and node.value.id in {"os", "pathlib", "ctypes", "kernel32"}):
            hits.append((node.lineno, ast.unparse(node)))
        # mklink /H split across argv list elements
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and node.value.lower() == "/h":
            hits.append((node.lineno, repr(node.value)))
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and HARD_LINK_TEXT_RE.search(node.value):
            hits.append((node.lineno, node.value.strip()[:120]))
    return sorted(set(hits))


def _check_cuda_validator_hardlink_pin(source: str) -> None:
    tree = ast.parse(source)
    primitives = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Attribute) and node.attr in HARD_LINK_PY_ATTRIBUTES:
            primitives.append(node.lineno)
        if isinstance(node, ast.Name) and node.id in HARD_LINK_PY_ATTRIBUTES:
            primitives.append(node.lineno)
        if isinstance(node, ast.Call) and any(
                isinstance(arg, ast.Constant) and arg.value in HARD_LINK_PY_ATTRIBUTES for arg in node.args):
            primitives.append(node.lineno)
        if isinstance(node, ast.Subscript):
            sl = _subscript_slice_value(node)
            if isinstance(sl, ast.Constant) and sl.value in HARD_LINK_PY_ATTRIBUTES:
                primitives.append(node.lineno)
    if primitives:
        raise AssertionError(f"the validator must not call or reference a link primitive: lines {primitives}")

    baseline_values = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == "SYSTEM_IMPORT_BASELINE" for t in node.targets):
            baseline_values.append(node.value)
        elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name) and node.target.id == "SYSTEM_IMPORT_BASELINE":
            if node.value is not None:
                baseline_values.append(node.value)
    if len(baseline_values) != 1:
        raise AssertionError(f"expected exactly one SYSTEM_IMPORT_BASELINE assignment, got {len(baseline_values)}")

    table_lines = {
        node.lineno for node in ast.walk(baseline_values[0])
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and HARD_LINK_TEXT_RE.search(node.value)
    }
    if len(table_lines) != 1:
        raise AssertionError(f"expected exactly one hard-link string inside SYSTEM_IMPORT_BASELINE, got {sorted(table_lines)}")

    other_string_hits = sorted({
        node.lineno for node in ast.walk(tree)
        if isinstance(node, ast.Constant) and isinstance(node.value, str)
        and HARD_LINK_TEXT_RE.search(node.value) and node.lineno not in table_lines
    })
    if other_string_hits:
        raise AssertionError(f"unexpected hard-link text constant outside SYSTEM_IMPORT_BASELINE: lines {other_string_hits}")

    hits = _python_hard_link_hits(source)
    assert hits is not None
    hit_lines = {number for number, _ in hits}
    if hit_lines != table_lines:
        raise AssertionError(f"hard_link_hits {sorted(hit_lines)} != table_lines {sorted(table_lines)}")


def hard_link_hits(path: Path) -> list[tuple[int, str]]:
    text = path.read_text(encoding="utf-8", errors="ignore")
    if path.suffix.lower() == ".py":
        py_hits = _python_hard_link_hits(text)
        if py_hits is not None:
            return py_hits
    hits: list[tuple[int, str]] = []
    # A PowerShell backtick continuation puts the parameter name and its value on different physical lines
    # (`New-Item -ItemType `<newline>    HardLink ...`): join them first so a split spelling is still one statement.
    for number, line in _join_backtick_continuations(_strip_hash_comments(text)):
        if line and HARD_LINK_TEXT_RE.search(line):
            hits.append((number, line))
    return hits


class NoHardLinkCreationTests(unittest.TestCase):
    def test_no_tracked_tool_creates_a_hard_link_except_the_named_exceptions(self) -> None:
        unexplained = []
        for path in _tool_sources():
            relative = path.relative_to(ROOT).as_posix()
            for number, line in hard_link_hits(path):
                if relative not in HARD_LINK_ALLOWED:
                    unexplained.append(f"{relative}:{number}: {line}")
        self.assertEqual(
            unexplained, [],
            "a tracked tool creates a hard link. A hard link is a second name of a file's bytes: any delete, "
            "sweep or truncate of it can destroy the original (OWNER-FOOTAGE-NO-HARDLINK-1). Use a symbolic "
            "link or a verified byte copy, or list the exact file in HARD_LINK_ALLOWED with the reason it "
            "cannot reach owner footage.")

    def test_the_ledger_publish_keeps_exactly_its_one_hard_link_call(self) -> None:
        # HARD_LINK_ALLOWED is keyed by file; a SECOND call in that file must not ride the allowance.
        ledger = ROOT / "tools" / "coordination" / "record_workstream_completion.py"
        self.assertEqual(len({number for number, _ in hard_link_hits(ledger)}), 1, hard_link_hits(ledger))

    def test_the_cuda_package_validator_names_the_api_only_inside_its_symbol_table(self) -> None:
        # HARD_LINK_ALLOWED is keyed by file; a real call or extra string in that file must not ride the allowance.
        validator = ROOT / "tools" / "release" / "windows_cuda_dll_package.py"
        _check_cuda_validator_hardlink_pin(validator.read_text(encoding="utf-8"))

    def test_the_pr_ask_watcher_only_reads_link_type(self) -> None:
        # HARD_LINK_ALLOWED is keyed by file; a hard-link CREATION in the watcher must not ride its read-only allowance.
        watcher = ROOT / "tools" / "coordination" / "hub" / "watch-pr-asks.ps1"
        hits = hard_link_hits(watcher)
        self.assertEqual(len(hits), 1, hits)
        _, line = hits[0]
        self.assertRegex(line, LINK_TYPE_READ_RE)
        # with the one comparison removed, nothing hard-link shaped is left on the line
        self.assertIsNone(HARD_LINK_TEXT_RE.search(LINK_TYPE_READ_RE.sub(")", line)), line)
        # and it is the verbatim Test-StateHardLinked body, with $stateFull bound only at script scope (A10)
        self.assertEqual(watcher_link_type_pin_violations(watcher.read_text(encoding="utf-8")), [])

    def test_the_watcher_pin_matches_the_powershell_ast_on_generated_bindings(self) -> None:
        # Fable key on 38e0c7c0: a parameter of a function, a parameter behind a bracketed attribute and a tuple assignment were missed.
        # Oracle: PowerShell's own parser says whether a generated spelling binds stateFull; the pin must refuse every one that does.
        pwsh = shutil.which("pwsh")
        if not pwsh:
            self.skipTest("pwsh is not on PATH")
        text = (ROOT / "tools" / "coordination" / "hub" / "watch-pr-asks.ps1").read_text(encoding="utf-8")
        snippets = []
        for lead in ("", "[string]", "[Parameter(Mandatory)]", "[ValidateSet(')', '(')]", "$first = (1), ", "[int]$first = 1,\n    "):
            for name in ("$stateFull", "$STATEFULL"):
                for tail in ("", " = 'x'", ", $last"):
                    snippets.append(f"function Use-Other({lead}{name}{tail}) {{ Test-StateHardLinked }}")
                    snippets.append(f"function Use-Other {{\n    param(\n        {lead}{name}{tail}\n    )\n}}")
                    snippets.append(f"$sb = {{ param({lead}{name}{tail}) }}")
        for start in ("", "if ($x) { ", "$y = 1; "):
            close = " }" if start.startswith("if") else ""
            for left in ("$stateFull, $rest", "$rest, $stateFull", "[string]$stateFull, $rest", "$a, [string]$stateFull, $b",
                         "$script:stateFull, $rest", "($stateFull)", "($stateFull, $rest)", "[string]$stateFull"):
                snippets.append(f"{start}{left} = $diagnosticFile, 0{close}")
        script = (
            "$in = [Console]::In.ReadToEnd() | ConvertFrom-Json\n"
            "foreach ($s in $in) {\n"
            "  $t = $null; $e = $null\n"
            "  $ast = [Management.Automation.Language.Parser]::ParseInput([string]$s, [ref]$t, [ref]$e)\n"
            "  if ($e.Count) { 'ERR'; continue }\n"
            "  $bound = @($ast.FindAll({ param($n) ($n -is [Management.Automation.Language.ParameterAst] -and $n.Name.VariablePath.UserPath -match '^(\\w+:)?stateFull$') -or\n"
            "      ($n -is [Management.Automation.Language.AssignmentStatementAst] -and @($n.Left.FindAll({ param($v) $v -is [Management.Automation.Language.VariableExpressionAst] -and\n"
            "          $v.VariablePath.UserPath -match '^(\\w+:)?stateFull$' -and $v.Parent -isnot [Management.Automation.Language.MemberExpressionAst] }, $true)).Count -gt 0) }, $true))\n"
            "  if ($bound.Count) { 'BOUND' } else { 'FREE' }\n"
            "}\n"
        )
        r = subprocess.run([pwsh, "-NoProfile", "-NonInteractive", "-Command", script], input=json.dumps(snippets),
                           text=True, capture_output=True, timeout=300)
        verdicts = r.stdout.split()
        self.assertEqual(len(verdicts), len(snippets), r.stdout[-500:] + r.stderr[-500:])
        self.assertGreater(verdicts.count("BOUND"), 100)
        missed = [s for s, v in zip(snippets, verdicts) if v == "BOUND" and not watcher_link_type_pin_violations(text + "\n" + s + "\n")]
        self.assertEqual(missed[:8], [], f"{len(missed)} of {len(snippets)} bindings pass the pin")

    def test_the_watcher_pin_refuses_a_rebound_state_path(self) -> None:
        # adversary r8 A10: one hit and the right operand spelling are not enough if $stateFull is rebound first.
        text = (ROOT / "tools" / "coordination" / "hub" / "watch-pr-asks.ps1").read_text(encoding="utf-8")
        head = "function Test-StateHardLinked {\n"
        self.assertIn(head, text)
        variants = {
            "rebound_inside": text.replace(head, head + "    $stateFull = \"$stateFull.bak\"\n", 1),
            "param_shadow": text.replace(head, "function Test-StateHardLinked { param($stateFull)\n", 1),
            "caller_rebinds": text + "\nfunction Use-Other {\n    $stateFull = $diagnosticFile\n    Test-StateHardLinked\n}\n",
            "loop_rebinds": text + "\nforeach ($stateFull in $paths) { Test-StateHardLinked }\n",
            "set_variable": text + "\nSet-Variable -Name stateFull -Value $diagnosticFile\n",
            "script_scope": text + "\n$script:stateFull = $diagnosticFile\n",
            "third_assignment": text + "\n$stateFull = Get-PlainFullPath $StateFile\n",
            "out_variable": text + "\nGet-Item $diagnosticFile -OutVariable stateFull\n",
            # sol r8 hardening (r11): the alias, computed-name, abbreviated-parameter and provider spellings of the same rebinding
            "sv_alias": text + "\nsv -Name stateFull -Value $diagnosticFile\n",
            "nv_alias": text + "\nnv stateFull $diagnosticFile -Force\n",
            "set_alias": text + "\nset stateFull $diagnosticFile\n",
            "set_variable_computed": text + "\nSet-Variable -Name ('state'+'Full') -Value $diagnosticFile\n",
            "out_variable_computed": text + "\nGet-Item $diagnosticFile -OutVariable ('state'+'Full')\n",
            "ov_alias": text + "\nGet-Item $diagnosticFile -ov stateFull\n",
            "out_variable_abbreviated": text + "\nGet-Item $diagnosticFile -OutVar stateFull\n",
            "out_variable_colon_quoted": text + "\nGet-Item $diagnosticFile -OutVariable:'stateFull'\n",
            "braced_name": text + "\n${stateFull} = $diagnosticFile\n",
            "variable_drive": text + "\nSet-Content -Path variable:stateFull -Value $diagnosticFile\n",
            "psvariable_api": text + "\n$ExecutionContext.SessionState.PSVariable.Set('stateFull', $diagnosticFile)\n",
            "remove_variable": text + "\nRemove-Variable stateFull\n",
            "creation": text + "\nNew-Item -ItemType HardLink -Path $a -Value $b\n",
            "read_of_other": text.replace("(Get-Item -LiteralPath $stateFull -Force).LinkType",
                                          "(Get-Item -LiteralPath $diagnosticFile -Force).LinkType", 1),
        }
        for name, variant in variants.items():
            with self.subTest(variant=name):
                self.assertNotEqual(variant, text)
                self.assertTrue(watcher_link_type_pin_violations(variant), f"the watcher pin accepted: {name}")
        # control: a parameter list that does not name $stateFull is no rebinding, wherever its brackets and strings fall
        for name, extra in {"other_param": "\nfunction Use-Other([Parameter(Mandatory)]$stateFullOther, $b = ')') { }\n",
                            "tuple_other": "\n$a, $rest = $stateFullOther, 0\n"}.items():
            with self.subTest(control=name):
                self.assertEqual(watcher_link_type_pin_violations(text + extra), [], name)
        # control: a common variable parameter bound to another literal name is not a rebinding of $stateFull
        for name, extra in {"out_variable_other": "\nGet-Item $diagnosticFile -OutVariable other\n",
                            "error_variable_append": "\nGet-Item $diagnosticFile -ErrorVariable +errs\n"}.items():
            with self.subTest(control=name):
                self.assertEqual(watcher_link_type_pin_violations(text + extra), [], name)

    def test_the_watcher_link_type_pin_refuses_a_creation(self) -> None:
        read = "try { return [bool]((Get-Item -LiteralPath $stateFull -Force).LinkType -eq 'HardLink') } catch { return $true }"
        self.assertRegex(read, LINK_TYPE_READ_RE)
        self.assertIsNone(HARD_LINK_TEXT_RE.search(LINK_TYPE_READ_RE.sub(")", read)))
        for creation in (
            "New-Item -ItemType 'HardLink' -Path $a -Value $b",
            "New-Item -ItemType HardLink -Path $a -Value $b",
            "$kind = 'HardLink'; New-Item -ItemType $kind -Path $a -Value $b",
            "cmd /c mklink /H $a $b",
            "fsutil hardlink create $a $b",
            "[void][Kernel]::CreateHardLinkW($a, $b, [IntPtr]::Zero)",
            read + "; New-Item -ItemType HardLink -Path $a -Value $b",
            read + "; cmd /c mklink /H $a $b",
        ):
            with self.subTest(creation=creation):
                self.assertTrue(HARD_LINK_TEXT_RE.search(creation), creation)
                self.assertTrue(
                    not LINK_TYPE_READ_RE.search(creation)
                    or HARD_LINK_TEXT_RE.search(LINK_TYPE_READ_RE.sub(")", creation)),
                    f"the watcher pin would let a creation ride: {creation}")
        # adversary r8 A9: the allowance is for the read of the watcher's OWN state file, not of any other path
        for other_target in (
            read.replace("$stateFull", "$diagnosticFile"),
            read.replace("$stateFull", "$stateFullOther"),
            "try { return [bool]((Get-Item -LiteralPath \"$stateFull.bak\" -Force).LinkType -eq 'HardLink') } catch { return $true }",
        ):
            with self.subTest(other_target=other_target):
                self.assertNotRegex(other_target, LINK_TYPE_READ_RE)

    def test_the_cuda_validator_pin_refuses_calls_and_extra_strings(self) -> None:
        base = 'SYSTEM_IMPORT_BASELINE = {"kernel32.dll": "CreateHardLinkW"}\n'
        _check_cuda_validator_hardlink_pin(base)
        for bad in (
            base + 'ctypes.windll.kernel32["CreateHardLinkW"](str(dst), str(src), None)\n',
            base + '_api = "CreateHardLinkW"\ngetattr(ctypes.windll.kernel32, _api)(str(dst), str(src), None)\n',
            base + 'EXTRA = "CreateHardLinkW"\n',
        ):
            with self.subTest(bad=bad):
                with self.assertRaises(AssertionError):
                    _check_cuda_validator_hardlink_pin(bad)

    def test_every_named_hard_link_exception_still_matches(self) -> None:
        present = {path.relative_to(ROOT).as_posix() for path in _tool_sources() if hard_link_hits(path)}
        stale = sorted(key for key in HARD_LINK_ALLOWED if key not in present)
        self.assertEqual(stale, [], "an exception no longer matches any hard-link call: delete it from HARD_LINK_ALLOWED")

    def test_the_owner_footage_workspace_never_mentions_creating_one_in_code(self) -> None:
        for name in ("AttrCudaOwnerFootage.psm1", "playback-attr-3-cuda-job.ps1", "Attr3FootageStageJob.psm1"):
            with self.subTest(source=name):
                self.assertEqual(hard_link_hits(BACHELOR / name), [])

    def test_the_scan_catches_every_spelling_it_claims_to(self) -> None:
        must_hit_text = [
            "New-Item -ItemType HardLink -Path $a -Value $b",
            "New-Item -Path $a -ItemType hardlink -Value $b",
            "[void][Kernel]::CreateHardLinkW($a, $b, [IntPtr]::Zero)",
            "fsutil hardlink create $a $b",
            "fsutil.exe hardlink create $a $b",
            "cmd /c mklink /H $a $b",
            "$info = [FileLinkInformation]::new()",
            "NtSetInformationFile($h, $io, $p, 24, 11)",
            "New-Item -ItemType 'HardLink' -Path $a -Value $b",
            "New-Item -ItemType:HardLink -Path $a -Value $b",
            "New-Item -Type HardLink -Path $a -Value $b",
            "New-Item -I HardLink -Path $a -Value $b",
            "$kind = 'HardLink'",
            "std::filesystem::create_hard_link(a, b);",
            "fs.linkSync(a, b)",
            "cp -al a b",
            "ln a b",
            "New-Item -Item HardLink -Path $a -Value $b",
            "New-Item -ItemT HardLink -Path $a -Value $b",
            "New-Item -Ty HardLink -Path $a -Value $b",
            "New-Item -Typ:HardLink -Path $a -Value $b",
        ]
        for line in must_hit_text:
            self.assertTrue(HARD_LINK_TEXT_RE.search(line), f"the scan missed: {line}")
        for line in (
            "New-Item -ItemType SymbolicLink -Path $a -Target $b",
            "New-Item -ItemType Junction -Path $a -Target $b",
            "$hardLinkCount = 2",
            "Get-AttrCudaFileId -Path $a",
            "mklink $a $b",
            "ln -s a b",
            "cp a b",
        ):
            self.assertFalse(HARD_LINK_TEXT_RE.search(line), f"false positive: {line}")
        # the Python side is structural, not textual (references, getattr and split argv count too)
        for referenced in (
            "import os, shutil\nshutil.copytree('a', 'b', copy_function=os.link)\n",
            "import os\ngetattr(os, 'link')('a', 'b')\n",
            "import subprocess\nsubprocess.run(['cmd', '/c', 'mklink', '/H', 'a', 'b'])\n",
        ):
            tree = ast.parse(referenced)
            found = []
            for node in ast.walk(tree):
                if (isinstance(node, ast.Attribute) and node.attr in HARD_LINK_PY_ATTRIBUTES
                        and isinstance(node.value, ast.Name) and node.value.id in {"os", "pathlib", "ctypes", "kernel32"}):
                    found.append(node)
                if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "getattr" and any(
                        isinstance(arg, ast.Constant) and arg.value in HARD_LINK_PY_ATTRIBUTES for arg in node.args):
                    found.append(node)
                if isinstance(node, ast.Constant) and isinstance(node.value, str) and node.value.lower() == "/h":
                    found.append(node)
            self.assertTrue(found, f"the structural scan would miss: {referenced!r}")
        source = "import os\nfrom pathlib import Path\nos.link('a', 'b')\nPath('a').hardlink_to('b')\nPath('a').link_to('b')\n"
        tree = ast.parse(source)
        names = [
            (n.func.attr if isinstance(n.func, ast.Attribute) else n.func.id)
            for n in ast.walk(tree) if isinstance(n, ast.Call)
        ]
        self.assertEqual(sorted(name for name in names if name in HARD_LINK_PY_ATTRIBUTES), ["hardlink_to", "link", "link_to"])

    def test_a_backtick_continued_spelling_is_still_caught(self) -> None:
        # sol r2 (OWNER-NO-HARDLINK-CONTINUATION-GUARD-1): the scanner examined physical lines, so a
        # continuation between -ItemType and an UNQUOTED HardLink returned no hit.
        import tempfile

        samples = {
            "split_after_param.ps1": "New-Item -ItemType `\n    HardLink -Path $a -Value $b\n",
            "split_before_value.ps1": "New-Item `\n    -ItemType HardLink `\n    -Path $a `\n    -Value $b\n",
            "split_prefix.ps1": "New-Item -Item `\n    HardLink -Path $a -Value $b\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, source in samples.items():
                path = Path(tmp) / name
                path.write_text(source, encoding="utf-8")
                self.assertTrue(hard_link_hits(path), f"the scan missed a continued spelling: {name}")
            clean = Path(tmp) / "clean.ps1"
            clean.write_text("New-Item -ItemType `\n    SymbolicLink -Path $a -Target $b\n", encoding="utf-8")
            self.assertEqual(hard_link_hits(clean), [])

    def test_the_scan_now_walks_the_native_and_ci_roots_too(self) -> None:
        roots = {path.relative_to(ROOT).parts[0] for path in _tool_sources()}
        self.assertIn("tools", roots)
        self.assertTrue({"platform", "src", ".github"} & roots, "the native / CI roots are outside the scan")

    def test_the_scan_covers_the_sources_the_owner_jobs_are_built_from(self) -> None:
        scanned = {path.name for path in _tool_sources()}
        for required in ("AttrCudaOwnerFootage.psm1", "AttrCudaArtifacts.psm1", "Attr3FootageStageJob.psm1",
                         "playback-attr-3-cuda-job.ps1", "attr3-footage-stage.ps1", "record_workstream_completion.py"):
            self.assertIn(required, scanned)


# ---- 2. write / truncate / append through a name of owner footage ------------------------------

OWNER_FOOTAGE_SOURCES = (
    BACHELOR / "AttrCudaOwnerFootage.psm1",
    BACHELOR / "playback-attr-3-cuda-job.ps1",
    BACHELOR / "Attr3FootageStageJob.psm1",
    BACHELOR / "attr3-footage-stage.ps1",
    BACHELOR / "Attr3FootagePresenceJob.psm1",
    BACHELOR / "attr3-footage-presence-job.ps1",
    BACHELOR / "Attr3FootageReadRateJob.psm1",
    BACHELOR / "attr3-footage-read-rate-job.ps1",
)

# Every spelling that can write, truncate or append to a file, or open one that way -- including the
# PowerShell aliases (sc, ac, clc, ni, cpi, copy, cp) and redirection.
WRITE_PRIMITIVES = (
    r"\[(?:System\.)?IO\.FileMode\]::(?:Create|Truncate|OpenOrCreate|Append)\b",
    r"\[(?:System\.)?IO\.FileAccess\]::(?:Write|ReadWrite)\b",
    r"\[(?:System\.)?IO\.File\]::(?:WriteAll\w+|AppendAll\w+|Create|CreateText|AppendText|Replace|OpenWrite)\b",
    r"\b(?:Set|Add|Clear)-Content\b",
    r"\bOut-File\b",
    r"\bCopy-Item\b",
    r"\[(?:System\.)?IO\.File\]::Copy\s*\(",
    r"\bStreamWriter\b",
    r"\bTee-Object\b",
    r"\bExport-(?!ModuleMember\b)\w+\b",
    r"-Redirect(?:StandardOutput|StandardError)\b",
    r"(?:\.|::)Open\s*\([^)]*['\"](?:Truncate|Append|Create|OpenOrCreate)['\"]",
    r"\bNew-Item\b(?![^\n]*-ItemType\s+Directory)[^\n]*-Force",
    r"\bSet-ItemProperty\b",
    r"\bWriteByte\b",
    r"\.Write\s*\(",
    r"\.SetLength\s*\(",
    r"(?<![\w$.-])(?:sc|ac|clc|ni|cpi|copy|cp)(?![\w-])\s+-",
)
# Output redirection is matched on the line with its quoted strings blanked out (a '<none>' literal is not one).
REDIRECTION_RE = re.compile(r"(?<![<>=-])>>?(?![=>&])\s*(?!\$null\b)\S")
WRITE_RE = re.compile("|".join(f"(?:{p})" for p in WRITE_PRIMITIVES), re.IGNORECASE)

# A line that names a path of owner footage AND a write primitive is never acceptable, allowlist or not.
OWNER_PATH_TOKENS = re.compile(
    r"\$(?:OwnerClipDir|linkPath|clipPath|partPath|ownerVerifiedParts|ownerAssertedParts|ownerDecodedParts|"
    r"pin|view|viewPath|SourcePath|targetPath|stagedPath|localPartialPath)\b|\$part\.path\b|\$rawPart\b",
    re.IGNORECASE,
)

# (file name, the source line with comments removed and whitespace trimmed) -> why its target cannot be
# an owner original, a view entry or a name of owner footage. Exactly these, nothing else.
WRITE_ALLOWED = {
    # ---- AttrCudaOwnerFootage.psm1 -------------------------------------------------------------
    ("AttrCudaOwnerFootage.psm1", "$destStream = [IO.File]::Open($partialPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "Send-AttrCudaOwnerFootagePartToStaging: the '<slot>.partial' BYTE COPY on the agent share, created by this "
        "call with FileMode.CreateNew (refuses to touch anything already there) in the per-job staging directory; "
        "never an owner original, never a view entry.",
    ("AttrCudaOwnerFootage.psm1", "$stream = [IO.File]::Open($targetPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "Test-AttrCudaSymlinkCapability: the throwaway 1-byte probe target, created by this call with CreateNew "
        "under a GUID name inside the job's own view directory.",
    ("AttrCudaOwnerFootage.psm1", "$stream.Write($probeBytes, 0, $probeBytes.Length)"):
        "Test-AttrCudaSymlinkCapability: writes the 4097 probe bytes to that same CreateNew handle.",
    ("AttrCudaOwnerFootage.psm1", "$destStream = [IO.File]::Open($viewPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "New-AttrCudaOwnerFootageView (copy mode): the VIEW COPY, created with CreateNew under the neutral name in "
        "the job-private view directory. It is a separate file object with one name; the original is only READ "
        "(through the read-only pin) and is never opened for write.",
    # ---- playback-attr-3-cuda-job.ps1 (generator + emitted template) --------------------------
    # Everything the emitted job writes goes through Publish-AttrCuda* into $Pub / $Work (the publish-write
    # scan tools/repo_hygiene/attr3_publish_write_scan.ps1 proves the destinations); the taint check below
    # proves no write line names an owner path. The one write primitive left in the file is the generator's own:
    ("playback-attr-3-cuda-job.ps1", "[IO.File]::WriteAllText($OutFile, $text, [Text.UTF8Encoding]::new($false))"):
        "generator side: writes the emitted job FILE at its own -OutFile; not a job-runtime write and not footage.",
    ("playback-attr-3-cuda-job.ps1", "& \"$env:ProgramFiles\\PowerShell\\7\\pwsh.exe\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $cmd 1> (Join-Path $legOut 'smoke-stdout.txt') 2> (Join-Path $legOut 'smoke-stderr.txt')"):
        "the smoke child's stdout / stderr redirected into two fixed-name files under $legOut, the job's own "
        "per-leg output directory inside $Pub (created by this job a few lines above, unique per job); not a "
        "view entry and not an owner path.",
    ("playback-attr-3-cuda-job.ps1", "$proc = Start-Process -FilePath (Join-Path $Cache $PresentMonName) -ArgumentList $pmArgs -RedirectStandardOutput $presentMonStdoutPath -RedirectStandardError $presentMonStderrPath -PassThru -WindowStyle Hidden"):
        "DVE-PRESENTMON-EVIDENCE-1: PresentMon's own stdout / stderr redirected into two fixed-name files ('presentmon-stdout.txt', "
        "'presentmon-stderr.txt') under $legOut, the job's own per-leg output directory (each variable is a single "
        "Join-Path $legOut '<literal>' assignment, which the publish-write scan proves is under $Work); PresentMon is "
        "launched with a process name and its own CSV path, never an owner path, and never opens footage.",
    ("playback-attr-3-cuda-job.ps1", "$rows | Export-Csv -LiteralPath (Join-Path $legOut 'probe-timeline.csv') -NoTypeInformation"):
        "the probe timeline CSV, a fixed-name file in $legOut -- the job's own per-leg output directory inside $Pub, "
        "created by this job and unique per job; the rows are the job's own measurements, and the path names no "
        "owner path and no view entry.",
    ("playback-attr-3-cuda-job.ps1", "$pmRows | Export-Csv -LiteralPath (Join-Path $legOut 'presentmon-series.csv') -NoTypeInformation"):
        "the PresentMon series CSV, a fixed-name file in the same per-leg output directory; not an owner path.",
    # BACHELOR-CORE-PARTITION-AB-1: the core-partition telemetry helper's own two output files, inside the encoded helper body.
    ("playback-attr-3-cuda-job.ps1", "$nf = [IO.File]::Open($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "core-partition helper (a bounded pwsh the job spawns), Write-CorePartitionNewFile: creates its ready marker ('core-partition.ready') and its "
        "one record ('core-partition-helper.json') in the job's own $Work directory (MLV_CP_READY / MLV_CP_OUT) with FileMode.CreateNew, so a name that "
        "already exists (a planted hard link) is refused, never truncated; it never opens footage and names no owner path or view entry.",
    ("playback-attr-3-cuda-job.ps1", "$nf.Write($nb, 0, $nb.Length)"):
        "core-partition helper: writes the marker text / its own counter and affinity observations to that same CreateNew handle, never footage bytes.",
    # CUDA-HEADROOM-UTIL-SAMPLER-1: the CPU utilisation sampler's one output file, inside its encoded child body (Invoke-UtilSampleCpuLoop).
    ("playback-attr-3-cuda-job.ps1", "$uf = [IO.File]::Open($CsvPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)"):
        "CPU utilisation sampler (a bounded pwsh the job spawns), Invoke-UtilSampleCpuLoop: creates its one CSV ('cpu-util.csv', MLV_US_CSV, a fixed "
        "name in the job's own per-leg output directory $legOut) with FileMode.CreateNew, so a name that already exists (a planted hard link) is "
        "refused, never truncated (the refusal ends the child); it never opens footage and names no owner path or view entry.",
    ("playback-attr-3-cuda-job.ps1", "$uf.Write($ub, 0, $ub.Length); $uf.Flush()"):
        "CPU utilisation sampler: writes its header and its own counter rows (utc, CPU percent, app pids, app cores, interval start, clock step) to that same CreateNew handle, never footage bytes.",
    ("playback-attr-3-cuda-job.ps1", "$c = [IO.File]::Open($Path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)"):
        "utilisation samplers, New-UtilSampleOwnedFile (sol r4 B3, adversary 01d6ad51 A3): creates each sampler CSV ('gpu-util.csv' for "
        "nvidia-smi -f, 'cpu-util.csv' for the CPU child; fixed names in the job's own per-leg output directory $legOut) with FileMode.CreateNew "
        "and writes nothing, so a name that already exists (a planted hard link, another writer's file) is refused before any writer could "
        "truncate it; a read handle without delete sharing then holds the name until the writer stops. It never opens footage and names no owner "
        "path or view entry.",
    # ---- Attr3FootageStageJob.psm1 -------------------------------------------------------------
    ("Attr3FootageStageJob.psm1", "$localDstStream = [IO.File]::Open($localPartialPath, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "the target-volume partial, created by THIS attempt with CreateNew under a per-attempt name carrying the "
        "job id; identified by the identity read off this very handle.",
    ("Attr3FootageStageJob.psm1", "$corruptStream = [IO.File]::Open($localPartialPath, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "TEST-ONLY hook (-TestHookCorruptAfterVerifyPartIndex, -1 in production): appends one byte to the job's OWN "
        "verified partial before the publish rename, to prove the post-rename re-hash catches it.",
    ("Attr3FootageStageJob.psm1", "try { $corruptStream.WriteByte(0) } finally { $corruptStream.Dispose() }"):
        "the same test-only hook: writes that one byte to the partial opened on the line above.",
    ("Attr3FootageStageJob.psm1", "[IO.File]::WriteAllText($jobPath, $text, [Text.UTF8Encoding]::new($false))"):
        "generator side: writes the emitted job FILE (<job id>.job.ps1) into the caller's -OutDir; not footage.",
    # ---- Attr3FootagePresenceJob.psm1 / the two generators' own output ------------------------
    ("Attr3FootagePresenceJob.psm1", "[IO.File]::WriteAllText($jobPath, $text, [Text.UTF8Encoding]::new($false))"):
        "generator side: writes the emitted presence job FILE into -OutDir; not footage.",
    ("Attr3FootageReadRateJob.psm1", "[IO.File]::WriteAllText($jobPath, $text, [Text.UTF8Encoding]::new($false))"):
        "generator side: writes the emitted read-rate job FILE into -OutDir; not footage.",
}

# Lines that name an owner-path variable next to a write primitive and are still acceptable, with the reason.
TAINT_EXEMPT = {
    ("Attr3FootageStageJob.psm1", "$corruptStream = [IO.File]::Open($localPartialPath, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::None)"):
        "TEST-ONLY hook (-TestHookCorruptAfterVerifyPartIndex, -1 in production): $localPartialPath is the job's OWN "
        "per-attempt partial, created by this attempt with CreateNew and identified by the identity read off that "
        "handle; it is never an owner original or a staged copy.",
}


def _line_writes(line: str) -> bool:
    if WRITE_RE.search(line):
        return True
    return bool(REDIRECTION_RE.search(re.sub(r"'[^']*'|\"[^\"]*\"", "''", line)))


def write_hits(path: Path) -> list[tuple[int, str]]:
    return [
        (number, line)
        for number, line in enumerate(_strip_hash_comments(path.read_text(encoding="utf-8")), start=1)
        if line and _line_writes(line)
    ]


class NoWriteThroughOwnerFootageTests(unittest.TestCase):
    def test_every_source_exists(self) -> None:
        for path in OWNER_FOOTAGE_SOURCES:
            self.assertTrue(path.is_file(), path)

    def test_no_write_primitive_is_reachable_except_the_named_exceptions(self) -> None:
        unexplained = []
        for path in OWNER_FOOTAGE_SOURCES:
            for number, line in write_hits(path):
                if (path.name, line) not in WRITE_ALLOWED:
                    unexplained.append(f"{path.name}:{number}: {line}")
        self.assertEqual(
            unexplained, [],
            "a write / truncate / append primitive appeared in a source that can reach a name of owner footage. "
            "Nothing that handles owner footage may open an original, a view entry or a staged copy for write; "
            "if the line cannot reach one, add it to WRITE_ALLOWED with the reason.")

    def test_every_named_write_exception_still_matches_a_line(self) -> None:
        present = {(path.name, line) for path in OWNER_FOOTAGE_SOURCES for _, line in write_hits(path)}
        stale = sorted(key for key in WRITE_ALLOWED if key not in present)
        self.assertEqual(stale, [], "an exception no longer matches any line: delete it from WRITE_ALLOWED")

    def test_no_line_pairs_a_write_primitive_with_an_owner_path(self) -> None:
        offenders = []
        for path in OWNER_FOOTAGE_SOURCES:
            for number, line in write_hits(path):
                if (OWNER_PATH_TOKENS.search(line) and "FileMode]::CreateNew" not in line
                        and (path.name, line) not in TAINT_EXEMPT):
                    offenders.append(f"{path.name}:{number}: {line}")
        self.assertEqual(offenders, [], "a write primitive names an owner-footage path variable")

    def test_the_only_writes_to_an_owner_path_are_exclusive_creations(self) -> None:
        # The allowlist above may only contain a FileAccess.Write / Append open when it is a CreateNew of a
        # name this code makes itself (or the named test hook); no Open/OpenOrCreate/Truncate/Create.
        for (name, line), reason in WRITE_ALLOWED.items():
            with self.subTest(source=name, line=line):
                if re.search(r"FileMode\]::(?:Open|OpenOrCreate|Truncate|Create)\b", line):
                    self.fail("an exception opens an existing name for write or truncates it")

    def test_the_scanner_catches_every_alias_and_spelling_it_claims_to(self) -> None:
        must_hit = [
            "$s = [IO.File]::Open($p, [IO.FileMode]::Create, [IO.FileAccess]::Write)",
            "$s = [IO.File]::Open($p, [IO.FileMode]::Truncate)",
            "$s = [IO.File]::Open($p, [IO.FileMode]::OpenOrCreate)",
            "$s = [IO.File]::Open($p, [IO.FileMode]::Append)",
            "$s = [System.IO.File]::Open($p, 'Open', [System.IO.FileAccess]::ReadWrite)",
            "[IO.File]::WriteAllBytes($p, $b)",
            "[IO.File]::WriteAllText($p, $t)",
            "[IO.File]::AppendAllText($p, $t)",
            "[IO.File]::Create($p)",
            "[System.IO.File]::Replace($a, $b, $null)",
            "Set-Content -LiteralPath $p -Value x",
            "Add-Content -LiteralPath $p x",
            "Clear-Content -LiteralPath $p",
            "'x' | Out-File $p",
            "Copy-Item -LiteralPath $a -Destination $b -Force",
            "Copy-Item -LiteralPath $a -Destination $b",
            "[IO.File]::Copy($a, $b, $true)",
            "$w = [IO.StreamWriter]::new($p)",
            "$x | Tee-Object -FilePath $p",
            "$x | Export-Csv -Path $p",
            "Start-Process x -RedirectStandardOutput $p",
            "$s = [IO.File]::Open($p, 'Truncate')",
            "New-Item -ItemType File -Path $p -Force",
            "$stream.SetLength(0)",
            "$stream.WriteByte(0)",
            "$stream.Write($bytes, 0, $bytes.Length)",
            "sc -Path $p -Value x",
            "'x' > $p",
            "'x' >> $p",
        ]
        for line in must_hit:
            self.assertTrue(_line_writes(line), f"the scan missed: {line}")
        must_not_hit = [
            "$s = [IO.File]::Open($p, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)",
            "$s = [IO.File]::OpenRead($p)",
            "$ok = $a -ge $b",
            "if ($x -gt 2) { $y = 1 }",
            "Test-Path -LiteralPath $p",
            "Get-Item -LiteralPath $p",
            "$items = @($a -eq $b)",
            "$text = if ($null -eq $e) { '<none>' } else { $e }",
            "& git -C $RepoRoot cat-file -e $sha 2>$null",
            "New-Item -ItemType Directory -Path $d -Force | Out-Null",
        ]
        for line in must_not_hit:
            self.assertFalse(_line_writes(line), f"false positive: {line}")


class NoHardLinkInvariantWiringTests(unittest.TestCase):
    def test_the_attribution_job_never_builds_a_view_with_a_hard_link_and_always_pins_first(self) -> None:
        text = (BACHELOR / "playback-attr-3-cuda-job.ps1").read_text(encoding="utf-8")
        start = text.index("$OwnerClipDir = New-AttrCudaDirectory")
        body = text[start : text.index("Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews)\n    } catch {", start)]
        self.assertLess(body.index("Test-AttrCudaSymlinkCapability"), body.index("Open-AttrCudaReadOnlyHandle"))
        self.assertLess(body.index("Open-AttrCudaReadOnlyHandle"), body.index("New-AttrCudaOwnerFootageView"))
        self.assertLess(body.index("New-AttrCudaOwnerFootageView"), body.index("Test-AttrCudaFootagePart"))
        self.assertIn("-Mode $ownerViewMode", body)

    def test_the_view_is_only_ever_a_symlink_or_a_copy(self) -> None:
        text = (BACHELOR / "AttrCudaOwnerFootage.psm1").read_text(encoding="utf-8")
        self.assertIn("ValidateSet('symlink', 'copy')", text)
        self.assertNotIn("HardLink", "\n".join(_strip_hash_comments(text)))

    def test_the_owner_jobs_delete_only_through_the_identity_checked_primitive(self) -> None:
        for name in ("AttrCudaOwnerFootage.psm1", "Attr3FootageStageJob.psm1"):
            with self.subTest(source=name):
                code = "\n".join(_strip_hash_comments((BACHELOR / name).read_text(encoding="utf-8")))
                self.assertNotIn("Remove-Item", code)
                self.assertNotIn("Remove-AttrCudaPartialFile", code)
                self.assertNotIn("[IO.File]::Delete", code)
                self.assertIn("Remove-AttrCudaFileById", code)


# ---- 3. deletes on the paths that can hold an owner-footage name or a job copy of one ---------------

# Every source whose runtime can reach a view entry, a staged copy, a job scratch tree that holds one, or
# the share-side slot of one. (The build-route jobs -- assembler, stage, DLL-pair, fixture, smoke-runner --
# are guarded by test_owner_footage_delete_class.py instead: Remove-AttrCudaTree has NO journal-less mode any
# more, so they create their trees fresh (New-AttrCudaOwnedRoot) and delete only what that record proves.)
OWNER_CAPABLE_DELETE_SOURCES = (
    BACHELOR / "attr3-footage-stage.ps1",
    BACHELOR / "Attr3FootageStageJob.psm1",
    BACHELOR / "AttrCudaOwnerFootage.psm1",
    BACHELOR / "playback-attr-3-cuda-job.ps1",
)

RECURSIVE_DELETE_RE = re.compile(
    r"\b(?:Remove-Item|ri|rm|rmdir|del|erase|rd)\b[^\n|;]*?\s-(?:r|re|rec|recu|recur|recurs|recurse)\b"
    r"|\[(?:System\.)?IO\.Directory\]::Delete\([^)]*,\s*\$true\s*\)"
    r"|\bRemoveDirectory\w*\b.*\brecurs",
    re.IGNORECASE,
)
PATHNAME_PARTIAL_DELETE_RE = re.compile(r"\bRemove-AttrCudaPartialFile\b")
TREE_CALL_RE = re.compile(r"\bRemove-AttrCudaTree\b[^\n]*")


def _delete_violations(name: str, code_lines: list[str]) -> list[str]:
    found = []
    for number, line in enumerate(code_lines, start=1):
        if not line:
            continue
        if RECURSIVE_DELETE_RE.search(line):
            found.append(f"{name}:{number}: a recursive pathname delete: {line}")
        if PATHNAME_PARTIAL_DELETE_RE.search(line):
            found.append(f"{name}:{number}: Remove-AttrCudaPartialFile (a pathname delete) on an owner-capable path: {line}")
        for call in TREE_CALL_RE.findall(line):
            if call.strip().startswith("Remove-AttrCudaTree,") or "OwnedJournal" in call:
                continue
            if re.fullmatch(r"['\"]?Remove-AttrCudaTree['\"]?,?", line.strip()):
                continue  # a name in an embed list, not a call
            if re.match(r"Remove-AttrCudaTree\s*$", call.strip()) or "function" in line.lower():
                continue
            found.append(f"{name}:{number}: Remove-AttrCudaTree without -OwnedJournal (first-seen adoption): {line}")
    return found


class NoPathnameDeleteOnOwnerCapablePathsTests(unittest.TestCase):
    """OWNER-FOOTAGE-NO-HARDLINK-1 round 2 (hub ruling, sol r1 blockers 1 and 3): on every path that can
    hold an owner-footage name or a job copy of one there is no recursive pathname delete, no
    Remove-AttrCudaPartialFile, and every tree delete is JOURNALLED -- it removes only what the job
    recorded at creation. The behaviour is proven on real NTFS in test_owner_footage_creator_ownership.py;
    this keeps a later edit from putting a pathname delete back."""

    def test_no_owner_capable_source_deletes_by_pathname_or_recursively(self) -> None:
        violations = []
        for path in OWNER_CAPABLE_DELETE_SOURCES:
            self.assertTrue(path.is_file(), path)
            violations += _delete_violations(path.name, _strip_hash_comments(path.read_text(encoding="utf-8")))
        self.assertEqual(violations, [], "\n".join(violations))

    def test_the_owner_job_sweeps_its_work_tree_only_through_the_journal(self) -> None:
        code = "\n".join(_strip_hash_comments((BACHELOR / "playback-attr-3-cuda-job.ps1").read_text(encoding="utf-8")))
        # DUAL-VENUE-EVIDENCE-1: the trusted root is the venue's scratch-root TOKEN in the template; the generator expands it
        # to 'C:\mlvtmp' for the default (bachelor) venue, byte-identically (test_dual_venue_evidence.py pins that against master's
        # emitted job), and to the venue table's scratch root for another venue.
        self.assertIn("Remove-AttrCudaTree -TrustedRoot '__SCRATCH_ROOT__' -Path $Work -OwnedJournal $OwnerJournal", code)
        self.assertIn("Clear-AttrCudaOwnerFootageLeftovers -Directory (Join-Path $Work 'owner-clip') -Journal $OwnerJournal", code)
        # a left entry refuses the run with a typed, path-free result instead of carrying on into it
        self.assertIn("OWNER_WORK_NOT_CLEAN", code)

    def test_the_staging_cli_deletes_its_slots_only_by_the_identity_it_recorded_at_creation(self) -> None:
        code = "\n".join(_strip_hash_comments((BACHELOR / "attr3-footage-stage.ps1").read_text(encoding="utf-8")))
        self.assertIn("Remove-AttrCudaFileById -Path $createdSlot.Path -FileId $createdSlot.Id", code)
        self.assertIn("Id = $sendResult.Id", code)
        self.assertNotIn("createdSharePaths", code)

    def test_the_stage_job_never_adopts_a_first_seen_identity(self) -> None:
        text = (BACHELOR / "Attr3FootageStageJob.psm1").read_text(encoding="utf-8")
        start = text.index("$template = @'")
        template = "\n".join(_strip_hash_comments(text[start: text.index("\n'@", start)]))
        # the staged copy's identity comes from the spec; no Get-AttrCudaFileId -Path anywhere in the job
        self.assertIn("$rawPart.PSObject.Properties['stagedId']", template)
        self.assertNotIn("Get-AttrCudaFileId -Path", template)
        self.assertNotIn("seenStagedId", template)

    def test_the_leftover_sweep_deletes_only_journalled_entries(self) -> None:
        text = (BACHELOR / "AttrCudaOwnerFootage.psm1").read_text(encoding="utf-8")
        start = text.index("function Clear-AttrCudaOwnerFootageLeftovers")
        body = "\n".join(_strip_hash_comments(text[start: text.index("function Close-AttrCudaOwnerFootageWorkspace")]))
        self.assertNotIn("Get-AttrCudaFileId -Path $entry.FullName", body)
        self.assertIn("LEFT_LEGACY", body)
        self.assertIn("$records[", body)

    def test_the_scanner_catches_what_it_claims_to(self) -> None:
        must_hit = [
            "Remove-Item -LiteralPath $p -Recurse -Force",
            "Remove-Item $p -r -Force",
            "Remove-Item -Force -Recurse -LiteralPath $p",
            "rm -Recurse $p",
            "[IO.Directory]::Delete($p, $true)",
            "[void](Remove-AttrCudaPartialFile -TrustedRoot $r -Path $p)",
            "Remove-AttrCudaTree -TrustedRoot 'C:\\mlvtmp' -Path $Work",
            "$x = Remove-AttrCudaTree -TrustedRoot $a -Path $b",
        ]
        for line in must_hit:
            self.assertTrue(_delete_violations("probe", [line]), f"the scan missed: {line}")
        must_not_hit = [
            "Remove-Item -LiteralPath $emitPath -Force",
            "[IO.Directory]::Delete($shareStageDir, $false)",
            "Remove-AttrCudaTree -TrustedRoot 'C:\\mlvtmp' -Path $Work -OwnedJournal $OwnerJournal",
            "Remove-AttrCudaFileById -Path $p -FileId $id",
            "Remove-AttrCudaTree, `",
            "'Remove-AttrCudaTree',",
        ]
        for line in must_not_hit:
            self.assertEqual(_delete_violations("probe", [line]), [], f"false positive: {line}")


if __name__ == "__main__":
    unittest.main()
