"""CI-FLAKE-PIPELINE-SHARD-EXACT94-BUDGET-1 r2 (sol B2): every wait on a pipeline_tests child in a workflow is bounded.

Before r2 the shard runner did `if ($timedOut) { try { $process.Kill($true) } catch { } }` and then `$process.WaitForExit()`:
when Kill threw and the child lived on, the exception was discarded and the parameterless wait blocked until the 60-minute
job cap, losing the typed timeout (exit 124) and the shard's output. The golden producer, the AggressiveX stress batches
and the Display parity step had the same shape.

Two layers pin the fix:
- static: the two runner functions are the only workflow text that waits on or kills a child. Both copies hash to
  RUNNER_SHA256, and unbounded_waits reads that pinned text (and every mutation of it) for a wait without a bound or a Kill
  whose failure is not recorded. r9: every other byte of every workflow file is read as raw text, and a closed list of
  blocking, killing and code-running names (BLOCKING_NAMES) is refused wherever it is written (blocking_names);
- behaviour: the two runner functions are taken verbatim out of tests.yml and driven by pwsh against stub children (a
  real pwsh child; a Process wrapper whose Kill throws) and against a fake clock that sweeps every timing input of the
  wait across its bound.
"""

from __future__ import annotations

import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

from tools.repo_hygiene import ci_pipeline_part_plan as plan
from tools.repo_hygiene import test_ci_pipeline_part_budget as budget

PWSH = shutil.which("pwsh")
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

_PARAMETERLESS_WAIT = re.compile(r"\.WaitForExit\(\s*\)", re.I)
# r3 (adversary r2 A5 and the bounded spool read): WaitOne() on a wait handle has no bound either.
_PARAMETERLESS_TASK_WAIT = re.compile(r"\.Wait(?:One)?\(\s*\)", re.I)
# r3 (adversary r2 A5): WaitAny with one argument has no timeout, like WaitAll.
_WAIT_ALL_WITHOUT_TIMEOUT = re.compile(r"\]::Wait(?:All|Any)\(\s*[^,()]*(?:\([^()]*\))?[^,()]*\)", re.I)
# r3 (adversary r2 A5): Wait(<a CancellationToken>) waits until the token is cancelled, which a run body never does.
_TOKEN_ONLY_WAIT = re.compile(r"\.Wait(?:One)?\(\s*\[[^\]]*CancellationToken\][^,()]*\)", re.I)
# r3: EndInvoke blocks until the invocation ends; it is bounded only after its own handle's WaitOne(<bound>) on the same line.
# r7 (adversary r6 f6328e0a A4): "its own" is checked: EndInvoke($x) needs `$x.AsyncWaitHandle.WaitOne(...)) {` before it.
_END_INVOKE = re.compile(r"\.EndInvoke\(", re.I)
_END_INVOKE_OF = re.compile(r"\.EndInvoke\(\s*\$([A-Za-z_][A-Za-z0-9_]*)\s*\)", re.I)
# r8 (adversary f6977241 A7): an awaiter kept in a variable (`$a = $t.GetAwaiter()` then `$a.GetResult()`) waited unread, so
# GetAwaiter and GetResult are refused on any receiver.
_GET_RESULT = re.compile(r"\.(?:GetAwaiter|GetResult)\(", re.I)
_SYNC_STREAM_READ = re.compile(r"\.Standard(?:Output|Error)\.ReadToEnd(?:Async)?\(", re.I)
# r8 (adversary f6977241 A7): a child stream kept in a variable (`$s = $p.StandardOutput` then `$s.ReadToEnd()`) waited unread.
# A child's stream is reached only as the runner reaches it (`.BaseStream.CopyToAsync(` into a spool, `.CurrentEncoding`), and a
# synchronous read to the end or by line is refused on any receiver.
_CHILD_STREAM_ELSEWHERE = re.compile(r"\.Standard(?:Output|Error)\b(?!\.BaseStream\.CopyToAsync\(|\.CurrentEncoding\b)", re.I)
_SYNC_READ_ANY = re.compile(r"\.(?:ReadToEnd|ReadLine|ReadBlock)(?:Async)?\(", re.I)
# r8 (adversary f6977241 A7): code built from text and run (`& ([scriptblock]::Create('$p.' + 'Wait' + 'ForExit()'))`).
_SCRIPT_FROM_TEXT = re.compile(
    r"\[\s*(?:System\.Management\.Automation\.)?ScriptBlock\s*\]|\.NewScriptBlock\(|\.Invoke(?:ReturnAsIs|WithContext)\("
    r"|(?<![\w-])(?:Invoke-Command|icm)(?![\w-])",
    re.I,
)
# Adversary r2 pass 1 A7: an infinite timeout (-1, [Timeout]::Infinite) is no bound, and a wait whose arguments start on a later
# line cannot be read here, so it is refused rather than trusted.
_INFINITE_WAIT = re.compile(r"(?:\.|::)(?:WaitForExit|Wait|WaitAll|WaitAny|WaitOne)\((?:[^()]|\([^()]*\))*?(?:(?<![\w.])-\s*1\b|Infinite)", re.I)
_SPLIT_WAIT = re.compile(r"(?:\.|::)(?:WaitForExit|Wait|WaitAll|WaitAny|WaitOne)\(\s*(?:`\s*)?$", re.I)
_KILL = re.compile(r"\.Kill\(", re.I)
_EMPTY_CATCH = re.compile(r"\bcatch\s*(?:\[[^\]]*\]\s*)*\{\s*\}", re.I)
# One line: `try { <x>.Kill($true) } catch { $<v> = "...$($_.Exception..." }`: the catch keeps the exception's text.
# r7 (adversary r6 f6328e0a A4): and <v> must be written out (Write-Host/-Output/-Warning/-Error or throw) in the same body.
_RECORDED_KILL = re.compile(r"try \{ \$[A-Za-z_][A-Za-z0-9_.]*\.Kill\(\$true\) \} catch \{ \$([A-Za-z_]+) \+?= \"[^\"]*\$\(\$_\.Exception\b")

# r7 (adversary r6 pass 0bf8e662 A4, f6328e0a A4, 689cc463 A5): the guard looked for spellings of -1, and -0x1, (- (1)),
# 0xFFFFFFFF, [int]::Parse('-1') and a variable holding -1 got through. A wait's timeout is now admitted only in a shape whose
# value cannot be negative, and everything else is refused:
# - a decimal literal (no sign, no hex: 0xFFFFFFFF is -1 to PowerShell);
# - `[int][Math]::Max(<decimal>, ...)` or `[Math]::Max(<decimal>, ...)`;
# - `[int]($X - $Y)` right after `$Y -le $X -and` (or -lt) on the same line, with $Y only ever assigned an [int]/[long] cast
#   (a string $Y compares as text) and $X itself admitted;
# - `$name`, where $name is a parameter with a [ValidateRange(<decimal>, <decimal>)] (PowerShell enforces it on every
#   assignment), a runspace parameter whose positional AddParameters value is admitted, or a variable whose every assignment
#   in the body is a plain `=` of an admitted value (no compound assignment, ++/--, foreach, [ref], *-Variable or list target).
_WAIT_CALL = re.compile(r"(?:\.|::)(WaitForExit|Wait|WaitAll|WaitAny|WaitOne)\(", re.I)
_DECIMAL = re.compile(r"[0-9]+")
_VARIABLE = re.compile(r"\$([A-Za-z_][A-Za-z0-9_]*)")
_GUARDED_DIFFERENCE = re.compile(r"\[int\]\(\s*\$([A-Za-z_][A-Za-z0-9_]*)\s+-\s+\$([A-Za-z_][A-Za-z0-9_]*)\s*\)", re.I)
_MAX_WITH_DECIMAL_FLOOR = re.compile(r"(?:\[int\])?\[Math\]::Max\(", re.I)
# r7 pass 1 A1: `function F([int]$x)` and `filter F(...)` declare parameters too (a new variable that shadows a ranged one).
_PARAM_BLOCK = re.compile(r"(?<![\w-])(?:param|(?:function|filter)\s+[\w-]+)\s*\(", re.I)
_ADD_SCRIPT_OPEN = re.compile(r"\.AddScript\(\s*\{\s*$", re.I)
_ADD_PARAMETERS = re.compile(r"\.AddParameters\(\s*@\(", re.I)
_CAST_INTEGER = re.compile(r"\[(?:int|long)\]", re.I)
# r8 (adversary f6977241 A6): the cmdlets (and their aliases) that address a variable by a name, which may be computed.
_VARIABLE_BY_NAME = re.compile(r"(?<![\w$.-])(?:(?:Set|New|Clear|Remove|Get)-Variable|sv|nv|clv|rv|gv|set)(?![\w-])", re.I)
# r8 (adversary f6977241 A6): a runspace parameter bound by name or one argument at a time is not read as a positional value.
_ADD_BY_NAME = re.compile(r"\.Add(?:Parameter|Argument)\(|\.AddParameters\(\s*@\{", re.I)
_UNREAD_TIMEOUT = "a timeout that is not read as a bound (a decimal, a range-checked parameter or a checked variable)"

RUNNER_START = "function Start-BoundedPipelineChild {"
RUNNER_WAIT = "function Wait-BoundedPipelineChild {"


def _closing(text: str, open_index: int) -> int | None:
    """Index of the bracket that closes text[open_index] (one of `([{`), skipping quoted text; None if it does not close."""
    depth = 0
    quote = ""
    index = open_index
    while index < len(text):
        char = text[index]
        if quote:
            if char == "`" and quote == '"':
                index += 1
            elif char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
            if depth == 0:
                return index
        index += 1
    return None


def _top_level(text: str, stops: str = ",") -> list[str]:
    """text split at each top-level character in `stops` (outside brackets and quotes)."""
    parts: list[str] = []
    depth = 0
    quote = ""
    start = 0
    index = 0
    while index < len(text):
        char = text[index]
        if quote:
            if char == "`" and quote == '"':
                index += 1
            elif char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif depth == 0 and char in stops:
            parts.append(text[start:index])
            start = index + 1
        elif char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
        index += 1
    parts.append(text[start:])
    return parts


def _statement(text: str) -> str:
    """The first statement of text: up to a top-level `;`, `|` or line break, or the bracket that closes an outer block."""
    depth = 0
    quote = ""
    index = 0
    while index < len(text):
        char = text[index]
        if quote:
            if char == "`" and quote == '"':
                index += 1
            elif char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char in "([{":
            depth += 1
        elif char in ")]}":
            if depth == 0:
                return text[:index]
            depth -= 1
        elif depth == 0 and char in ";|\n":
            return text[:index]
        index += 1
    return text


def _kill_recorded(code: str) -> bool:
    """r7 pass 1 A4: the Kill's catch only assigns the exception's text to $v, and the statements after it in the same block
    keep $v (an assignment that reads $v, or +=) until Write-Host/-Output/-Warning/-Error or throw writes it, with no
    return, break, continue, exit or throw before that and no branch around the write."""
    # r7 pass 2 A8: EVERY Kill on the line is one of these, each checked on its own.
    recorded = list(_RECORDED_KILL.finditer(code))
    return len(recorded) == len(_KILL.findall(code)) and all(_one_kill_recorded(code, match) for match in recorded)


def _one_kill_recorded(code: str, recorded: re.Match[str]) -> bool:
    v = re.escape(recorded.group(1))
    catch_open = code.index("} catch {", recorded.start()) + len("} catch ")
    catch_close = _closing(code, catch_open)
    if catch_close is None or not re.fullmatch(rf"\s*\${v}\s*\+?=\s*\"[^\"]*\"\s*", code[catch_open + 1 : catch_close], re.I):
        return False
    tail = code[catch_close + 1 :]
    for statement in _top_level(_block_tail(tail), ";"):
        text = statement.strip()
        if not text:
            continue
        # r8 (adversary f6977241 A9): Write-Host "`$kill" prints the literal text `$kill`, so the write (and a statement that
        # keeps the text) must READ $v: an unescaped reference outside single quotes.
        written = re.fullmatch(rf"(?:Write-(?:Host|Output|Warning|Error)|throw)\s+(\${v}|\"[^\"]*\")", text, re.I)
        if written and _reads(written.group(1), recorded.group(1)):
            return True
        if re.search(rf"\${v}\b", text, re.I):
            kept = re.fullmatch(rf"\${v}\s*(\+?)=\s*(.+)", text, re.I | re.S)
            if kept and (kept.group(1) == "+" or _keeps(kept.group(2).strip(), recorded.group(1))):
                continue
            return False
        # r7 pass 2 A8: a statement in between holds no block (a branch that can leave) and no control keyword.
        if "{" in text or re.search(r"\b(?:return|break|continue|exit|throw)\b", text, re.I):
            return False
    return False


def _reads(text: str, name: str) -> bool:
    """r8 (adversary f6977241 A9): text reads $name: a `$name` that is not escaped by a backtick, not inside single quotes, and
    not in a here-string (refused outright, it is not walked here)."""
    if "@'" in text or '@"' in text:
        return False
    quote = ""
    index = 0
    while index < len(text):
        char = text[index]
        if char == "`":
            index += 2
            continue
        if quote == "'":
            if char == "'":
                quote = ""
        elif char == "'" and not quote:
            quote = "'"
        elif char == '"':
            quote = "" if quote == '"' else '"'
        elif re.match(rf"\${re.escape(name)}(?![\w])", text[index:], re.I):
            return True
        index += 1
    return False


def _keeps(value: str, name: str) -> bool:
    """r8 pass 2 (adversary 39457f73 A7): `$kill = $kill.Length` reads $kill and keeps only a count. A statement keeps the note
    only as one double-quoted string that interpolates $name itself, outside every `$( )` (which could transform it)."""
    if not re.fullmatch(r"\"[^\"]*\"", value):
        return False
    plain = value
    while (start := plain.find("$(")) != -1:
        close = _closing(plain, start + 1)
        if close is None:
            return False
        plain = plain[:start] + plain[close + 1 :]
    return _reads(plain, name)


def _block_tail(text: str) -> str:
    """text up to the bracket that closes the block it sits in (quotes and inner brackets skipped)."""
    depth = 0
    quote = ""
    index = 0
    while index < len(text):
        char = text[index]
        if quote:
            if char == "`" and quote == '"':
                index += 1
            elif char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char in "([{":
            depth += 1
        elif char in ")]}":
            if depth == 0:
                return text[:index]
            depth -= 1
        index += 1
    return text


def _end_invoke_guarded(code: str, end: re.Match[str], body: str = "") -> bool:
    """r7 pass 1 A3: EndInvoke($x) sits inside the THEN block of `if ($x.AsyncWaitHandle.WaitOne(<t>)) {`.
    r7 pass 2 A5: and $x is not re-pointed at another invocation between the `{` and the EndInvoke."""
    name = re.escape(end.group(1))
    guard = rf"\bif\s*\(\s*\${name}\.AsyncWaitHandle\.WaitOne\([^()]*\)\s*\)\s*\{{"
    # r8 (adversary f6977241 A8): `Set-Variable pending -Value $other` re-pointed it by name, so ANY mention of the name between
    # the `{` and the EndInvoke (a `$` reference, a bare or quoted name, a `variable:` path) counts as a possible rebinding.
    rebound = rf"(?<![\w-]){name}(?![\w-])"
    # A function or another line can re-point it by name too, so a body that addresses variables by name (or spells this
    # name other than as a `$` reference anywhere) guards no EndInvoke.
    if _VARIABLE_BY_NAME.search(_code_only(body)) or re.search(r"variable:|PSVariable|SessionState", body, re.I):
        return False
    for mention in re.finditer(rebound, body, re.I):
        if not re.search(r"\$\{?(?:(?:script|global|local|private|variable):)?$", body[max(0, mention.start() - 12) : mention.start()], re.I):
            return False
    # r8 pass 2 (adversary 39457f73 A6): a function called in the block re-pointed `$script:pending`. Between the `{` and the
    # EndInvoke only `try {`, `[void]` and an assignment target may stand before the receiver, so no call runs in between.
    between = r"\s*(?:try\s*\{\s*)?(?:\$[A-Za-z_]\w*\s*=\s*)?(?:@\(\s*)?(?:\[void\]\s*)?\$[A-Za-z_]\w*"
    for match in re.finditer(guard, code, re.I):
        close = _closing(code, match.end() - 1)
        segment = code[match.end() : end.start()]
        if close is not None and match.end() <= end.start() < close and not re.search(rebound, segment, re.I) and re.fullmatch(between, segment):
            return True
    return False


def _code_only(code: str) -> str:
    """code with the text of every quoted string blanked; a `$( ... )` inside double quotes is code and stays."""
    out = list(code)
    index = 0
    while index < len(code):
        char = code[index]
        if char == "'":
            end = code.find("'", index + 1)
            end = len(code) - 1 if end == -1 else end
            for blank in range(index + 1, end):
                out[blank] = " "
            index = end + 1
        elif char == '"':
            index += 1
            while index < len(code) and code[index] != '"':
                if code[index] == "`":
                    out[index] = " "
                    if index + 1 < len(code):
                        out[index + 1] = " "
                    index += 2
                elif code.startswith("$(", index):
                    close = _closing(code, index + 1)
                    close = len(code) - 1 if close is None else close
                    inner = _code_only(code[index + 2 : close])
                    out[index + 2 : close] = list(inner)
                    index = close + 1
                else:
                    out[index] = " "
                    index += 1
            index += 1
        else:
            index += 1
    return "".join(out)


# r7 pass 2 (adversary 74b9f100 A7): a wait reached without a literal call `.<Name>(` is not read, so it is refused: the method
# taken as a value (`$p.WaitForExit` then `.Invoke()`), a member called by a computed or quoted name (`$p.'WaitForExit'()`,
# `$p.$name()`), a member name handed to a cmdlet (`ForEach-Object -MemberName`), code built from text (Invoke-Expression), and
# the waiting cmdlets (Wait-Process/-Job/-Event with no -Timeout, any `-Wait` switch such as Start-Process -Wait).
_WAIT_NAMES = r"(?:WaitForExit|WaitAll|WaitAny|WaitOne|Wait|EndInvoke|GetResult|ReadToEnd(?:Async)?)"
_UNREAD_WAIT_SHAPES = (
    (re.compile(rf"(?:\.|::)\s*{_WAIT_NAMES}(?![\w-])(?!\s*\()", re.I), "a wait method taken as a value is not read as bounded"),
    (re.compile(r"(?<![\w$.:-])(?:WaitForExit|WaitAll|WaitAny|WaitOne|EndInvoke|GetResult|ReadToEnd(?:Async)?)(?![\w-])", re.I), "a wait method named outside a call is not read as bounded"),
    (re.compile(r"(?<!\.)(?:\.(?!\.)|::)\s*(?:'|\"|\$|\()", re.I), "a member reached by a computed or quoted name is not read"),
    (re.compile(r"\.Invoke(?:Member)?\(|(?<![\w-])-MemberName(?![\w-])|(?<![\w-])(?:Invoke-Expression|iex)(?![\w-])", re.I), "a call built at run time is not read"),
    # r8 pass 2 (adversary 39457f73 A4): the built-in alias wjb is Wait-Job.
    (re.compile(r"(?<![\w-])(?:Wait-(?:Process|Job|Event)|wjb)(?![\w-])(?![^;|\n]*-Timeout\s+[0-9]+)", re.I), "a Wait- cmdlet with no -Timeout waits without a bound"),
    (re.compile(r"(?<![\w$-])-Wait(?![\w-])", re.I), "a -Wait switch waits without a bound"),
)


class _Body:
    """The code of one `run:` body, read once: its lines, the joined text and every declared parameter."""

    def __init__(self, lines: list[str]) -> None:
        self.lines = lines
        self.text = "\n".join(lines)
        # name (lower case) -> [(declaration, the positional AddParameters value bound to it, or None)]
        self.params: dict[str, list[tuple[str, str | None]]] = {}
        # (start, end) of every parameter list: a default there is read with its declaration, not as an assignment.
        self.param_spans: list[tuple[int, int]] = []
        for match in _PARAM_BLOCK.finditer(self.text):
            close = _closing(self.text, match.end() - 1)
            if close is None:
                continue
            self.param_spans.append((match.end(), close))
            entries = _top_level(self.text[match.end() : close])
            bound: list[str] | None = None
            opener = _ADD_SCRIPT_OPEN.search(self.text[: match.start()])
            if opener and not _ADD_BY_NAME.search(self.text):
                # r8 pass 2 (adversary 39457f73 A5): the first AddParameters after the declaration may belong to another
                # runspace (`$unused.AddParameters(@(1))`). The values are read only from an AddParameters chained straight
                # onto this AddScript(...), and only in a body with no free-standing AddParameters call.
                script_close = _closing(self.text, opener.start() + len(".AddScript"))
                chained = sum(1 for _ in re.finditer(r"\}\s*\)\s*\.AddParameters\(", self.text, re.I))
                free = len(re.findall(r"\.AddParameters\(", self.text, re.I)) - chained
                call = (
                    _ADD_PARAMETERS.match(self.text, script_close + 1)
                    if script_close is not None and free == 0 else None
                )
                end = _closing(self.text, call.end() - 1) if call else None
                if call and end is not None:
                    bound = _top_level(self.text[call.end() : end])
            for position, entry in enumerate(entries):
                name = re.search(r"\$([A-Za-z_][A-Za-z0-9_]*)\s*(?:=|$)", entry.strip())
                if name:
                    value = bound[position] if bound is not None and len(bound) == len(entries) else None
                    self.params.setdefault(name.group(1).lower(), []).append((entry, value))

    def assignments(self, name: str) -> list[tuple[str, str]] | None:
        """(operator, right-hand side) of every assignment to $name, or None if the body binds it some other way."""
        n = re.escape(name)
        # r8 (adversary f6977241 A6): `$variable:t = -1` assigns $t through the variable drive.
        ref = rf"\$(?:\{{)?(?:(?:script|global|local|private|variable):)?{n}(?:\}})?(?![\w])"
        # r8 (adversary f6977241 A6): `sv t (-1)` (the Set-Variable alias) and `.AddParameter('t', (-1))` bind $t by its NAME.
        # Any spelling of the name that is not a `$` reference (a bare word, a quoted name, a `variable:` path) is a binding the
        # guard does not read, and a body that addresses variables by a name it computes (the *-Variable cmdlets and their
        # aliases, PSVariable, SessionState) can bind any of them, so nothing is admitted in it.
        for mention in re.finditer(rf"(?<![\w-]){n}(?![\w-])", self.text, re.I):
            before = self.text[max(0, mention.start() - 12) : mention.start()]
            if not re.search(r"\$\{?(?:(?:script|global|local|private|variable):)?$", before, re.I):
                return None
        if _VARIABLE_BY_NAME.search(_code_only(self.text)) or re.search(r"variable:|PSVariable|SessionState", self.text, re.I):
            return None
        rebinds = (
            rf"{ref}\s*(?:\+\+|--)", rf"(?:\+\+|--)\s*{ref}", rf"\bforeach\s*\(\s*{ref}", rf"\[ref\]\s*{ref}",
            rf"(?:Set|New|Clear|Remove)-Variable\b[^;\n]*\b{n}\b", rf"-(?:Out|Error|Warning|Information|Pipeline)Variable\s*:?\s*{n}\b",
            rf"(?:{ref}\s*,(?:\s*\$[\w:]+\s*,)*\s*\$[\w:]+|\$[\w:]+\s*,(?:\s*\$[\w:]+\s*,)*\s*{ref})\s*=(?!=)",
        )
        if any(re.search(pattern, self.text, re.I) for pattern in rebinds):
            return None
        found: list[tuple[str, str]] = []
        for match in re.finditer(rf"{ref}\s*([-+*/%]?)=(?!=)", self.text, re.I):
            if any(start <= match.start() < end for start, end in self.param_spans):
                continue
            found.append((match.group(1), _statement(self.text[match.end() :])))
        return found

    def admitted(self, expr: str, prefix: str = "", seen: frozenset[str] = frozenset()) -> bool:
        """True only if the timeout expression `expr` (with `prefix`, the code before the call on its line) cannot be negative."""
        expr = expr.strip()
        if _DECIMAL.fullmatch(expr):
            return True
        variable = _VARIABLE.fullmatch(expr)
        if variable:
            return self._admitted_variable(variable.group(1), seen)
        difference = _GUARDED_DIFFERENCE.fullmatch(expr)
        if difference:
            whole, part = difference.groups()
            # r8 (adversary f6977241 A5): `$true -or $e -le $t -and <wait>` ends with the comparison too, and -or and -and share
            # one precedence, so the wait ran with a negative difference. The comparison must OPEN its expression (right after
            # `(`, `{`, `;` or an assignment's `=`), so nothing before it can make the left side of -and true.
            # r8 pass 2 (adversary 39457f73 A3): not the start of a line: `$true -or` on the line before continues the same
            # expression, and only the current line is read here.
            guard = rf"[(;{{=]\s*\${re.escape(part)}\s+-l[et]\s+\${re.escape(whole)}\s+-and\s+[\w$.\[\]]*$"
            casts = self.assignments(part)
            return (
                bool(re.search(guard, prefix, re.I)) and bool(casts) and part.lower() not in self.params
                and all(op == "" and _CAST_INTEGER.match(value.strip()) for op, value in casts)
                and self._admitted_variable(whole, seen)
            )
        floor = _MAX_WITH_DECIMAL_FLOOR.match(expr)
        if floor and _closing(expr, floor.end() - 1) == len(expr) - 1:
            return bool(_DECIMAL.fullmatch(_top_level(expr[floor.end() : -1])[0].strip()))
        return False

    def _admitted_variable(self, name: str, seen: frozenset[str]) -> bool:
        key = name.lower()
        if key in seen:
            return False
        seen = seen | {key}
        assigned = self.assignments(name)
        if assigned is None or not all(op == "" and self.admitted(value, "", seen) for op, value in assigned):
            return False  # r7 pass 1 A1: an assignment in a child scope makes a new variable that no range checks
        declared = self.params.get(key)
        if not declared:
            return bool(assigned)
        for entry, value in declared:
            # r7 pass 1 A1: PowerShell does not validate a default, so the default must be admitted on its own.
            default = re.search(rf"\${re.escape(name)}\s*=(.*)$", entry, re.I | re.S)
            if default and not self.admitted(default.group(1), "", seen):
                return False
            if not (_ranged(entry, name) or (value is not None and self.admitted(value, "", seen))):
                return False
        return True


_ATTRIBUTE = re.compile(r"\[\s*([A-Za-z][\w.]*)\s*(?:\(([^()'\"]*)\))?\s*\]\s*")
_INTEGER_TYPES = {"int", "long", "int32", "int64", "system.int32", "system.int64"}


def _ranged(entry: str, name: str) -> bool:
    """r7 pass 2 A6: the declaration is only attributes, then $name: an [int]/[long] type and a real
    [ValidateRange(<decimal>, <decimal>)] among them (a range spelled inside a string, or on an untyped parameter, is none)."""
    text = entry.strip()
    attributes: list[tuple[str, str | None]] = []
    index = 0
    while (attribute := _ATTRIBUTE.match(text, index)) is not None:
        attributes.append((attribute.group(1).lower(), attribute.group(2)))
        index = attribute.end()
    if not re.match(rf"\${re.escape(name)}(?![\w])", text[index:], re.I):
        return False
    typed = any(kind in _INTEGER_TYPES and arguments is None for kind, arguments in attributes)
    ranged = any(
        kind in ("validaterange", "validaterangeattribute", "system.management.automation.validaterangeattribute")
        and arguments is not None and re.fullmatch(r"\s*[0-9]+\s*,\s*[0-9]+\s*", arguments)
        for kind, arguments in attributes
    )
    return typed and ranged


def _strip_comment(line: str) -> str:
    """line without a trailing `# ...` comment: a `#` outside quotes that starts a token (at the start, or after a space, a tab,
    `;`, `{`, `}`, `(` or `|`) begins a comment in PowerShell, and an inline `<# ... #>` is cut out."""
    quote = ""
    index = 0
    while index < len(line):
        char = line[index]
        if quote:
            if char == "`" and quote == '"':
                index += 1
            elif char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char == "<" and line.startswith("<#", index):
            # r8 pass 2 (adversary 39457f73 A4): an inline block comment `<# -Timeout 1 #>` is not code either; one that does
            # not close on this line runs to its end.
            close = line.find("#>", index + 2)
            if close == -1:
                return line[:index]
            line = line[:index] + " " + line[close + 2 :]
            continue
        elif char == "#" and (index == 0 or line[index - 1] in " \t;{}(|"):
            return line[:index]
        index += 1
    return line


def unbounded_waits(body: str) -> list[str]:
    """`<line n>: <reason>` for each wait with no bound, and each swallowed Kill failure, in one `run:` body.

    r9: a reader of the pinned runner and its mutations, not a judge of arbitrary PowerShell (passes 19-22 found spellings it
    does not model). Workflow text other than the pinned runner is judged by blocking_names.
    """
    found: list[str] = []
    kills = bool(_KILL.search(body))
    # r8 (adversary f6977241 A6, A7): a trailing comment is not code (`Wait-Job -Job $j # -Timeout 1` has no timeout, and a
    # commented `.AddParameters(@(1))` binds nothing), so it is cut before the line is read.
    code_of = [_strip_comment(line).strip(" \t") for line in budget._ps_lines(body)]
    parsed = _Body([code for code in code_of if not budget._is_dropped(code)])
    for number, code in enumerate(code_of, start=1):
        if budget._is_dropped(code):
            continue
        line_start = len(found)
        for pattern, reason in (
            (_PARAMETERLESS_WAIT, "WaitForExit() has no bound"),
            (_PARAMETERLESS_TASK_WAIT, "Wait() has no bound"),
            (_WAIT_ALL_WITHOUT_TIMEOUT, "WaitAll without a timeout"),
            (_TOKEN_ONLY_WAIT, "a wait on a cancellation token alone has no bound"),
            (_GET_RESULT, "GetAwaiter().GetResult() waits without a bound"),
            (_SYNC_STREAM_READ, "a child stream read to its end waits for every descendant without a bound"),
            (_CHILD_STREAM_ELSEWHERE, "a child stream reached other than by CopyToAsync into a spool is not read as bounded"),
            (_SYNC_READ_ANY, "a synchronous read to the end or by line waits without a bound"),
            (_SCRIPT_FROM_TEXT, "a script block built or invoked at run time is not read"),
            (_INFINITE_WAIT, "an infinite timeout is no bound"),
            (_SPLIT_WAIT, "a wait whose arguments are on a later line is not read as bounded"),
        ):
            if pattern.search(code):
                found.append(f"{number}: {reason}")
        code_text = _code_only(code)
        for pattern, reason in _UNREAD_WAIT_SHAPES:
            if pattern.search(code_text):
                found.append(f"{number}: {reason}")
        for call in _WAIT_CALL.finditer(code):
            close = _closing(code, call.end() - 1)
            timeout = 1 if call.group(1).lower() in ("waitall", "waitany") else 0
            arguments = _top_level(code[call.end() : close]) if close is not None else []
            if close is None or len(arguments) <= timeout or not arguments[timeout].strip():
                # r7 pass 1 A2: arguments continued on a later line (a backtick), or WaitAll with one nested argument.
                if len(found) == line_start:
                    found.append(f"{number}: {_UNREAD_TIMEOUT}")
                break
            if not parsed.admitted(arguments[timeout], code[: call.start()]):
                found.append(f"{number}: {_UNREAD_TIMEOUT}")
                break
        ends = len(_END_INVOKE.findall(code))
        if ends != sum(1 for end in _END_INVOKE_OF.finditer(code) if _end_invoke_guarded(code, end, parsed.text)):
            found.append(f"{number}: EndInvoke without a bounded WaitOne first waits without a bound")
        if kills and _EMPTY_CATCH.search(code):
            found.append(f"{number}: an empty catch in a body that kills a child discards the failure")
        if _KILL.search(code) and not _kill_recorded(code):
            found.append(f"{number}: a Kill whose failure is not recorded")
    return found


# r9 (adversary ad2f5e85 A4-A10): passes 19-22 each found 6-10 more spellings that unbounded_waits admitted. It reads arbitrary
# PowerShell with regexes and asks whether a timeout is a bound, so every unread spelling (a shadowing parameter, a comment, a
# cast, a hex literal, a property, a YAML scalar style) admitted a wait. The guard over workflow text now asks a question
# that can be answered exactly:
# - the bounded runner (Start-/Wait-BoundedPipelineChild) is the one place a workflow waits on or kills a child. Its two copies
#   in tests.yml must hash to RUNNER_SHA256; EXPECTED_STEP_BODY also pins the pipeline copy line by line, and the parity copy
#   must equal it. unbounded_waits reads that pinned text and its mutations only;
# - every other byte of every workflow file is read as raw text (no YAML and no PowerShell reading, so no comment, anchor,
#   alias, scalar style, value or parameter can change what is read), and a closed list of names that block, kill or run
#   code built at run time is refused wherever it appears, whatever its arguments. A line that both YAML and PowerShell can
#   only read as a comment is the one exception (see _comment_only).
# Scope: a name as it is written in the file, compared the way PowerShell compares names (backtick escapes dropped,
# OrdinalIgnoreCase, any dash). A name assembled at run time ('Wait' + 'ForExit') is outside it, like a native command or
# Start-Sleep, which can already hold any step; the job's timeout-minutes bounds those.
# The dedented runner_block text. A change to the runner is a change to this pin, made with the behaviour tests below.
RUNNER_SHA256 = "5aaf334c4b6e01057f96a46fad058a9429b528cfb273fedfa7a3d0f45df66f5a"
BLOCKING_NAMES = (
    # Waits on a process, task, handle, thread, runspace or job.
    "WaitForExit", "WaitForExitAsync", "WaitOne", "WaitAll", "WaitAny", "Wait", "WaitAsync", "SignalAndWait", "SpinUntil",
    "EndInvoke", "GetResult", "GetAwaiter", "Join", "Thread",
    "Wait-Job", "wjb", "Wait-Process", "Wait-Event", "Wait-Debugger", "Read-Host", "ReadKey",
    # Reads of a child's stream, or a read to the end or by line of any stream.
    "StandardOutput", "StandardError", "StandardInput", "ReadToEnd", "ReadToEndAsync", "ReadLine", "ReadLineAsync",
    "ReadBlock", "ReadBlockAsync",
    # A kill outside the runner records nothing (r9 pass dd7ab741 A4: and the cmdlets, aliases and tools that kill).
    "Kill", "Stop-Process", "spps", "taskkill", "Stop-Job", "spjb", "pkill", "killall",
    # Code built or run at run time.
    "Invoke-Expression", "iex", "Invoke-Command", "icm", "Invoke", "InvokeScript", "InvokeReturnAsIs", "InvokeWithContext",
    "ScriptBlock", "NewScriptBlock", "AddScript", "AddCommand",
)
_DASHES = str.maketrans({"–": "-", "—": "-", "―": "-"})


def _fold(text: str) -> str:
    """Text as PowerShell compares names: backtick escapes dropped, any dash read as `-`, each character upper-cased.

    A character whose upper case is more than one character (ß) is kept as it is: OrdinalIgnoreCase compares one character with
    one character. GuardNameFoldOracleTests checks against .NET's own OrdinalIgnoreCase that every character it equates with a
    letter folds to that letter. Python also folds a few look-alikes .NET keeps apart (U+0131 to I): those are refused too.
    """
    return "".join(c if len(c.upper()) != 1 else c.upper() for c in text.replace("`", "").translate(_DASHES))


_BLOCKING = re.compile(
    r"(?<![A-Z0-9_$-])(?:" + "|".join(re.escape(_fold(name)) for name in sorted(BLOCKING_NAMES, key=len, reverse=True)) + r")(?![A-Z0-9_-])"
    # Result is also an English word: `echo "route result: $X"` is text. A `Result:` is no member access, call or argument a
    # cmdlet could read as the property (PowerShell has no `.Result:`), so that one spelling is the only one not refused.
    r"|(?<![A-Z0-9_$-])RESULT(?![A-Z0-9_-])(?!:(?!:))"
    # A switch that abbreviates -Wait (Start-Process, Receive-Job, Get-Job ... -Wai), other than the runner's -WaitMilliseconds;
    # r9 pass ccb45746 A3: and any word that starts with Wai, which a splatted key (@{ Wai = $true }) binds to -Wait.
    r"|(?<![A-Z0-9_$-])-?WAI(?!TMILLISECONDS(?![A-Z0-9_-]))[A-Z0-9_]*(?![A-Z0-9_-])"
)
# A GitHub expression's `needs.<job>.result` is a job status (success, failure, ...), never a Task's Result. r9 pass dd7ab741
# A2: only when it is the expression's own reference; inside a '...' literal it is text GitHub writes into the script.
# r11 pass 3294e417 A5: the index form `needs['<job>'].result` too, and an expression written over several lines.
# r12 pass 3a163ba0 A1: a '...' literal is passed over whole (a `''` inside it is two literals back to back), so a `}}` in one
# does not end the expression; an expression whose literal is never closed is not matched, and its references stay refused.
_JOB_RESULT = re.compile(r"\$\{\{(?:'[^']*'|[^'])*?\}\}", re.S)
# r12 (adversary fbf9f53e A3): the status read by index too (`needs['<job>']['result']`, `needs.<job>['result']`), the object
# filter `needs.*.result` (contains(needs.*.result, 'failure')), and blanks inside a bracket. group(1) is the job reference,
# group(2) the property; an index must be closed. (The index without its quotes is how _unquoted's view writes it; the view as
# written still reads every quote.)
_NEEDS_JOB = r"(?:\.[A-Z0-9_-]+|\.\*|\[\s*'[A-Z0-9_-]+'\s*\]|\[\s*[A-Z0-9_-]+\s*\])"
_NEEDS_RESULT = re.compile(
    r"(NEEDS" + _NEEDS_JOB + r")(\.RESULT(?![A-Z0-9_-])|\[\s*'RESULT'\s*\]|\[\s*RESULT\s*\])", re.I
)
_RESULT_WORD = re.compile("RESULT", re.I)
# Characters that, right before `needs`, make it shell text rather than the expression's own context ($needs, .needs, a
# backtick, a closing bracket, a quote): a span over several lines can be opened by a `${{` in a YAML comment, which GitHub
# never reads, so there only a reference no shell can read as a member access is renamed.
_NOT_A_CONTEXT = re.compile(r"[\w$.:@`\\})\]'\"‘’‚‛“”„-]")
# Characters that end a line for YAML 1.1 or PowerShell, or make one YAML line two PowerShell lines.
_HIDDEN_BREAK = re.compile(r"[\r\v\f\x1c-\x1e\x85  ]")
# r9 pass dd7ab741 A1: a quote on a `#` line can close a string opened on an earlier line, and what follows is code. Every quote
# PowerShell accepts (it reads the typographic ones as ' and "), and the backtick (bash command substitution).
_QUOTES = "'\"`‘’‚‛“”„"
# r9 pass dd7ab741 A3: escapes that write a letter. PowerShell's `u{hex} in a double-quoted string; YAML's \xHH, \uHHHH and
# \UHHHHHHHH in a double-quoted scalar.
_ESCAPE = re.compile(r"`u\{([0-9A-Fa-f]{1,6})\}|\\x([0-9A-Fa-f]{2})|\\u([0-9A-Fa-f]{4})|\\U([0-9A-Fa-f]{8})")


def _decoded(text: str) -> str:
    def one(match: re.Match[str]) -> str:
        code = int(next(group for group in match.groups() if group), 16)
        return chr(code) if code <= 0x10FFFF and not 0xD800 <= code <= 0xDFFF else match.group(0)

    return _ESCAPE.sub(one, text)


def _decodings(view: str) -> list[str]:
    """The view, then it decoded again until nothing changes.

    r10 (adversary 58314be1 A5): no cap on the number of decodes (six \\x5c in a chain hid the name). Each decode that changes
    the text writes one character for at least four (\\xHH, `u{h}), so there are at most len(view) // 3 + 1 texts.
    """
    texts = [view]
    while _decoded(texts[-1]) != texts[-1]:
        texts.append(_decoded(texts[-1]))
    return texts


def _separated(text: str) -> str:
    """The text with each backslash escape read as spaces.

    r10 (adversary 6a816f2c A1): a one-character backslash escape writes a separator (YAML \\n \\t \\0 \\_ \\N \\L \\P, bash
    $'\\cJ' and $'\\012'), so in `;\\nWait-Job` the name sat right after a letter and its boundary check did not see it. Here
    the backslash and the character after it (or a `c` and its letter, or up to three octal digits) are blanked, whatever the
    escape writes. Overlapping escapes are all blanked (`\\\\nWait` too): that only refuses more. A PowerShell backtick escape
    is left alone: it writes a separator only inside a double-quoted string, which is data, and a backtick inside a name
    (W`ait) must stay readable here when a backslash escape comes before it.
    """
    out = list(text)
    for index, char in enumerate(text):
        if char != "\\":
            continue
        rest = text[index + 1 : index + 4]
        octal = len(rest) - len(rest.lstrip("01234567"))
        span = 3 if rest[:1] == "c" else max(2, 1 + octal)
        out[index : index + span] = " " * len(out[index : index + span])
    return "".join(out)


def _unquoted(text: str) -> str:
    """The text with each quote, a `$` right before one, and each backslash removed.

    r11 (adversary 3294e417 A4): bash's quote removal reads `wa\\it`, `w''ait` and `w$'a'it` as wait, and PowerShell reads
    `Wa''it-Job` and `W'ait-Job'` as Wait-Job (GuardQuotedNameOracleTests checks PowerShell's parser). A backtick is already
    dropped by _fold.
    """
    return _UNQUOTE.sub("", text)


_UNQUOTE = re.compile(r"\$?[" + re.escape(_QUOTES.replace("`", "")) + r"]|\\")

# r12 (r11 OPEN, BOUNDED-WAIT-GUARD-BASH-BRACE-EXPANSION-1): bash expands `w{a,}it` to the words `wait wit` before it runs
# anything, so a name can be written in pieces. _braced reads each word of a line as bash's brace expansion does (bash manual
# 3.5.1, and braces.c's brace_gobbler for the edge cases):
# - a word ends at a blank outside quotes; '...', "..." and `...` (a backslash escapes inside the last two), a backslash
#   escape, ${...}, $(...), <(...) and >(...) are passed over, so no brace in them opens or closes a group;
# - a `{` opens a group whose `}` is the first one at the same level after a comma or a `..` at that level (a `}` before
#   either is text: `{a}b,c}` is one group). With no such `}`, the search goes on after that `{`;
# - a group holding a comma gives one word per top-level alternative, each expanded in turn; `{x..y}` / `{x..y..incr}` (two
#   integers, or two letters) gives the sequence; any other group is text, its inside unexpanded;
# - the preamble and the postscript go on every word (left to right, the postscript is expanded on its own).
# A line can continue a quote opened on an earlier line, so the line is also read as starting inside each quote. A line whose
# words would give more than _BRACE_WORDS words, or groups nested past _BRACE_DEPTH, is refused as unread (BRACE_UNREAD),
# never skipped. GuardBraceExpansionOracleTests checks this against bash itself.
_BRACE_WORDS = 4096
BRACE_UNREAD = "BRACE EXPANSION PAST 4096 WORDS IS NOT READ"
# r12 pass 008a6e51 A4: ASCII digits only, as bash's strtoimax reads them (Python's \d also takes ١ and １).
_INTEGER_SEQUENCE = re.compile(r"([+-]?[0-9]+)\.\.([+-]?[0-9]+)(?:\.\.([+-]?[0-9]+))?")
_CHARACTER_SEQUENCE = re.compile(r"([A-Za-z])\.\.([A-Za-z])(?:\.\.([+-]?[0-9]+))?")


class _BraceCap(Exception):
    pass


_INT64 = 2**63


def _bash_integer(text: str) -> int | None:
    """A sequence end or step as bash's legal_number reads it, or None past Int64 (bash then reads the group as text).

    r12 pass 3a163ba0 A2: the digits are counted before any conversion, so no spelling (4301 nines, 4400 leading zeros)
    reaches Python's int() limit.
    """
    digits = text.lstrip("+-").lstrip("0") or "0"
    if len(digits) > 19:
        return None
    value = -int(digits) if text.startswith("-") else int(digits)
    return value if -_INT64 <= value < _INT64 else None


def _sequence(inner: str) -> list[str] | None:
    """The words of a sequence expression's inside (`a..e`, `1..10..3`), or None when it is not one."""
    integers = _INTEGER_SEQUENCE.fullmatch(inner)
    characters = None if integers else _CHARACTER_SEQUENCE.fullmatch(inner)
    match = integers or characters
    if match is None:
        return None
    step = _bash_integer(match.group(3)) if match.group(3) else 1
    # bash cannot take the absolute value of the Int64 minimum, and reads that group as text.
    if step is None or step == -_INT64:
        return None
    step = abs(step) or 1
    if integers:
        first, last = _bash_integer(match.group(1)), _bash_integer(match.group(2))
        if first is None or last is None:
            return None
    else:
        first, last = ord(match.group(1)), ord(match.group(2))
    # A group whose end minus start overflows Int64 is text to bash (GuardBraceExpansionOracleTests checks these bounds against
    # bash). A larger count is refused below, never read as text.
    if not -_INT64 <= last - first < _INT64:
        return None
    if abs(last - first) // step + 1 > _BRACE_WORDS:
        raise _BraceCap
    values = range(first, last + (1 if last >= first else -1), step if last >= first else -step)
    if characters:
        return [chr(value) for value in values]
    # bash pads every word to the wider end when either end is written with a leading zero.
    padded = any(len(end.lstrip("+-")) > 1 and end.lstrip("+-").startswith("0") for end in match.group(1, 2))
    width = max(len(end.lstrip("+")) for end in match.group(1, 2)) if padded else 0
    return [f"{value:0{width}d}" if width else str(value) for value in values]


# Groups nested deeper than this are refused as unread (BRACE_UNREAD) rather than read by a deeper recursion.
_BRACE_DEPTH = 50


def _passed_over(text: str, k: int, nesting: int = 0) -> int:
    """The index after a quoted span, an escape, or a ${...} / $(...) / <(...) / >(...) that starts at k; k when none does.

    Inside an expansion, quotes, escapes and further expansions are passed over too; nested past _BRACE_DEPTH is _BraceCap.
    """
    c, after = text[k], text[k + 1 : k + 2]
    if c == "\\":
        return min(k + 2, len(text))
    if c == "'":
        end = text.find("'", k + 1)
        return len(text) if end < 0 else end + 1
    if c in "\"`":
        j = k + 1
        while j < len(text) and text[j] != c:
            j += 2 if text[j] == "\\" else 1
        return min(j + 1, len(text))
    if after and ((c == "$" and after in "{(") or (c in "<>" and after == "(")):
        if nesting >= _BRACE_DEPTH:
            raise _BraceCap
        opener, closer, level, j = after, "}" if after == "{" else ")", 1, k + 2
        while j < len(text):
            skip = _passed_over(text, j, nesting + 1)
            if skip != j:
                j = skip
                continue
            if text[j] == opener:
                level += 1
            elif text[j] == closer:
                level -= 1
                if level == 0:
                    return j + 1
            j += 1
        return len(text)
    return k


def _brace_open(text: str, start: int) -> int:
    """Index of the first `{` at or after start that can open a group (outside quotes, escapes and ${...}), or -1."""
    k, level = start, 0
    while k < len(text):
        skip = _passed_over(text, k)
        if skip != k:
            k = skip
            continue
        if text[k] == "{":
            if level == 0:
                return k
            level += 1
        elif text[k] == "}" and level:
            level -= 1
        k += 1
    return -1


def _brace_close(text: str, open_at: int) -> int:
    """Index of the `}` that closes the group opened at open_at, or -1 (see the r12 note above _BRACE_WORDS)."""
    k, level, separators = open_at + 1, 0, 0
    while k < len(text):
        skip = _passed_over(text, k)
        if skip != k:
            k = skip
            continue
        c = text[k]
        if c == "}" and level == 0 and separators:
            return k
        if c == "{":
            level += 1
            if level > _BRACE_DEPTH:
                raise _BraceCap
        elif c == "}" and level:
            level -= 1
        elif level == 0 and (c == "," or (text[k : k + 2] == ".." and text[k + 2 : k + 3] != "}")):
            separators += 1
        k += 1
    return -1


def _alternatives(amble: str) -> list[str]:
    """The group's inside cut at each comma outside quotes and inner groups."""
    pieces, k, start, level = [], 0, 0, 0
    while k < len(amble):
        skip = _passed_over(amble, k)
        if skip != k:
            k = skip
            continue
        if amble[k] == "{":
            level += 1
        elif amble[k] == "}" and level:
            level -= 1
        elif amble[k] == "," and level == 0:
            pieces.append(amble[start:k])
            start = k + 1
        k += 1
    return pieces + [amble[start:]]


def _brace_words(word: str, nesting: int = 0) -> list[str]:
    """bash's brace expansion of one word (see the r12 note above _BRACE_WORDS); raises _BraceCap past the bounds.

    Left to right: each group multiplies the words so far by its alternatives, which is bash's preamble, then each
    alternative, then the postscript expanded on its own. Only an alternative is expanded by a nested call.
    """
    if nesting > _BRACE_DEPTH:
        raise _BraceCap
    words, rest, start = [""], word, 0
    while True:
        open_at = _brace_open(rest, start)
        close_at = -1 if open_at < 0 else _brace_close(rest, open_at)
        if open_at < 0:
            return [each + rest for each in words]
        if close_at < 0:
            start = open_at + 1  # no group here: look for one after this `{`
            continue
        amble = rest[open_at + 1 : close_at]
        # bash expands the alternatives when the inside holds a comma anywhere that no backslash escapes.
        if "," in re.sub(r"\\.", "", amble, flags=re.S):
            alternatives = [each for piece in _alternatives(amble) for each in _brace_words(piece, nesting + 1)]
        else:
            alternatives = _sequence(amble)
            if alternatives is None and not rest[close_at + 1 :]:
                return [each + rest for each in words]  # nothing after a group that is text: the rest is text
            if alternatives is None:
                alternatives = ["{" + amble + "}"]  # text, its inside unexpanded; the postscript still expands
        if len(words) * len(alternatives) > _BRACE_WORDS:
            raise _BraceCap
        words = [each + rest[:open_at] + alternative for each in words for alternative in alternatives]
        rest, start = rest[close_at + 1 :], 0


def _shell_words(text: str) -> list[str]:
    """The text cut into words and the blanks between them: a blank inside quotes or ${...} does not end a word."""
    pieces, k, start = [], 0, 0
    while k < len(text):
        skip = _passed_over(text, k)
        if skip != k:
            k = skip
            continue
        if text[k] in " \t":
            end = k
            while end < len(text) and text[end] in " \t":
                end += 1
            pieces += [text[start:k], text[k:end]]
            start = k = end
            continue
        k += 1
    return pieces + [text[start:]]


# More substitutions than this on one line are refused as unread (BRACE_UNREAD).
_SUBSTITUTIONS = 64


def _substitutions(text: str) -> list[str]:
    """The inside of every $(...), <(...), >(...) and `...` in the text, at any depth and inside double quotes too.

    r12 pass 008a6e51 A2: bash reads each as a command line of its own, so `echo $(printf %s wa{i,}t)` runs printf with
    `wait wat`, while the line's own reading passes the substitution over. Single quotes are not honoured here, and every
    backtick opens one: that only adds readings.
    """
    insides = []
    for k, c in enumerate(text):
        if text[k : k + 2] in ("$(", "<(", ">("):
            end = _passed_over(text, k)
            insides.append(text[k + 2 : end - 1 if text[end - 1 : end] == ")" else end])
        elif c == "`":
            end = text.find("`", k + 1)
            insides.append(text[k + 1 : len(text) if end < 0 else end])
        if len(insides) > _SUBSTITUTIONS:
            raise _BraceCap
    return insides


def _braced(text: str) -> list[str]:
    """The line with each word replaced by its brace expansion's words, joined by a blank: read as written, and as
    starting inside each quote (a quote opened on an earlier line); and the same for the inside of each substitution
    (_substitutions). Only a reading that expanded something is returned (a quote put before a line is no name character).
    Raises _BraceCap past _BRACE_WORDS words in one reading."""
    readings = []
    sources = [text] + [inside for inside in _substitutions(text) if "{" in inside and ("," in inside or ".." in inside)]
    for source, opened in ((source, opened) for source in sources for opened in ("", "'", '"', "`")):
        pieces = _shell_words(opened + source)
        total = 0
        for index, piece in enumerate(pieces):
            if "{" in piece:
                words = _brace_words(piece)
                total += len(words)
                if total > _BRACE_WORDS:
                    raise _BraceCap
                pieces[index] = " ".join(words)
        if "".join(pieces) != opened + source:
            readings.append("".join(pieces))
    return readings


def _renamed(expression: str, bounded: bool) -> str:
    """Each needs reference in one `${{ }}` expression outside its '...' literals, renamed so it is not read as Result."""

    def one(found: re.Match[str]) -> str:
        if expression.count("'", 0, found.start()) % 2:
            return found.group(0)
        if bounded and found.start() and _NOT_A_CONTEXT.fullmatch(expression[found.start() - 1]):
            return found.group(0)
        return found.group(1) + _RESULT_WORD.sub("STATUS", found.group(2))

    return _NEEDS_RESULT.sub(one, expression)


def _job_status(folded: str) -> str:
    """`needs.<job>.result` outside the '...' literals of each one-line `${{ }}` expression, renamed (see _renamed)."""
    return _JOB_RESULT.sub(lambda match: _renamed(match.group(0), bounded=False), folded)


def _job_statuses_across_lines(text: str) -> str:
    """r11 (adversary 3294e417 A5): the same for an expression over several lines, in the raw text (same length, same lines).

    Only a reference with no _NOT_A_CONTEXT character right before it is renamed (see there). r12 pass 3a163ba0 A1: a one-line
    expression is renamed here too, as _job_status renames it in the view as written, because the view with its quotes removed
    (_unquoted) no longer shows where a literal holding `}}` ends.
    """
    return _JOB_RESULT.sub(lambda match: _renamed(match.group(0), bounded="\n" in match.group(0)), text)


_IF_KEY = re.compile(r"^([ \t]*(?:-[ \t]+)?if:[ \t]*)(.*)$")


def _implicit_if_statuses(lines: list[str]) -> list[str]:
    """r12 pass 008a6e51 A3: GitHub reads an `if:` value as an expression without `${{ }}` (`if: needs.b.result == 'x'`).

    The value is the rest of the key's line plus every following line that is blank or indented past the key (a plain,
    quoted or block scalar over several lines); a one-line quoted scalar is read without its quotes. Its job statuses are
    renamed as in a multi-line `${{ }}` (_renamed with bounded=True: a reference right after `$`, `.`, a quote or a word
    character is shell text, never renamed). A value holding `${{` is left to _job_statuses_across_lines. Same lines, same
    lengths.
    """
    out = list(lines)
    for index, line in enumerate(lines):
        match = _IF_KEY.match(line)
        if not match or "${{" in match.group(2):
            continue
        column = line.index("if:")
        end = index + 1
        while end < len(lines) and (not lines[end].strip() or len(lines[end]) - len(lines[end].lstrip(" \t")) > column):
            end += 1
        while end > index + 1 and not lines[end - 1].strip():
            end -= 1  # blank lines after the value are not part of it
        value = "\n".join([match.group(2), *lines[index + 1 : end]])
        quoted = "\n" not in value and len(value) >= 2 and value[0] == value[-1] and value[0] in "'\""
        renamed = value[0] + _renamed(value[1:-1], bounded=True) + value[-1] if quoted else _renamed(value, bounded=True)
        parts = renamed.split("\n")
        out[index] = match.group(1) + parts[0]
        out[index + 1 : end] = parts[1:]
    return out


def _comment_only(line: str, previous: str = "") -> bool:
    """True for a line that YAML, PowerShell and bash can each read only as comment text or as the inside of a string.

    It starts with `#`. YAML reads it as a comment, or as scalar text; the shell then reads it as a line comment, as text in a
    block comment or as the inside of a string opened earlier. It is still scanned when it holds what could turn that text
    into code: a quote or a backtick (closes that string, or runs a command in bash), `#>` (ends a block comment), `$(` (runs
    inside a double-quoted string), `${{` (GitHub substitutes the expression first), a backslash (a YAML double-quoted escape
    such as \\n, or a line joined to the next), a character that YAML 1.1 or PowerShell reads as a line break, or `&` or `|`
    (cmd, which reads no `#` comment, runs the command after either).

    r11 (adversary 7f4c72f3 A1): it is also scanned when `previous`, the nearest line before it that is not blank, ends in an
    escape character (a PowerShell backtick or a bash backslash) after any trailing blanks. In a flow scalar or a folded block
    scalar YAML strips those blanks and folds the line break to a space, which the escape takes: `x` #; Wait-Event` is the
    argument `x #`, then a Wait-Event statement. PowerShell also reads a backtick and a line break inside an argument as part
    of it, so a literal block's `x`<LF>#; Wait-Event` calls Wait-Event too, as does a flow scalar with one empty line between
    (folded to that line break). GuardFoldedCommentOracleTests checks this against PowerShell's parser. r11 pass f5de02bc A1:
    `previous` is read as written and in each decoding (_decodings), since a YAML escape (\\x60, \\u0060, \\x5c) can write
    that last character.
    """
    return (
        line.lstrip(" \t").startswith("#")
        and not any(mark in line for mark in ("#>", "$(", "${{", "\\", "&", "|"))
        and not any(quote in line for quote in _QUOTES)
        and not _HIDDEN_BREAK.search(line)
        and not any(text.rstrip().endswith(("`", "\\")) for text in _decodings(previous))
    )


def runner_spans(lines: list[str]) -> list[tuple[int, int]]:
    """(first, last) line indexes of each copy of the runner whose dedented text hashes to RUNNER_SHA256."""
    spans: list[tuple[int, int]] = []
    for start, line in enumerate(lines):
        if line.strip() != RUNNER_START:
            continue
        waits = [i for i in range(start + 1, len(lines)) if lines[i].strip() == RUNNER_WAIT]
        if not waits:
            continue
        indent = lines[waits[0]][: len(lines[waits[0]]) - len(lines[waits[0]].lstrip(" "))]
        end = next((i for i in range(waits[0] + 1, len(lines)) if lines[i] == indent + "}"), None)
        if end is None:
            continue
        text = textwrap.dedent("\n".join(lines[start : end + 1])) + "\n"
        if hashlib.sha256(text.encode("utf-8")).hexdigest() == RUNNER_SHA256:
            spans.append((start, end))
    return spans


def blocking_names(text: str, runner_allowed: bool = False) -> list[str]:
    """`<line n>: <name>` for each blocking, killing or code-running name in a workflow's raw text.

    With runner_allowed, the lines of each copy of the pinned runner are not read (the runner is judged by unbounded_waits and
    the behaviour tests). Nothing else is skipped but a line that can only be a comment.
    """
    lines = text.replace("\r\n", "\n").split("\n")
    skipped = {i for first, last in (runner_spans(lines) if runner_allowed else []) for i in range(first, last + 1)}
    # r11 (adversary 3294e417 A5): a job status in an expression over several lines (same lines, same length).
    lines = _job_statuses_across_lines("\n".join(lines)).split("\n")
    # r12 pass 008a6e51 A3: and an `if:` value, which GitHub reads as an expression without `${{ }}`.
    lines = _implicit_if_statuses(lines)
    # r11 (adversary 7f4c72f3 A1): for each line, the nearest line before it that is not blank (see _comment_only).
    before: list[str] = []
    last = ""
    for each in lines:
        before.append(last)
        last = each if each.strip() else last
    found: list[str] = []
    index = 0
    while index < len(lines):
        first, line = index, lines[index]
        # r9 pass dd7ab741 A3: a YAML double-quoted scalar joins a line that ends in a backslash to the next one with no space,
        # so a name split across those lines is one name. Such lines are read joined (and are never comment-only).
        while line.endswith("\\") and index + 1 < len(lines):
            index += 1
            line = line[:-1] + lines[index].lstrip(" \t")
        index += 1
        if first in skipped and index - 1 in skipped:
            continue
        # r9 pass ccb45746 A1: each physical line is read on its own too (in a block scalar `# x\` is a comment and the next
        # line is code; joined, its name was glued to the comment's last word), and the joined line as one more view.
        # r11 (adversary 7f4c72f3 A1): a `#` line is judged with the line before it (an escape ending that line makes it code).
        views = [(number, lines[number]) for number in range(first, index) if not _comment_only(lines[number], before[number])]
        if index - first > 1:
            views.append((first, line))
        seen: set[tuple[int, str]] = set()
        for number, view in views:
            # The text as written and decoded again until nothing changes: a decoded escape can make a name or break one
            # up, and (r9 pass ccb45746 A2) a YAML escape can write a PowerShell escape (\x60u{61} is `u{61}, then a).
            texts = _decodings(view)
            # r10 (adversary 6a816f2c A1): and each of those with its escapes read as separators (_separated); r11 (adversary
            # 3294e417 A4): and with its quotes and backslashes removed, as bash and PowerShell read a word (_unquoted).
            # r12 (r11 OPEN): and with bash's brace expansion done (_braced), as written and then with its quotes removed.
            braced: list[str] = []
            try:
                for each in texts:
                    # A group needs a `{`, a `}` and a comma or `..` (see _brace_close); a reading that expanded nothing adds
                    # no view (a quote put before the line is no name character).
                    if "{" in each and "}" in each and ("," in each or ".." in each):
                        braced += [reading for read in _braced(each) for reading in (read, _unquoted(read))]
            except _BraceCap:
                if (number, BRACE_UNREAD) not in seen:
                    seen.add((number, BRACE_UNREAD))
                    found.append(f"{number + 1}: {BRACE_UNREAD}")
            for text_view in texts + [_separated(each) for each in texts] + [_unquoted(each) for each in texts] + braced:
                for match in _BLOCKING.finditer(_job_status(_fold(text_view))):
                    if (number, match.group(0)) not in seen:
                        seen.add((number, match.group(0)))
                        found.append(f"{number + 1}: {match.group(0)}")
    return found


def _workflows() -> list[Path]:
    return sorted((plan.REPO_ROOT / ".github" / "workflows").glob("*.y*ml"))


def _part_job() -> str:
    return budget._workflow_job(budget._read_workflow(), "windows-product-oracles-part")


def _pipeline_step(part_job: str) -> list[str]:
    lines = budget._ps_lines(part_job)
    first, _run, last = budget._step_span(lines)
    return lines[first : last + 1]


def _parity_step(part_job: str) -> list[str]:
    start = part_job.index(budget.PARITY_STEP)
    end = part_job.index("      - name: Upload pipeline crash forensics\n")
    return budget._ps_lines(part_job[start:end])


def runner_block(step_lines: list[str]) -> str:
    """The two runner functions of one step, dedented: from `function Start-...` to the `}` closing `function Wait-...`."""
    starts = [i for i, line in enumerate(step_lines) if line.strip() == RUNNER_START]
    waits = [i for i, line in enumerate(step_lines) if line.strip() == RUNNER_WAIT]
    if len(starts) != 1 or len(waits) != 1 or waits[0] < starts[0]:
        raise ValueError(f"the step must define {RUNNER_START!r} once, then {RUNNER_WAIT!r} once")
    indent = step_lines[waits[0]][: len(step_lines[waits[0]]) - len(step_lines[waits[0]].lstrip(" "))]
    end = next(i for i in range(waits[0] + 1, len(step_lines)) if step_lines[i] == indent + "}")
    return textwrap.dedent("\n".join(step_lines[starts[0] : end + 1])) + "\n"


class BoundedWaitGuardTests(unittest.TestCase):
    """Static: no workflow `run:` body waits without a bound or swallows a Kill failure."""

    def test_no_workflow_names_a_blocking_primitive_outside_the_pinned_runner(self) -> None:
        # r9: the raw text of every workflow file, outside the two pinned runner copies in tests.yml.
        workflows = _workflows()
        self.assertIn(plan.WORKFLOW_PATH.resolve(), [path.resolve() for path in workflows])
        for path in workflows:
            with self.subTest(workflow=path.name):
                text = path.read_text(encoding="utf-8")
                self.assertEqual(blocking_names(text, runner_allowed=path.resolve() == plan.WORKFLOW_PATH.resolve()), [], path.name)

    def test_the_runner_copies_hash_to_the_pinned_runner(self) -> None:
        # r9: the runner is the one text the guard does not read as raw names, so it is pinned: both copies, by hash.
        part_job = _part_job()
        block = runner_block(_pipeline_step(part_job))
        self.assertEqual(hashlib.sha256(block.encode("utf-8")).hexdigest(), RUNNER_SHA256)
        self.assertEqual(unbounded_waits(block), [])
        lines = plan.WORKFLOW_PATH.read_text(encoding="utf-8").replace("\r\n", "\n").split("\n")
        self.assertEqual(len(runner_spans(lines)), 2, "the pipeline step and the Display parity step")
        # One changed byte in a copy, and that copy is read as raw text again (and refused for the names it holds).
        changed = "\n".join(lines).replace("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit($GraceMilliseconds )", 1)
        self.assertEqual(len(runner_spans(changed.split("\n"))), 1)
        self.assertNotEqual(blocking_names(changed, runner_allowed=True), [])
        # Outside tests.yml no copy is skipped.
        self.assertNotEqual(blocking_names("\n".join(lines)), [])

    def test_the_pipeline_and_parity_steps_kill_through_the_bounded_runner(self) -> None:
        part_job = _part_job()
        for label, step in (("pipeline", _pipeline_step(part_job)), ("parity", _parity_step(part_job))):
            with self.subTest(step=label):
                code = [line.strip() for line in step if not budget._is_dropped(line.strip())]
                self.assertEqual(sum(1 for line in code if _KILL.search(line)), 1, "one Kill, inside Wait-BoundedPipelineChild")
                self.assertIn("Wait-BoundedPipelineChild -Child", "\n".join(code))

    def test_the_runner_reads_the_wall_clock_only_to_place_an_exit_seen_late(self) -> None:
        # r4 (adversary r3 pass 3 A1, blocker): ExitTime - StartTime alone is wall-clock time, so a clock step during a run moved a
        # late exit inside the budget. Every deadline in the runner is on a monotonic Stopwatch. r13 (sol r12 blocker 4): the one
        # exception is a child seen exited only after its deadline, whose own exit time decides; the launch's wall time is stored
        # for it, and both readings must be inside the budget (swept in test_a_verdict_comes_from_the_exit_s_own_time).
        wall_clock = re.compile(r"\.(?:ExitTime|StartTime)\b|Get-Date|\[(?:System\.)?DateTime(?:Offset)?\]|\.(?:Utc)?Now\b|TickCount", re.I)
        block = runner_block(_pipeline_step(_part_job()))
        readers = [line.strip() for line in block.splitlines() if wall_clock.search(line)]
        self.assertEqual(len(readers), 2, readers)
        self.assertEqual(readers[0], "$launched = [DateTime]::UtcNow; $clock = [Diagnostics.Stopwatch]::StartNew()")
        self.assertTrue(readers[1].startswith("$late = @("))
        # A1 of adversary 78b1a14a: in each pair the wall clock is read first (swept in test_a_pause_between_two_clock_reads_...).
        self.assertIn("$now = [DateTime]::UtcNow; $at = $c.Clock.Elapsed.TotalMilliseconds; ", readers[1])
        self.assertIn("if ($exited -and $at -gt $WaitMilliseconds) { $x = $c.Process.ExitTime.ToUniversalTime(); $at = [Math]::Max(", readers[1])
        self.assertNotIn("StartTime", block)
        r3_shape = "$timedOut = -not $process.WaitForExit(1) -or ($process.ExitTime -and ($process.ExitTime - $process.StartTime).TotalMilliseconds -gt 5)"
        self.assertTrue(wall_clock.search(r3_shape))

    def test_the_budget_clock_starts_before_the_native_launch(self) -> None:
        # r4 it1 (adversary r4 pass 1 A2): the Clock started after Process.Start returned, so a launching thread paused inside
        # Start moved the deadline later by the pause. It starts before Start: the deadline is never after launch + budget.
        block = runner_block(_pipeline_step(_part_job()))
        start = block.index(RUNNER_START)
        launch = block.index("$process.Start()", start)
        clock = block.find("$clock = [Diagnostics.Stopwatch]::StartNew()", start)
        self.assertNotEqual(clock, -1)
        self.assertLess(clock, launch, "the budget clock must start before the native launch")
        self.assertIn("Clock = $clock;", block)
        # r13 (sol r12 blocker 3): every spool of the batch is created before the first launch, in a loop of its own.
        creates = [match.start() for match in re.finditer(r"\[IO\.FileStream\]::new\(", block)]
        self.assertEqual(len(creates), 1)
        self.assertLess(creates[0], clock)
        self.assertRegex(block, r"(?m)^    foreach \(\$path in \$OutputPath\) \{ foreach \(\$stream in 'stdout', 'stderr'\) \{ .* \} \}$")

    def test_only_the_caller_writes_the_suite_log(self) -> None:
        # r4 it1 (adversary r4 pass 1 A6, and r4 A3): the reader appended the note to the suite log, so a stalled append held a
        # write handle on it after the caller returned, and the caller's next Add-Content to the same file failed and ended the
        # step before the typed throw. The runner writes only its own per-child note file; the note reaches the suite log in the
        # result's Output, which the caller appends. No caller passes a suite log to the runner.
        block = runner_block(_pipeline_step(_part_job()))
        self.assertNotIn("$LogPath", block)
        self.assertEqual(len(re.findall(r"\[IO\.File\]::", block)), 2, "the note file append and the spool open")
        self.assertIn("[IO.File]::AppendAllText($Path,", block)
        for label, step in (("pipeline", _pipeline_step(_part_job())), ("parity", _parity_step(_part_job()))):
            with self.subTest(step=label):
                calls = [line for line in step if "Wait-BoundedPipelineChild -Child" in line]
                self.assertTrue(calls)
                self.assertEqual([line for line in calls if "-LogPath" in line], [])

    def test_every_suite_log_append_goes_through_the_checked_writer(self) -> None:
        # r13 (sol r12 blocker 2): Add-Content without -ErrorAction Stop reports a failed append and the step runs on, so a
        # [FAIL] line could be missing from the file the manifest reader judges. The one append is in Write-SuiteLog.
        code = [line.strip() for line in _pipeline_step(_part_job()) if not budget._is_dropped(line.strip())]
        named = [line for line in code if "$suiteOutput" in line]
        self.assertEqual(len(named), 4, named)
        self.assertTrue(named[0].startswith("$suiteOutput = Join-Path "))
        self.assertEqual(named[1], "New-Item -ItemType File -Force $suiteOutput | Out-Null")
        self.assertIn("try { Add-Content -Path $suiteOutput -Value $Text -ErrorAction Stop } catch { throw ", named[2])
        self.assertEqual(named[3], "& tools\\testing\\check-expected-failures.ps1 -SuiteOutput $suiteOutput")
        self.assertEqual(sum("Add-Content" in line for line in code), 1)

    def test_the_parity_step_repeats_the_runner_verbatim(self) -> None:
        part_job = _part_job()
        self.assertEqual(runner_block(_parity_step(part_job)), runner_block(_pipeline_step(part_job)))

    def test_every_unbounded_or_swallowing_mutation_of_the_runner_is_refused(self) -> None:
        block = runner_block(_pipeline_step(_part_job()))
        self.assertEqual(unbounded_waits(block), [])
        mutations = {
            "post-kill wait loses its bound": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit()"),
            "first wait loses its bound": ("$c.Process.WaitForExit([int][Math]::Max(0, $WaitMilliseconds - $c.Clock.ElapsedMilliseconds))", "$c.Process.WaitForExit()"),
            # r4 (A1): the exit wait made infinite once its deadline is reached.
            "first wait made infinite": ("$c.Process.WaitForExit([int][Math]::Max(0, $WaitMilliseconds - $c.Clock.ElapsedMilliseconds))", "$c.Process.WaitForExit(-1)"),
            "drain loses its timeout": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps)"),
            "drain waits on each task": ("$drained = [Threading.Tasks.Task]::WaitAll($Child.Pumps, $GraceMilliseconds)", "$drained = foreach ($pump in $Child.Pumps) { $pump.Wait() }"),
            "kill failure swallowed": ("catch { $kill = \"kill=failed(", "catch { } #"),
            "kill failure replaced by a constant": ("$kill = \"kill=failed($($_.Exception.GetBaseException().GetType().Name): $($_.Exception.GetBaseException().Message))\"", "$kill = 'kill=failed'"),
            "output read to its end": ("$file.ReadExactly($bytes)", "$bytes = $process.StandardOutput.ReadToEnd()"),
            "output awaited": ("$file.ReadExactly($bytes)", "$bytes = $process.StandardOutput.ReadToEndAsync().GetAwaiter().GetResult()"),
            "lower-case parameterless wait": ("$process.WaitForExit($GraceMilliseconds)", "$process.waitforexit( )"),
            # Adversary r2 pass 1 A7.
            "post-kill wait made infinite": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit(-1)"),
            "drain made infinite": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps, -1)"),
            "drain made Timeout::Infinite": ("WaitAll($Child.Pumps, $GraceMilliseconds)", "WaitAll($Child.Pumps, [System.Threading.Timeout]::Infinite)"),
            "wait split across lines": ("$process.WaitForExit($GraceMilliseconds)", "$process.WaitForExit(\n)"),
            # r3 (adversary r2 A2): the spool read runs in its own runspace, and the wait for it is bounded.
            "read wait loses its bound": ("$pending.AsyncWaitHandle.WaitOne($left)", "$pending.AsyncWaitHandle.WaitOne()"),
            "read wait made infinite": ("$pending.AsyncWaitHandle.WaitOne($left)", "$pending.AsyncWaitHandle.WaitOne(-1)"),
            "read collected with no wait first": ("if ($pending.AsyncWaitHandle.WaitOne($left)) { try {", "if ($true) { try {"),
            # r7 (adversary r6 A4): each bound the guard now reads, removed in turn.
            "grace range dropped": ("[ValidateRange(0, 3600000)][int]$GraceMilliseconds", "[int]$GraceMilliseconds"),
            "exit wait floor dropped": ("$c.Process.WaitForExit([int][Math]::Max(0, $WaitMilliseconds - $c.Clock.ElapsedMilliseconds))", "$c.Process.WaitForExit([int]($WaitMilliseconds - $c.Clock.ElapsedMilliseconds))"),
            "read deadline floor dropped": ("$left = [int][Math]::Max(0, $ReadMilliseconds - $watch.ElapsedMilliseconds)", "$left = [int]($ReadMilliseconds - $watch.ElapsedMilliseconds)"),
            "read wait made hex -1": ("$pending.AsyncWaitHandle.WaitOne($left)", "$pending.AsyncWaitHandle.WaitOne(-0x1)"),
            "reader grace passed as -1": ("$Child.Sinks, $GraceMilliseconds))", "$Child.Sinks, -1))"),
            "EndInvoke on another handle": ("[void]$reader.EndInvoke($pending)", "[void]$reader.EndInvoke($other)"),
            "kill failure never written": ("Write-Host $kill }", "$null = $kill }"),
        }
        for label, (old, new) in mutations.items():
            with self.subTest(mutation=label):
                self.assertIn(old, block)
                self.assertNotEqual(unbounded_waits(block.replace(old, new, 1)), [], label)

    def test_a_stress_launch_that_fails_still_waits_on_the_children_already_started(self) -> None:
        # Adversary r2 pass 2 A2: a spool that cannot be created threw out of the launch loop, so the children launched before
        # it were never waited on or killed. The launch is caught, recorded as a batch failure, and ends the launches only.
        code = [line.strip() for line in _pipeline_step(_part_job()) if not budget._is_dropped(line.strip())]
        launch = [i for i, line in enumerate(code) if "Start-BoundedPipelineChild -Name $names" in line]
        self.assertEqual(len(launch), 1)
        # r3 (adversary r2 A3): the start-failed reason reaches the job log AT the catch, before the waits on the children
        # already started. r4 (adversary r3 pass 3 A2): the catch no longer appends to the suite log there: a synchronous file
        # write that blocks would hold back the bounded waits of the children already running. The suite log gets the reason
        # from the STRESS-ABORT line, written once the batch has been judged (every wait in it bounded).
        # r13 (sol r12 blocker 3): the whole batch is launched by ONE call, whose children reach $stressProcesses one by one, so a
        # launch that throws keeps the children already started (run in PipelineStepBehaviourTests).
        self.assertRegex(code[launch[0]], r"^try \{ Start-BoundedPipelineChild -Name \$names .* -OutputPath \$paths \| ForEach-Object \{ \$stressProcesses \+= \$_ \} \} catch \{ \$batchFailures \+= \"\$\(\$names\[\$stressProcesses\.Count\]\):start-failed\(\$\(\$_\.Exception\.GetBaseException\(\)\.Message\)\)\"; Write-Output \"STRESS-START-FAILED \$\(\$batchFailures\[-1\]\)\" \}$")
        loop = launch[0] - 2
        self.assertTrue(code[loop].startswith("$names = @(1..$stressBatchSize"))
        self.assertIn("$batchFailures = @()", code[loop - 2 : loop])
        # r4 (A4): the whole batch is judged in one call, so no child's verdict waits behind another child's grace, drain or read.
        waits = [i for i, line in enumerate(code) if line == "foreach ($stressResult in Wait-BoundedPipelineChild -Child $stressProcesses) {"]
        self.assertEqual(len(waits), 1)
        self.assertNotIn("$batchFailures = @()", code[launch[0] : waits[0]])
        # r4 (A2, and its siblings): nothing between the first launch of a batch and its verdict writes a file synchronously.
        writes = re.compile(r"Write-SuiteLog|Add-Content|Set-Content|Out-File|Tee-Object|\[(?:System\.)?IO\.File\]::|>>?\s*\$", re.I)
        self.assertEqual([line for line in code[loop : waits[0]] if writes.search(line)], [])
        abort = [line for line in code[waits[0] :] if line.startswith("$abort = \"STRESS-ABORT ")]
        self.assertEqual(len(abort), 1)
        self.assertIn("failures=$($batchFailures -join ',')", abort[0])

    def test_the_guard_reads_every_unbounded_wait_overload(self) -> None:
        # Adversary r2 A5: WaitAny with one argument and Wait(<cancellation token>) were read as bounded. r3 adds WaitOne() and
        # an EndInvoke not preceded by its bounded WaitOne (the spool read's own wait).
        unbounded = (
            "[Threading.Tasks.Task]::WaitAny($pendingTasks)",
            "[System.Threading.Tasks.Task]::WaitAny(@($a, $b))",
            "$task.Wait([Threading.CancellationToken]::None)",
            "$task.Wait([System.Threading.CancellationToken]::None)",
            "$pending.AsyncWaitHandle.WaitOne()",
            "$pending.AsyncWaitHandle.WaitOne(-1)",
            "$pending.AsyncWaitHandle.WaitOne([System.Threading.Timeout]::Infinite)",
            "$parts = $reader.EndInvoke($pending)",
            "if ($done) { $parts = $reader.EndInvoke($pending) }",
        )
        for line in unbounded:
            with self.subTest(line=line):
                self.assertNotEqual(unbounded_waits(line + "\n"), [], line)
        bounded = (
            "[Threading.Tasks.Task]::WaitAny($pendingTasks, 1000)",
            "$task.Wait(1000, [Threading.CancellationToken]::None)",
            # r7: the bound is a range-checked parameter (the guard admits no undeclared timeout variable).
            "param([ValidateRange(0, 60000)][int]$ReadMilliseconds = 1000)\n"
            "if ($pending.AsyncWaitHandle.WaitOne($ReadMilliseconds)) { try { $parts = @($reader.EndInvoke($pending)) } catch { } }",
        )
        for line in bounded:
            with self.subTest(line=line):
                self.assertEqual(unbounded_waits(line + "\n"), [], line)

    def test_the_guard_reads_the_r1_runner_as_unbounded(self) -> None:
        # The exact r1 shape (06b49216, tests.yml:927-931 and :1134-1136): every finding the guard must make on it.
        r1 = (
            "$timedOut = -not $process.WaitForExit($WaitMilliseconds)\n"
            "if ($timedOut) {\n"
            "  try { $process.Kill($true) } catch { }\n"
            "}\n"
            "$process.WaitForExit()\n"
            "$stdout = $stdoutTask.GetAwaiter().GetResult()\n"
            "if ($timedOut) { try { $process.Kill($true) } catch { } }\n"
        )
        self.assertEqual(unbounded_waits(r1), [
            # r7: $WaitMilliseconds is declared nowhere in this body, so its value is not read as a bound.
            f"1: {_UNREAD_TIMEOUT}",
            "3: an empty catch in a body that kills a child discards the failure",
            "3: a Kill whose failure is not recorded",
            "5: WaitForExit() has no bound",
            "6: GetAwaiter().GetResult() waits without a bound",
            "7: an empty catch in a body that kills a child discards the failure",
            "7: a Kill whose failure is not recorded",
        ])

    def test_the_guard_admits_only_a_timeout_it_can_read_as_bounded(self) -> None:
        # r7 (adversary r6 pass 0bf8e662 A4, f6328e0a A4, 689cc463 A5): the guard looked for spellings of -1, so -0x1, (- (1)),
        # [int]::Parse('-1') and a variable holding -1 were read as bounded. It now admits a timeout only in a shape it can read
        # as non-negative, and refuses everything else.
        unbounded = (
            "$p.WaitForExit(-0x1)",
            "$p.WaitForExit((- (1)))",
            "$p.WaitForExit(0xFFFFFFFF)",
            "$p.WaitForExit(-bnot 0)",
            "$p.WaitForExit([int]::MinValue)",
            "[Threading.Tasks.Task]::WaitAll($pumps, [int]::Parse('-1'))",
            "$ms = -1\n$p.WaitForExit($ms)",
            "$ms = 5\n$ms = -0x1\n$p.WaitForExit($ms)",
            "$ms = 5; $ms -= 6\n$p.WaitForExit($ms)",
            "$p.WaitForExit($undeclared)",
            "param([int]$Grace = 5)\n$p.WaitForExit($Grace)",
            "param([ValidateRange(-1, 10)][int]$Grace = 5)\n$p.WaitForExit($Grace)",
            "$p.WaitForExit([int]($Budget - $e))",
            "$e -ge $Budget -and $p.WaitForExit([int]($Budget - $e))",
            "$p.WaitForExit([Math]::Max(-1, $left))",
            "foreach ($ms in -1, 5) { [void]$p.WaitForExit($ms) }",
            "$r = [powershell]::Create().AddScript({ param($Pumps, $Grace) [Threading.Tasks.Task]::WaitAll($Pumps, $Grace) }).AddParameters(@($pumps, -1))",
            # Siblings of the same class: a variable bound some other way than one plain `=` of an admitted value.
            "$MS = -1\n$ms = 5\n$p.WaitForExit($ms)",
            "$script:ms = -1\n$ms = 5\n$p.WaitForExit($ms)",
            "$ms = 5\n$a, $ms = 1, -1\n$p.WaitForExit($ms)",
            "$ms = 0; $ms--\n$p.WaitForExit($ms)",
            "$ms = 5\nSet-Variable -Name ms -Value -1\n$p.WaitForExit($ms)",
            # A text $e compares as text: '01001' -le 1000 is true, and 1000 - '01001' is -1.
            "param([ValidateRange(0, 10)][int]$Budget = 5)\n$e = '01001'; $ok = $e -le $Budget -and $p.WaitForExit([int]($Budget - $e))",
            "param([ValidateRange(0, 10)][int]$Budget = 5)\n$e = [long]3; $ok = $e -le $Budget -or $p.WaitForExit([int]($Budget - $e))",
        )
        for body in unbounded:
            with self.subTest(body=body):
                self.assertNotEqual(unbounded_waits(body + "\n"), [], body)
        bounded = (
            "$p.WaitForExit(0)",
            "$p.WaitForExit(15000)",
            "$left = [int][Math]::Max(0, $ReadMilliseconds - $watch.ElapsedMilliseconds)\n$p.WaitForExit($left)",
            "param([ValidateRange(0, 3600000)][int]$Grace = 15000)\n[Threading.Tasks.Task]::WaitAll($pumps, $Grace)",
            "param([ValidateRange(0, 10)]\n  [int]$Grace = 5\n)\n$p.WaitForExit($Grace)",
            "param([ValidateRange(0, 10)][int]$Budget = 5)\n$e = [long]3; $ok = $e -le $Budget -and $p.WaitForExit([int]($Budget - $e))",
            "param([ValidateRange(0, 10)][int]$G = 5)\n$r = [powershell]::Create().AddScript({ param($Pumps, $Grace) [Threading.Tasks.Task]::WaitAll($Pumps, $Grace) }).AddParameters(@($pumps, $G))",
        )
        for body in bounded:
            with self.subTest(body=body):
                self.assertEqual(unbounded_waits(body + "\n"), [], body)

    def test_r7_pass_1_shapes_are_refused(self) -> None:
        # r7 pass 1 (adversary 6c2618d7 A1-A4): each input the r7 guard first admitted.
        refused = {
            # A1: PowerShell does not validate a parameter's default, and a parameter of the same name in another function (or
            # a plain variable in a child scope) is a different variable with no range.
            "A1 default outside the range": "param([ValidateRange(0, 10)][int]$ms = -1)\n$p.WaitForExit($ms)",
            "A1 function parameter of the same name": "param([ValidateRange(0,10)][int]$ms=5)\nfunction Invoke-Bad([int]$ms) { $p.WaitForExit($ms) }\nInvoke-Bad -ms (- (1))",
            "A1 child-scope assignment": "param([ValidateRange(0, 10)][int]$ms = 5)\nfunction F { $ms = -1; $p.WaitForExit($ms) }",
            "A1 filter parameter": "param([ValidateRange(0, 10)][int]$ms = 5)\nfilter F([int]$ms) { $p.WaitForExit($ms) }",
            # A2: a timeout continued on the next line, and WaitAll with one nested argument.
            "A2 backtick continuation": "$p.WaitForExit([int]`\n  (- (1)))",
            "A2 WaitAll with one nested argument": "[Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@([Threading.Tasks.TaskCompletionSource[int]]::new().Task))",
            # A3: EndInvoke in the else branch runs exactly when the bounded wait said the invocation is NOT done.
            "A3 EndInvoke in the else branch": "$left = 1\nif ($pending.AsyncWaitHandle.WaitOne($left)) { } else { $reader.EndInvoke($pending) }",
            "A3 EndInvoke after the if": "$left = 1\nif ($pending.AsyncWaitHandle.WaitOne($left)) { $ok = 1 }; $reader.EndInvoke($pending)",
            "A3 negated wait": "$left = 1\nif (-not $pending.AsyncWaitHandle.WaitOne($left)) { $reader.EndInvoke($pending) }",
            # A4: the note is erased before it is written, or written only on a branch that never runs.
            "A4 note erased before the write": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; $kill = ""; Write-Host $kill',
            "A4 write under if ($false)": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; if ($false) { Write-Host $kill }',
            "A4 note erased inside the catch": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)"; $kill = "" }; Write-Host $kill',
            "A4 return before the write": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; return; Write-Host $kill',
        }
        for label, body in refused.items():
            with self.subTest(label):
                self.assertNotEqual(unbounded_waits(body + "\n"), [], label)
        admitted = (
            'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; $kill = "TIMEOUT $kill"; Write-Host $kill',
            "$left = 1\nif ($pending.AsyncWaitHandle.WaitOne($left)) { try { [void]$reader.EndInvoke($pending) } catch { $f = 1 } }",
            "param([ValidateRange(0, 10)][int]$ms = 5)\n$p.WaitForExit($ms)",
        )
        for body in admitted:
            with self.subTest(admitted=body):
                self.assertEqual(unbounded_waits(body + "\n"), [], body)

    def test_r7_pass_2_shapes_are_refused(self) -> None:
        # r7 pass 2 (adversary 74b9f100 A5-A8): each input the iteration-1 guard admitted.
        refused = {
            # A5: the handle variable is re-pointed at another invocation inside the THEN block.
            "A5 handle reassigned in the block": "if ($pending.AsyncWaitHandle.WaitOne(1)) { $pending = $slow.BeginInvoke(); $slow.EndInvoke($pending) }",
            # A6: a ValidateRange spelled inside a string is no attribute; the range must be a real attribute on an [int]/[long].
            "A6 range inside an Alias string": "function F { param([Alias('[ValidateRange(0, 1)]')][int]$ms) $h.WaitOne($ms) }; F -ms (- (1))",
            "A6 untyped ranged parameter": "param([ValidateRange(0, 10)]$ms = 5)\n$p.WaitForExit($ms)",
            # A7: a wait called by a computed or quoted name, or taken as a value and invoked later.
            "A7 quoted method name": "$p.'WaitForExit'()",
            "A7 variable method name": "$cmd = 'WaitFor' + 'Exit'\n$p.$cmd()",
            "A7 method taken as a value": "$m = $p.WaitForExit\n$m.Invoke()",
            "A7 PSMethod Invoke": "$p.WaitForExit.Invoke()",
            "A7 ForEach-Object -MemberName": "$procs | ForEach-Object -MemberName WaitForExit",
            "A7 Wait-Process": "Wait-Process -Id $p.Id",
            "A7 Start-Process -Wait": "Start-Process pwsh -ArgumentList '-c', 'x' -Wait",
            # A8: a block that can leave before the write, and a second Kill on the line whose failure is swallowed.
            "A8 return in a block before the write": 'function F { try { $p.Kill($true) } catch { $kill = "kill=failed($($_.Exception.Message))" }; if ($true) { return }; Write-Host $kill }; F',
            "A8 second Kill swallowed": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; Write-Host $kill; try { $q.Kill($true) } catch { $x = 1 }',
        }
        for label, body in refused.items():
            with self.subTest(label):
                self.assertNotEqual(unbounded_waits(body + "\n"), [], label)
        admitted = (
            "param([ValidateRange(0, 10)]\n  [int]$ms = 5\n)\n$p.WaitForExit($ms)",
            "$left = 1\nif ($pending.AsyncWaitHandle.WaitOne($left)) { try { [void]$reader.EndInvoke($pending) } catch { $f = 1 } }",
        )
        for body in admitted:
            with self.subTest(admitted=body):
                self.assertEqual(unbounded_waits(body + "\n"), [], body)

    def test_r8_shapes_are_refused(self) -> None:
        # r8 (adversary f6977241 A5-A9): each input the r7 guard admitted, verbatim from the adversary's verdict.
        refused = {
            # A5: a disjunct before the comparison makes the left side of -and true whatever the comparison says.
            "A5 true -or before the guard": "$e = [long]1\n$t = 0\n$true -or $e -le $t -and $p.WaitForExit([int]($t - $e))",
            "A5 -not before the guard": "$e = [long]1\n$t = 0\nif (-not $e -le $t -and $p.WaitForExit([int]($t - $e))) { }",
            # A6: the Set-Variable alias, and a runspace parameter bound by name with a commented positional binding.
            "A6 sv alias": "$t = 0\nsv t (-1)\n$p.WaitForExit($t)",
            "A6 Set-Variable computed name": "$t = 0\nSet-Variable -Name ([char]116) -Value (-1)\n$p.WaitForExit($t)",
            "A6 variable drive": "$t = 0\n$variable:t = -1\n$p.WaitForExit($t)",
            "A6 AddParameter by name": "$r = [powershell]::Create().AddScript({ param($t) $p.WaitForExit($t) }).AddParameter('t', (-1)) # .AddParameters(@(1))",
            "A6 AddArgument": "$r = [powershell]::Create().AddScript({ param($t) $p.WaitForExit($t) }).AddArgument(-1)",
            # A7: an awaiter or a child stream kept in a variable, a timeout that is only a comment, a script built from text.
            "A7 awaiter in a variable": "$awaiter = $task.GetAwaiter()\n$awaiter.GetResult()",
            "A7 child stream in a variable": "$stream = $p.StandardOutput\n$stream.ReadToEnd()",
            "A7 Wait-Job timeout in a comment": "Wait-Job -Job $j # -Timeout 1",
            "A7 scriptblock from text": "& ([scriptblock]::Create('$p.' + 'Wait' + 'ForExit()'))",
            "A7 ReadLine on a kept stream": "$s = $p.StandardError\nwhile ($null -ne ($l = $s.ReadLine())) { }",
            # A8: the handle re-pointed by name inside the THEN block, or by a function that names it.
            "A8 Set-Variable in the block": "if ($pending.AsyncWaitHandle.WaitOne(1)) { Set-Variable pending -Value $other; $slow.EndInvoke($pending) }",
            "A8 sv in a function": "function F { sv pending $other -Scope 1 }\nif ($pending.AsyncWaitHandle.WaitOne(1)) { F; $slow.EndInvoke($pending) }",
            # A9: the write prints the literal text `$kill`, not its value.
            "A9 escaped write": 'try { $p.Kill($true) } catch { $kill = "kill=failed($($_.Exception.Message))" }; Write-Host "`$kill"',
            "A9 single-quoted keep": "try { $p.Kill($true) } catch { $kill = \"kill=failed($($_.Exception.Message))\" }; $kill = 'x $kill'; Write-Host $kill",
            # r8 pass 2 (adversary 39457f73 A3-A7), verbatim.
            "p2 A3 -or on the line before": "$e = [long]1\n$t = 0\n$true -or\n$e -le $t -and $p.WaitForExit([int]($t - $e))",
            "p2 A4 block comment timeout": "$j = Start-Job { Start-Sleep -Seconds 120 }\nWait-Job -Job $j <# -Timeout 1 #>",
            "p2 A4 wjb alias": "wjb -Job $j",
            "p2 A5 another runspace's AddParameters": (
                "$r = [powershell]::Create().AddScript({ param($t) $h = [Threading.ManualResetEvent]::new($false); $h.WaitOne($t) })\n"
                "$unused = [powershell]::Create().AddScript({ param($x) $x })\n[void]$unused.AddParameters(@(1))\n"
                "[void]$r.AddParameters(@((-1)))\n$r.BeginInvoke()"
            ),
            "p2 A6 function re-points the handle": (
                "$fast = [powershell]::Create().AddScript({ 1 })\n$slow = [powershell]::Create().AddScript({ Start-Sleep -Seconds 120 })\n"
                "$pending = $fast.BeginInvoke()\nfunction Reset-Handle { $script:pending = $slow.BeginInvoke() }\n"
                "if ($pending.AsyncWaitHandle.WaitOne(1000)) { Reset-Handle; $slow.EndInvoke($pending) }"
            ),
            "p2 A7 kept as a count": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; $kill = $kill.Length; Write-Host $kill',
            "p2 A7 kept through a subexpression": 'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; $kill = "n=$($kill.Length)"; Write-Host $kill',
        }
        for label, body in refused.items():
            with self.subTest(label):
                self.assertNotEqual(unbounded_waits(body + "\n"), [], label)
        admitted = (
            "$e = [long]1\n$t = 0\n$late = -not ($e -le $t -and $p.WaitForExit([int]($t - $e)))",
            "$e = [long]1\n$t = 0\nif ($e -le $t -and $p.WaitForExit([int]($t - $e))) { }",
            'try { $p.Kill($true) } catch { $kill = "kill=failed($($_.Exception.Message))" }; Write-Host "note $kill"',
            "$p.WaitForExit(100) # the bound is the literal",
            "Wait-Job -Job $j <# a note #> -Timeout 5",
            'try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; $kill = "BOUNDED name=$($c.Name) $kill"; Write-Host $kill',
        )
        for body in admitted:
            with self.subTest(admitted=body):
                self.assertEqual(unbounded_waits(body + "\n"), [], body)
        # r8 pass 2 (adversary 39457f73 A8): a run body taken from a YAML anchor is refused, not skipped. r9: the raw-text
        # guard reads the anchor's text where it is written.
        aliased = (
            "name: Fixture\non: workflow_dispatch\nenv:\n  BODY: &body |\n    $h = [Threading.ManualResetEvent]::new($false)\n"
            "    $h.WaitOne()\njobs:\n  sample:\n    runs-on: windows-latest\n    steps:\n      - shell: pwsh\n        run: *body\n"
        )
        self.assertEqual(blocking_names(aliased), ["6: WAITONE"])
        self.assertEqual(blocking_names("steps:\n  - run: |\n      & $env:QMAKE_EXE -v\n      Get-ChildItem -Include *.dll, *.exe\n"), [])

    def test_end_invoke_is_bounded_only_by_its_own_handle(self) -> None:
        # r7 (adversary r6 f6328e0a A4): an EndInvoke after a WaitOne on ANOTHER invocation's handle waits without a bound.
        other = "$left = 100\nif ($r1.AsyncWaitHandle.WaitOne($left)) { [void]$r2.EndInvoke($pending2) }\n"
        self.assertIn("2: EndInvoke without a bounded WaitOne first waits without a bound", unbounded_waits(other))
        own = "$left = 100\nif ($pending2.AsyncWaitHandle.WaitOne($left)) { [void]$r2.EndInvoke($pending2) }\n"
        self.assertEqual(unbounded_waits(own), [])

    def test_a_kill_failure_kept_in_a_variable_nobody_writes_is_not_recorded(self) -> None:
        # r7 (adversary r6 f6328e0a A4): the catch kept the exception's text in $unused, which no line writes, so the failure was
        # discarded all the same. The variable the catch assigns must reach Write-Host, Write-Output, Write-Warning, Write-Error
        # or throw in the same body.
        unused = 'try { $p.Kill($true) } catch { $unused = "kill failed: $($_.Exception.Message)" }\n'
        self.assertIn("1: a Kill whose failure is not recorded", unbounded_waits(unused))
        written = 'try { $p.Kill($true) } catch { $kill = "kill failed: $($_.Exception.Message)" }; Write-Host $kill\n'
        self.assertEqual(unbounded_waits(written), [])

    def test_r9_adversary_inputs_are_refused_as_workflow_text(self) -> None:
        # r9 (adversary ad2f5e85 A4-A10), verbatim: every one was admitted by the r8 guard (red-r9-ad2f5e85.txt, 12 of 12).
        for label, text in R9_ADVERSARY_WORKFLOWS.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(text), [], label)

    def test_r9_pass_dd7ab741_inputs_are_refused(self) -> None:
        # r9 fix iteration 1 (adversary dd7ab741 A1-A4, verbatim, and siblings): each was admitted by dd7ab741
        # (red-r9-it1-dd7ab741.txt, 13 of 13).
        refused = {
            # A1: a `#` line can hold the quote that closes a string opened on an earlier line; what follows is code.
            "A1 double quote": '$s = "open\n#"; [Diagnostics.Process]::GetCurrentProcess().WaitForExit()',
            "A1 single quote": "$s = 'open\n#'; [Diagnostics.Process]::GetCurrentProcess().WaitForExit()",
            "A1 typographic quote": "$s = “open\n#”; [Diagnostics.Process]::GetCurrentProcess().WaitForExit()",
            "A1 bash command substitution": 'echo "open\n# `wait`"',
            # A2: a needs.<job>.result written inside a '...' literal is text in the script, not a job status.
            "A2 quoted needs result": "$root = @{ needs = @{ t = [Threading.Tasks.TaskCompletionSource[int]]::new().Task } }\n($root).${{ 'needs.t.Result' }}",
            # A3: escapes that write a letter, and a YAML line joined to the next.
            "A3 PowerShell u escape": '$p = [Diagnostics.Process]::GetCurrentProcess()\n$p."W`u{0061}itForExit"()',
            # A4: the cmdlets, aliases and tools that kill.
            "A4 Stop-Process": "$p = Start-Process pwsh -ArgumentList '-NoProfile -Command Start-Sleep 60' -PassThru\nStop-Process -InputObject $p",
            "A4 spps": "$p = Start-Process pwsh -PassThru\nspps -InputObject $p",
            "A4 taskkill": "taskkill /F /PID $p.Id",
            "A4 Stop-Job": "Stop-Job $j",
        }
        for label, body in refused.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(_probe_workflow(body)), [], label)
        yaml_escapes = {
            "A3 YAML x escape": 'steps:\n  - shell: pwsh\n    run: "$p.W\\x61itForExit()"\n',
            "A3 YAML u escape": 'steps:\n  - shell: pwsh\n    run: "$p.W\\u0061itForExit()"\n',
            "A3 YAML escaped line break inside a name": 'steps:\n  - shell: pwsh\n    run: "$p.WaitFor\\\n      Exit()"\n',
        }
        for label, text in yaml_escapes.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(text), [], label)
        # r9 fix iteration 2 (adversary ccb45746 A1-A3, verbatim, and siblings): admitted by ccb45746 (red-r9-it2-ccb45746.txt).
        iteration_2 = {
            "A1 comment line ending in a backslash": _probe_workflow("$j = Start-Job { Start-Sleep -Seconds 600 }\n# x\\\nWait-Job -Job $j"),
            "A1 a path ending in a backslash": _probe_workflow("$d = C:\\temp\\\nWait-Job -Job $j"),
            "A2 YAML escape writes a PowerShell escape": 'steps:\n  - shell: pwsh\n    run: "[Diagnostics.Process]::GetCurrentProcess().\\"W\\x60u{61}itForExit\\"()"\n',
            "A2 YAML u0060": 'steps:\n  - shell: pwsh\n    run: "$p.\\"W\\u0060u{61}itForExit\\"()"\n',
            "A3 splatted Wai key": _probe_workflow("$s = @{ Wai = $true }\nStart-Process -FilePath pwsh -ArgumentList '-NoProfile -NonInteractive -Command \"Start-Sleep -Seconds 600\"' @s"),
            "A3 quoted splatted key": _probe_workflow("$s = @{ 'Wai' = $true }\nStart-Process pwsh @s"),
        }
        for label, text in iteration_2.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(text), [], label)
        self.assertEqual(blocking_names("x: ${{ needs.a.result == 'success' && needs.b-c.result }}\n"), [])
        self.assertEqual(blocking_names("    # a comment that names the result, a wait and a kill, with no quote in it\n"), [])

    def test_r9_siblings_and_admitted_text(self) -> None:
        # Siblings of the class (a name the r8 reader did not model): escapes, look-alike letters and dashes, names reached
        # without a dot, and comment lines that are not only comment.
        refused = {
            "backtick inside a name": "$p.Wait`ForExit()",
            "backtick inside a cmdlet": "W`ait-Job $j",
            "dotless i (a look-alike PowerShell does not equate; refused all the same)": "$p.WaıtForExit()",
            "en dash in a cmdlet": "Wait–Job $j",
            "en dash switch": "Start-Process pwsh –Wai",
            "switch with a value": "Start-Process pwsh -Wait:$true",
            "splatted Wait key": "$s = @{ Wait = $true }; Start-Process pwsh @s",
            "ForEach-Object by name": "$procs | % WaitForExit",
            "MemberName Result": "$tasks | ForEach-Object -MemberName Result",
            "ExpandProperty Result": "$tasks | Select-Object -ExpandProperty Result",
            "module-qualified": "Microsoft.PowerShell.Core\\Wait-Job $j",
            "a comment line that ends a block comment": "#> $p.WaitForExit()",
            "a comment line with a subexpression": "# $($p.WaitForExit())",
            "a comment line with a YAML escape": 'run: "x\n  # \\n$p.WaitForExit()"',
            "a comment line with a GitHub expression": "# ${{ format('{0}', 'x') }} WaitForExit",
            "a comment line with a carriage return": "# x\r$p.WaitForExit()",
            "a comment line with a line separator": "# x $p.WaitForExit()",
            "bash wait": "sleep 600 & wait",
            "Result in a GitHub expression on another context": "x: ${{ steps.a.outputs.Result }}",
            "Result of a PowerShell variable named needs": "$needs.x.Result",
            "thread join": "[Threading.Thread]::new({ }).Join()",
            "runspace script from text": "[powershell]::Create().AddScript($text).Invoke()",
        }
        for label, line in refused.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(f"steps:\n  - run: |\n      {line}\n"), [], label)
        admitted = (
            "# the drain counts only when WaitAll itself returned true",
            "if: ${{ needs.protected-check-route.result != 'success' }}",
            'echo "ubuntu shard matrix result: $SHARDS_RESULT"',
            "$parityResult = Wait-BoundedPipelineChild -Child $c -WaitMilliseconds 900000",
            "Start-Sleep -Seconds (5 * $attempt)",
            "$kills = 1; $waited = $true; $joined = 'a' -join 'b'; Join-Path $a $b",
        )
        for line in admitted:
            with self.subTest(admitted=line):
                self.assertEqual(blocking_names(f"steps:\n  - run: |\n      {line}\n"), [], line)

    def test_r10_pass_6a816f2c_one_character_escapes_are_refused(self) -> None:
        # r10 (adversary 6a816f2c A1, verbatim, and siblings): a one-character escape writes a separator, and the name after it
        # sat right after a letter. Admitted 17 of 17 by 6a816f2c (red-r10-6a816f2c.txt).
        windows = (plan.REPO_ROOT / ".github" / "workflows" / "Windows.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        verbatim = windows.rstrip("\n") + (
            "\n  probe:\n    runs-on: windows-latest\n    steps:\n      - shell: pwsh\n"
            '        run: "$job = Start-Job { Start-Sleep -Seconds 600 }\\nWait-Job $job"\n'
        )
        self.assertEqual(blocking_names(windows), [])
        self.assertNotEqual(blocking_names(verbatim), [])
        refused = {
            "A1 tab Wait-Process": ";\\tWait-Process -Id $PID",
            "A1 tab Stop-Job": ";\\tStop-Job $j",
            "A1 tab Invoke-Expression": ";\\tInvoke-Expression $x",
            "tab -Wait": "Start-Process pwsh\\t-Wait",
            "a backtick inside the name after the escape": "x\\nW`ait-Job $j",
            "bash \\cJ": "x\\cJWait-Job $j",
            "bash octal": "x\\012Wait-Job $j",
            "escaped backslash, then n": "x\\\\nWait-Job $j",
        }
        refused.update({f"YAML \\{letter}": "$j = 1;\\" + letter + "Wait-Job $j" for letter in "0abtnvfreN_LP"})
        for label, body in refused.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names('steps:\n  - shell: pwsh\n    run: "' + body + '"\n'), [], label)
        self.assertNotEqual(blocking_names('steps:\n  - shell: bash\n    run: "sleep 600 &\\nwait"\n'), [])
        # r10 pass 58314be1 A5 (verbatim, and longer chains): each \x5c writes the backslash of the next escape. The number of
        # decodes is pinned at k + 1 for k links, and within len // 3 + 1 texts, at k = 5, 10, 20, 40, 80 (linear in the chain).
        self.assertNotEqual(blocking_names(_probe_workflow(r"echo \x5cx5cx5cx5cx5cx57ait-Job")), [])
        for links in (5, 10, 20, 40, 80):
            with self.subTest(links=links):
                chain = "\\" + "x5c" * links + "x57ait-Job"
                self.assertEqual(len(_decodings(chain)), links + 2)
                self.assertLessEqual(len(_decodings(chain)), len(chain) // 3 + 1)
                self.assertNotEqual(blocking_names(_probe_workflow("echo " + chain)), [])
        # Outside a string PowerShell reads `n as the letter n (the command is nWait-Job); inside one it is data.
        admitted = ('echo "line one\\nline two\\tthree"', "$d = 'C:\\temp\\new\\x'", "printf 'a\\nb\\n'", "$s = 1;`nWait-Job $j")
        for line in admitted:
            with self.subTest(admitted=line):
                self.assertEqual(blocking_names(f"steps:\n  - run: |\n      {line}\n"), [], line)

    def test_r11_pass_7f4c72f3_a_comment_line_folded_onto_an_escape_is_refused(self) -> None:
        # r11 (adversary 7f4c72f3 A1, verbatim, and siblings): in a flow scalar or a folded block scalar YAML strips a line's
        # trailing blanks and folds the line break to a space, and an escape that ended the line (a PowerShell backtick, a bash
        # backslash) takes that space, so `#` starts no comment. Admitted 10 of 10 by 7f4c72f3 (red-r11-7f4c72f3.txt).
        verbatim = "steps:\n  - shell: pwsh\n    run: 'Write-Output x`\n      #; Wait-Event\n      '\n"
        self.assertNotEqual(blocking_names(verbatim), [])

        def flow(quote: str, *lines: str, shell: str = "pwsh") -> str:
            return f"steps:\n  - shell: {shell}\n    run: {quote}" + "\n      ".join(lines) + f"\n      {quote}\n"

        refused = {
            "A1 double-quoted": flow('"', "Write-Output x`", "#; Wait-Event"),
            "trailing blanks after the backtick": flow("'", "Write-Output x`   ", "#; Wait-Event"),
            "a trailing tab after the backtick": flow("'", "Write-Output x`\t", "#; Wait-Job $j"),
            "folded block scalar": "steps:\n  - shell: pwsh\n    run: >\n      Write-Output x`\n      #; Stop-Process -Id 1\n",
            "Invoke-Expression": flow("'", "Write-Output x`", "#; Invoke-Expression $x"),
            "member call": flow("'", "Write-Output x`", "#; [Diagnostics.Process]::GetCurrentProcess().WaitForExit()"),
            "a pipe": flow("'", "Write-Output x`", "#|Wait-Job"),
            "a `#` line ending in a backtick, then the name": flow("'", "Write-Output x`", "#a`", "#; Wait-Event"),
            "bash: a backslash, then trailing blanks": flow("'", "echo x\\  ", "#; pkill sleep", shell="bash"),
            "bash: wait": flow("'", "sleep 600 & echo x\\ ", "#; wait", shell="bash"),
            # cmd reads no `#` comment: `&` and `|` run the command after them.
            "cmd &": "steps:\n  - shell: cmd\n    run: |\n      #& taskkill /F /IM x.exe\n",
            "cmd |": "steps:\n  - shell: cmd\n    run: |\n      #|taskkill /F /IM x.exe\n",
            # PowerShell reads a backtick and a line break inside an argument as part of it (`x`<LF>#` is one token), so a
            # literal block is no different, nor is one empty line between (YAML folds it to that line break).
            "literal block": "steps:\n  - shell: pwsh\n    run: |\n      Write-Output x`\n      #; Wait-Job $j\n",
            "an empty line after the backtick": flow("'", "Write-Output x`", "", "#; Wait-Event"),
            "a blank line after the backtick": flow('"', "Write-Output x`", "   ", "#; Wait-Event"),
            # r11 pass f5de02bc A1 (verbatim, and siblings): a YAML escape writes the last character. Admitted 7 of 7 by
            # f5de02bc (red-r11-it1-f5de02bc.txt).
            "it1 A1 verbatim": '- shell: pwsh\n  run: "Write-Output x\\x60\n    #; Wait-Event\n    "',
            "it1 \\u0060": flow('"', "Write-Output x\\u0060", "#; Wait-Job $j"),
            "it1 \\U00000060": flow('"', "Write-Output x\\U00000060", "#; Stop-Job $j"),
            "it1 \\x60 then trailing blanks": flow('"', "Write-Output x\\x60   ", "#; Wait-Event"),
            "it1 \\x5c then x60, decoded twice": flow('"', "Write-Output x\\x5cx60", "#; Wait-Event"),
            "it1 \\x60, then an empty line": flow('"', "Write-Output x\\x60", "", "#; Wait-Event"),
            "it1 bash: \\x5c writes the backslash": flow('"', "echo x\\x5c", "#; pkill sleep", shell="bash"),
        }
        for label, text in refused.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(text), [], label)
        admitted = {
            "no escape before the `#` line": flow("'", "Write-Output x", "# Wait-Event is named here"),
            "a literal block, no escape": "steps:\n  - run: |\n      Write-Output x\n      # the drain waits on WaitAll\n",
            "a comment line after a comment line": flow("'", "Write-Output x", "#a", "# Wait-Event"),
        }
        for label, text in admitted.items():
            with self.subTest(admitted=label):
                self.assertEqual(blocking_names(text), [], label)

    def test_r11_pass_3294e417_quoted_letters_and_job_status_expressions(self) -> None:
        # r11 fix iteration 2 (adversary 3294e417 A4, A5, verbatim, and siblings). red-r11-it2-3294e417.txt: 13 of 17 wrong.
        def block(body: str, shell: str = "bash") -> str:
            return f"steps:\n  - shell: {shell}\n    run: |\n      " + body.replace("\n", "\n      ") + "\n"

        refused = {
            # A4: bash's quote removal, and PowerShell's (GuardQuotedNameOracleTests), read the name with the quotes gone.
            "A4 verbatim": "steps:\n  - shell: bash\n    run: |\n      wa\\it\n",
            "bash w''ait": block("w''ait"),
            'bash w""ait': block('w""ait'),
            "bash w$'a'it": block("w$'a'it"),
            "bash pk\\ill": block("pk\\ill sleep"),
            "pwsh Wa''it-Job": block("Wa''it-Job $j", "pwsh"),
            "pwsh W'ait-Job'": block("W'ait-Job' $j", "pwsh"),
            'pwsh Wait-J"o"b': block('Wait-J"o"b $j', "pwsh"),
            "pwsh typographic quotes": block("Wa‘’it-Job $j", "pwsh"),
            # A5 holes: a `${{` GitHub never reads (a YAML comment) exempts no member access, and a literal stays text.
            "$needs under a commented ${{": "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      $needs.t.Result\n      # }}\n",
            ".needs under a commented ${{": "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      ($root).needs.t.Result\n      # }}\n",
            "a literal in a multi-line expression": "steps:\n  - run: |\n      ($root).${{\n        'needs.t.Result'\n      }}\n",
        }
        for label, text in refused.items():
            with self.subTest(label):
                self.assertNotEqual(blocking_names(text), [], label)
        admitted = {
            # A5: a job status is not a Task's Result, whatever the expression's layout or reference form.
            "A5 verbatim, folded over lines": "if: >-\n  ${{\n    needs.prepare.result == 'success'\n  }}\n",
            "A5 indexed": "if: ${{ needs['prepare'].result == 'success' }}\n",
            "indexed, over lines": "if: >-\n  ${{\n    needs['prepare'].result == 'success'\n  }}\n",
            "no spaces": "if: ${{needs.prepare.result == 'success'}}\n",
            "two references over lines": "if: >-\n  ${{ needs.a.result == 'success' &&\n     needs.b.result == 'success' }}\n",
        }
        for label, text in admitted.items():
            with self.subTest(admitted=label):
                self.assertEqual(blocking_names(text), [], label)

    def test_r12_pass_fbf9f53e_a_job_status_read_by_index(self) -> None:
        # r12 (adversary fbf9f53e A3, verbatim, and siblings). red-r12-fbf9f53e.txt: 9 of 16 wrong on fbf9f53e, 0 after.
        one = "if: ${{{{ {} }}}}\n"
        folded = "if: >-\n  ${{{{\n    {}\n  }}}}\n"
        admitted = {
            "A3 verbatim": "if: ${{ needs['build']['result'] == 'success' }}\n",
            "A3 verbatim, folded": "if: >-\n  ${{\n    needs['build']['result'] == 'success'\n  }}\n",
            "dotted job, indexed status": one.format("needs.build['result'] == 'success'"),
            "dotted job, indexed status, folded": folded.format("needs.build['result'] == 'success'"),
            "the object filter": one.format("contains(needs.*.result, 'failure')"),
            "the object filter, folded": folded.format("!contains(needs.*.result, 'failure')"),
            "blanks inside the brackets": one.format("needs[ 'build' ][ 'result' ] == 'success'"),
            "any case": one.format("NEEDS['Build']['Result'] == 'success'"),
            "two references": one.format("needs['a']['result'] == 'success' && needs.b['result'] != 'failure'"),
        }
        for label, text in admitted.items():
            with self.subTest(admitted=label):
                self.assertEqual(blocking_names(text), [], label)
        refused = {
            "in a literal": "steps:\n  - run: |\n      ($r).${{ 'needs.t[''result'']' }}\n",
            "$needs under a commented ${{": "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      $needs['t']['Result']\n      # }}\n",
            ".needs under a commented ${{": "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      ($root).needs['t']['Result']\n      # }}\n",
            "an index outside any expression": "steps:\n  - shell: pwsh\n    run: |\n      $t['Result']\n",
            "an unclosed index": "steps:\n  - shell: pwsh\n    run: |\n      $o = needs['t']['Result'\n",
        }
        for label, text in refused.items():
            with self.subTest(refused=label):
                self.assertNotEqual(blocking_names(text), [], label)
        # The status is renamed, not the line skipped: a blocking name after it on the same line is still refused.
        self.assertEqual(blocking_names(one.format("needs['t']['result'].Wait")), ["1: WAIT"])

    def test_r12_pass_3a163ba0_a_literal_holding_braces_and_a_long_sequence_number(self) -> None:
        # r12 fix iteration 1 (adversary 3a163ba0 A1, A2, verbatim, and siblings). red-r12-it1-v2-3a163ba0.txt: 13 of 16 wrong
        # on 3a163ba0 (five of them a ValueError out of int()), 0 after.
        one = "if: ${{{{ {} }}}}\n"

        def bash(body: str) -> str:
            return "steps:\n  - shell: bash\n    run: |\n      " + body + "\n"

        nines = "9" * 4301
        admitted = {
            # A1: a `}}` inside a '...' literal does not end the expression, as written or with its quotes removed.
            "A1 verbatim": "if: ${{ contains('tag }}', needs['build']['result']) }}\n",
            "A1 folded": "if: >-\n  ${{\n    contains('tag }}', needs['build']['result'])\n  }}\n",
            "a doubled quote and }} in a literal": one.format("contains('it''s }}', needs.a.result)"),
            "two literals with }}": one.format("format('{0}}}', 'x}}') != needs.b.result"),
            "an env value": "env:\n  S: ${{ format('}}{0}', needs.a.result) }}\n",
            # A2: bash reads a group whose end or step is past Int64 as text (bash-overflow-r12.txt), and no spelling reaches
            # Python's 4300-digit int() limit.
            "A2 verbatim, a long end": bash("echo item-{" + nines + "..1}"),
            "A2 a long step": bash("echo item-{1..2.." + nines + "}"),
            "A2 a long letter step": bash("echo item-{a..b.." + nines + "}"),
            "past Int64 by one": bash("echo item-{1..9223372036854775808}"),
            "4400 leading zeros": bash("echo item-{" + "0" * 4400 + "1..2}"),
            "a long sequence group is text": bash("w{" + nines + "..1}ait"),
        }
        for label, text in admitted.items():
            with self.subTest(admitted=label):
                self.assertEqual(blocking_names(text), [], label)
        refused = {
            "a literal that holds the status": "steps:\n  - run: |\n      ($r).${{ 'x }} needs.t.Result' }}\n",
            "a status after an unclosed literal": "steps:\n  - run: |\n      ($r).${{ 'x }} $o.Result\n",
            "a name beside a long end": bash("w{a,}it item-{" + nines + "..1}"),
            "a name after a long sequence group": bash("item-{" + nines + "..1}{w,}ait"),
        }
        for label, text in refused.items():
            with self.subTest(refused=label):
                self.assertNotEqual(blocking_names(text), [], label)

    def test_r12_pass_008a6e51_substitutions_implicit_ifs_and_non_ascii_digits(self) -> None:
        # r12 fix iteration 2 (adversary 008a6e51 A2, A3, A4, verbatim, and siblings). red-r12-it2-008a6e51.txt: 13 of 16
        # wrong on 008a6e51, 0 after.
        def bash(body: str) -> str:
            return "steps:\n  - shell: bash\n    run: |\n      " + body + "\n"

        refused = {
            # A2: a word inside a command or process substitution is brace-expanded as a command line of its own.
            "A2 verbatim": bash("echo $(printf %s wa{i,}t)"),
            "inside double quotes": bash('echo "$(wa{i,}t)"'),
            "a backtick substitution": bash("echo `wa{i,}t`"),
            "a process substitution": bash("cat <(pk{i,}ll x)"),
            "nested": bash("echo $(echo $(w{a,}it))"),
            # A3 hole: an `if:` value is renamed only where it can be a job status, never after `$`.
            "an implicit if that reads a Task": "steps:\n  - run: x\n    if: $needs.t.Result\n",
            "an implicit if, member access": "steps:\n  - run: x\n    if: ($root).needs.t.Result\n",
        }
        for label, text in refused.items():
            with self.subTest(refused=label):
                self.assertNotEqual(blocking_names(text), [], label)
        admitted = {
            # A3: GitHub reads an `if:` value as an expression without `${{ }}`.
            "A3 verbatim": "jobs:\n  a:\n    needs: build\n    if: needs['build']['result'] == 'success'\n",
            "dotted": "    if: needs.build.result == 'success'\n",
            "a step if": "      - if: needs.build.result != 'failure'\n",
            "single-quoted": "    if: 'needs.build.result == ''success'''\n",
            "double-quoted": "    if: \"needs['build']['result'] == 'success'\"\n",
            "a folded block": "    if: >-\n      needs.a.result == 'success' &&\n      needs['b']['result'] != 'failure'\n",
            "the object filter": "    if: contains(needs.*.result, 'failure')\n",
            # A4: bash reads only ASCII digits as a sequence number; any other digit leaves the group as text.
            "A4 verbatim": "steps:\n  - shell: bash\n    env: {LC_ALL: C}\n    run: echo {\u0661..\u0665\u0660\u0660\u0660}\n",
            "fullwidth digits": bash("echo {\uff11..\uff15\uff10\uff10\uff10}"),
            "substitutions with no group": bash("echo $(date) $(printf %s x)"),
        }
        for label, text in admitted.items():
            with self.subTest(admitted=label):
                self.assertEqual(blocking_names(text), [], label)
        # Past _SUBSTITUTIONS substitutions on one line, the line is refused as unread.
        self.assertIn(f"4: {BRACE_UNREAD}", blocking_names(bash("echo " + "$(a)" * 70 + " {a,b}")))

    def test_every_generated_job_status_reference_is_admitted_and_its_shell_spellings_refused(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (r12, adversary fbf9f53e A3): generated inputs against an oracle built from GitHub's
        # expression grammar. A reference `needs <job> <property>` (each by member or by index, any case, blanks inside a
        # bracket; the job also by the object filter `.*`) inside a `${{ }}` and outside its '...' literals is a job status:
        # every placement and layout is admitted. The same reference in a literal, or as shell text (no expression, or a
        # `$needs` / `.needs` under a `${{` that only a YAML comment opens) is a Result GitHub never evaluates: each is refused.
        # (An index without quotes is no GitHub syntax; it is the form _unquoted's view writes, read by the tests above.)
        jobs = (".build", ".Build_2", "['build']", "[ 'deploy-x' ]", ".*")
        properties = (".result", ".Result", "['result']", "[ 'RESULT' ]")
        # r12 pass 3a163ba0 A1: and a literal holding `}}` (and a doubled quote) before or after the reference.
        contexts = (
            "{} == 'success'", "contains({}, 'failure')", "!cancelled() && {} != 'skipped'", "{}",
            "contains('tag }}}}', {})", "format('{{0}}}}', 'it''s }}}}') != {}",
        )
        layouts = (
            "if: ${{{{ {} }}}}\n",
            "if: ${{{{{}}}}}\n",
            "if: >-\n  ${{{{\n    {}\n  }}}}\n",
            "steps:\n  - run: echo \"${{{{ {} }}}}\"\n",
            "env:\n  S: ${{{{ {} }}}}\n",
            # r12 pass 008a6e51 A3: an `if:` value is an expression without `${{ }}` (job and step keys, a folded block).
            "    if: {}\n",
            "      - if: {}\n",
            "    if: >-\n      {}\n      && true\n",
        )
        rng = random.Random(20261219)
        admitted: list[str] = []
        refused_wrong: list[str] = []
        checked = 0
        for job in jobs:
            for prop in properties:
                needs = "".join(c.upper() if rng.random() < 0.5 else c for c in "needs")
                reference = needs + job + prop
                literal = needs + job.replace("'", "''") + prop.replace("'", "''")
                for context in contexts:
                    for layout in layouts:
                        text = layout.format(context.format(reference))
                        checked += 1
                        if blocking_names(text):
                            admitted.append(text)
                controls = (
                    "steps:\n  - run: |\n      ($r).${{ '" + literal + "' }}\n",
                    "steps:\n  - shell: pwsh\n    run: |\n      $" + reference + "\n",
                    "steps:\n  - shell: pwsh\n    run: |\n      " + reference + "\n",
                    "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      $" + reference + "\n      # }}\n",
                    "# ${{\nsteps:\n  - shell: pwsh\n    run: |\n      ($root)." + reference + "\n      # }}\n",
                )
                for control in controls:
                    checked += 1
                    if not blocking_names(control):
                        refused_wrong.append(control)
        self.assertEqual(admitted, [])
        self.assertEqual(refused_wrong, [])
        self.assertEqual(checked, len(jobs) * len(properties) * (len(contexts) * len(layouts) + 5))

    def test_every_generated_spelling_of_a_blocking_name_is_refused_where_it_is_written(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4: generated inputs against an exact oracle. Each name in BLOCKING_NAMES (and Result,
        # and the -Wait switch) is spelled as PowerShell would still read it (random case, a backtick before a letter that is no
        # escape, any dash; plus the dotless-i look-alike, which must be refused too), wrapped in a call, member, argument, YAML
        # or comment-like shape, and inserted at a random line of a window of the real tests.yml. Oracle: the line it was
        # inserted on is among the lines refused.
        rng = random.Random(20261219)
        host = plan.WORKFLOW_PATH.read_text(encoding="utf-8").replace("\r\n", "\n").split("\n")
        names = [(name, _NAME_SHAPES) for name in BLOCKING_NAMES + ("Result",)]
        names += [(switch, ("Start-Process pwsh {}", "Receive-Job $j {}")) for switch in ("-Wai", "-Wait", "-Wait:$true")]
        # r9 pass ccb45746 A3: a splatted key binds to -Wait by any prefix.
        names += [(key, ("$s = @{{ {} = $true }}", "$s = @{{ '{}' = $true }}")) for key in ("Wai", "Wait")]
        checked = 0
        admitted: list[str] = []
        for name, shapes in names:
            for shape in shapes + ("split",):
                spelled = _spelling(rng, name)
                if shape == "split":
                    # r9 pass dd7ab741 A3: a YAML double-quoted line that ends in a backslash joins the next with no space.
                    cut = rng.randrange(1, len(name))
                    insert = ['run: "$p.' + name[:cut] + "\\", name[cut:] + '()"']
                else:
                    insert = shape.format(spelled).split("\n")
                start = rng.randrange(0, len(host) - 30)
                at = rng.randrange(0, 30)
                window = host[start : start + at] + [" " * rng.randrange(0, 12) + part for part in insert] + host[start + at : start + 30]
                first = at + 1
                while first > 1 and window[first - 2].endswith("\\"):
                    first -= 1
                refused = {int(hit.split(":")[0]) for hit in blocking_names("\n".join(window))}
                if not refused & set(range(first, at + len(insert) + 1)):
                    admitted.append(f"{name} {shape!r}: " + " | ".join(window[first - 1 : at + len(insert)]))
                checked += 1
        self.assertEqual(admitted, [])
        self.assertGreaterEqual(checked, 500)


# Each shape puts the name ({}) on its last line.
_NAME_SHAPES = (
    "$p.{}(1)", "$p.'{}'()", '$p."{}"()', "[T]::{}(1)", "{} -Job $j", "$a | % {}", "$a | ForEach-Object -MemberName {}",
    "$o.{}", "@{{ x = $o.{} }}", "#> {}", "# $($o.{})", "# x\n{}", "<# {} #>", "run: '{}'", "steps: [{{run: {}}}]",
    "- {}", "run:\n  '{}'", "env: {{P: &a '{}'}}",
    # r9 pass dd7ab741 A1, A2: a `#` line that closes an earlier string, and a quoted needs result.
    '$s = "x\n#"; $o.{}', "$s = 'x\n#'; $o.{}", "$s = \u201cx\n#\u201d; $o.{}", "($r).${{{{ 'needs.t.{}' }}}}",
    # r9 pass ccb45746 A1: a comment line or a word that ends in a backslash, then the name on the next line.
    "# x\\\n{}", "$d = C:\\temp\\\n{}",
    # r10 pass 6a816f2c A1: a one-character backslash escape (YAML, bash) right before the name.
    'run: "$a;\\n{}"', 'run: "x\\t{}"', 'run: "x\\_{}"', "x\\cJ{}",
    # r11 pass 7f4c72f3 A1: a `#` line folded onto a line that ends in an escape (and its trailing blanks).
    "run: 'x`\n#; {}", "run: 'x` \n#;{}", "echo x\\ \n#; {}", "#| {}",
    # r11 pass f5de02bc A1: a YAML escape writes that backtick.
    'run: "x\\x60\n#; {}', 'run: "x\\u0060\n\n#;{}',
)
_ESCAPE_LETTERS = set("0abefnrtuvx")


def _spelling(rng: random.Random, name: str) -> str:
    """One spelling PowerShell reads as `name`: random case, dotless i, a backtick before a non-escape letter, any dash."""
    out = []
    for char in name:
        if char.isalpha():
            char = char.upper() if rng.random() < 0.5 else char.lower()
            if char in "iI" and rng.random() < 0.25:
                char = "ı"
            if char.lower() not in _ESCAPE_LETTERS and rng.random() < 0.2:
                char = "`" + char
            elif char.isascii() and rng.random() < 0.1:
                # r9 pass dd7ab741 A3: a letter written as an escape (PowerShell `u{}, YAML \x and \u).
                # r9 pass ccb45746 A2: a YAML escape that writes the PowerShell escape (\x60 is a backtick).
                char = rng.choice(("`u{{{:x}}}", "\\x{:02x}", "\\u{:04x}", "\\x60u{{{:x}}}")).format(ord(char))
        elif char == "-" and rng.random() < 0.4:
            char = rng.choice("-–—―")
        out.append(char)
    return "".join(out)


def _probe_workflow(body: str) -> str:
    return (
        "name: Probe\non: workflow_dispatch\njobs:\n  probe:\n    runs-on: windows-latest\n    steps:\n"
        "      - shell: pwsh\n        run: |\n" + textwrap.indent(body.rstrip("\n") + "\n", "          ")
    )


# r9: adversary ad2f5e85 A4-A10, verbatim.
R9_ADVERSARY_WORKFLOWS = {
    "A4 param(${ms}) shadowing": _probe_workflow("$ms = 0; function Show-Probe { param(${ms}) $p.WaitForExit($ms) }; Show-Probe (-1)"),
    "A4 Tee-Object -Variable": _probe_workflow("$ms = 0\n-1 | Tee-Object -Variable ('m' + 's') | Out-Null\n$p.WaitForExit($ms)"),
    "A5 block comment hides an assignment": _probe_workflow("cmd.exe /d /c exit -1\n<#\n$LASTEXITCODE = 0\n#>\n$p.WaitForExit($LASTEXITCODE)"),
    "A6 -as [string]": _probe_workflow("$e = [int]10 -as [string]\n$t = 9\nif ($e -le $t -and $p.WaitForExit([int]($t - $e))) { }"),
    "A7 Wait-Event 0xffffffff": _probe_workflow("Wait-Event -Timeout 0xffffffff"),
    "A7 Wait-Job 0xffffffff": _probe_workflow("Wait-Job -Job $j -Timeout 0xffffffff"),
    "A7 Start-Process -Wai": _probe_workflow("Start-Process -FilePath pwsh -ArgumentList '-NoProfile -Command \"Start-Sleep 600\"' -Wai"),
    "A8 Task.Result": _probe_workflow("$work = [Threading.Tasks.TaskCompletionSource[int]]::new()\n$work.Task.Result"),
    "A9 kept as a length": _probe_workflow('try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; Write-Host "$($kill.Length)"'),
    "A9 Clear-Variable": _probe_workflow('try { $p.Kill($true) } catch { $kill = "failed $($_.Exception.Message)" }; Clear-Variable kill; Write-Host $kill'),
    "A10 body on the line after run:": (
        "name: Proof\non: workflow_dispatch\njobs:\n  proof:\n    runs-on: windows-latest\n    steps:\n      - shell: pwsh\n        run:\n"
        "          '[Diagnostics.Process]::GetCurrentProcess().WaitForExit()'\n"
    ),
    "A10 flow-style anchor": (
        "name: Proof\non: workflow_dispatch\nenv: {PROBE: &slow '[Diagnostics.Process]::GetCurrentProcess().WaitForExit()'}\njobs:\n"
        "  proof:\n    runs-on: windows-latest\n    steps: [{shell: pwsh, run: *slow}]\n"
    ),
}


# r9: _fold claims to compare names the way PowerShell does (OrdinalIgnoreCase). .NET is the oracle: every character that
# OrdinalIgnoreCase equates with an ASCII letter must fold to that letter, or a look-alike spelling of a name goes unread.
_FOLD_ORACLE = r"""
$found = [System.Collections.Generic.List[string]]::new()
$comparer = [StringComparer]::OrdinalIgnoreCase
# Equal strings have equal hashes (the comparer's contract), so a hash match is the candidate and Equals decides.
$byHash = @{}
foreach ($letter in [char[]]'ABCDEFGHIJKLMNOPQRSTUVWXYZ') { $byHash[$comparer.GetHashCode([string]$letter)] = [string]$letter }
for ($code = 0; $code -le 0xFFFF; $code++) {
  if ($code -ge 0xD800 -and $code -le 0xDFFF) { continue }
  $text = [string][char]$code
  $letter = $byHash[$comparer.GetHashCode($text)]
  if ($null -ne $letter -and $comparer.Equals($text, $letter)) { $found.Add("$code=$letter") }
}
'checked=' + (0x10000 - 0x800) + ';' + ($found -join ',')
"""


class GuardNameFoldOracleTests(unittest.TestCase):
    """r9: the raw-text guard's name fold matches .NET's OrdinalIgnoreCase, which PowerShell uses for member and command names."""

    @unittest.skipUnless(PWSH, "pwsh is needed as the oracle")
    def test_every_character_powershell_equates_with_a_letter_folds_to_it(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "fold.ps1"
            script.write_text(_FOLD_ORACLE, encoding="utf-8")
            done = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script)],
                capture_output=True, text=True, timeout=300, creationflags=_NO_WINDOW,
            )
        self.assertEqual(done.returncode, 0, done.stderr)
        checked, _, listed = done.stdout.strip().partition(";")
        self.assertEqual(checked, "checked=63488")
        pairs = [item.split("=") for item in listed.split(",") if item]
        # The 52 ASCII letters at least (the oracle is not vacuous); .NET 8 equates no other character with one.
        self.assertGreaterEqual(len(pairs), 52)
        for code, letter in pairs:
            with self.subTest(code=f"U+{int(code):04X}"):
                self.assertEqual(_fold(chr(int(code))), letter)
        # _fold may map more (Python upper-cases U+0131 to I and U+017F to S): that only refuses a look-alike as well.


# r10 (adversary 6a816f2c A1; FIX-ROUND-CLASS-SWEEP-1 item 4): the oracle's own reading of a YAML double-quoted scalar, from
# the YAML 1.2 escape table (spec 5.7), independent of the guard's views; PowerShell's parser then says what the run body calls.
_YAML_ESCAPES = {
    "0": "\x00", "a": "\x07", "b": "\x08", "t": "\t", "\t": "\t", "n": "\n", "v": "\x0b", "f": "\x0c", "r": "\r", "e": "\x1b",
    " ": " ", '"': '"', "/": "/", "\\": "\\", "N": "\x85", "_": "\xa0", "L": " ", "P": " ",
}
_YAML_HEX_ESCAPES = ("x0a", "x09", "x20", "x3b", "x0d", "u2028", "u0085", "U0000000a")


def _yaml_double_quoted(body: str) -> str:
    out: list[str] = []
    index = 0
    while index < len(body):
        if body[index] != "\\":
            out.append(body[index])
            index += 1
            continue
        escape = body[index + 1]
        if escape in _YAML_ESCAPES:
            out.append(_YAML_ESCAPES[escape])
            index += 2
            continue
        width = {"x": 2, "u": 4, "U": 8}[escape]
        out.append(chr(int(body[index + 2 : index + 2 + width], 16)))
        index += 2 + width
    return "".join(out)


_PARSE_ORACLE = r"""
param([string]$In)
$scripts = Get-Content -LiteralPath $In -Raw -Encoding utf8 | ConvertFrom-Json
$out = foreach ($script in $scripts) {
  $tokens = $null; $errors = $null
  $ast = [System.Management.Automation.Language.Parser]::ParseInput($script, [ref]$tokens, [ref]$errors)
  $names = [System.Collections.Generic.List[string]]::new()
  foreach ($node in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)) {
    $name = $node.GetCommandName(); if ($name) { $names.Add($name) }
  }
  foreach ($node in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.MemberExpressionAst] }, $true)) {
    if ($node.Member -is [System.Management.Automation.Language.StringConstantExpressionAst]) { $names.Add($node.Member.Value) }
  }
  , @($names)
}
ConvertTo-Json -Compress -Depth 3 -InputObject @($out)
"""


class GuardEscapeOracleTests(unittest.TestCase):
    """r10: differential, every YAML escape before a call against what PowerShell's parser reads in the decoded run body."""

    @unittest.skipUnless(PWSH, "pwsh is needed as the oracle")
    def test_every_call_the_decoded_run_body_makes_is_refused_in_the_raw_text(self) -> None:
        escapes = list(_YAML_ESCAPES) + list(_YAML_HEX_ESCAPES)
        targets = ("Wait-Job $j", "Wait-Process -Id $PID", "Stop-Job $j", "Invoke-Expression $x", "iex $x", "spps -Id 1", "[T]::WaitOne()")
        prefixes = ("$j = 1;", "$j = 1", "x", "{ 1 }")
        cases = [prefix + "\\" + escape + target for escape in escapes for target in targets for prefix in prefixes]
        with tempfile.TemporaryDirectory() as tmp:
            source, script = Path(tmp) / "bodies.json", Path(tmp) / "parse.ps1"
            source.write_text(json.dumps([_yaml_double_quoted(body) for body in cases]), encoding="utf-8")
            script.write_text(_PARSE_ORACLE, encoding="utf-8")
            done = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), "-In", str(source)],
                capture_output=True, text=True, encoding="utf-8", timeout=300, creationflags=_NO_WINDOW,
            )
        self.assertEqual(done.returncode, 0, done.stderr)
        called = json.loads(done.stdout)
        self.assertEqual(len(called), len(cases))
        blocking = {name.upper() for name in BLOCKING_NAMES}
        positives, admitted = 0, []
        for body, names in zip(cases, called):
            # A module-qualified or path-like command name (`\Wait-Job`) is read by its last part.
            if not {str(name).rsplit("\\", 1)[-1].upper() for name in names} & blocking:
                continue
            positives += 1
            if blocking_names('steps:\n  - shell: pwsh\n    run: "' + body + '"\n') == []:
                admitted.append(body)
        self.assertEqual(admitted, [])
        # Not vacuous: at least every separator escape in front of each command after `;` is a call PowerShell makes.
        self.assertGreaterEqual(positives, 300, positives)


# r11 (adversary 7f4c72f3 A1; FIX-ROUND-CLASS-SWEEP-1 item 4): the oracle's own reading of a multi-line flow scalar, from YAML
# 1.2 line folding (spec 6.5 and 7.3), independent of the guard: a line's trailing blanks and the next line's leading blanks are
# dropped, one line break between two lines is read as a space, and each empty line between them as a line break.
def _yaml_flow_folded(lines: list[str]) -> str:
    parts = [lines[0].rstrip(" \t")] + [line.strip(" \t") for line in lines[1:-1]] + [lines[-1].lstrip(" \t")]
    out, empty = parts[0], 0
    for number, part in enumerate(parts[1:], start=1):
        if part == "" and number < len(parts) - 1:
            empty += 1
            continue
        out += "\n" * empty if empty else " "
        out += part
        empty = 0
    return out


class GuardFoldedCommentOracleTests(unittest.TestCase):
    """r11: differential, every `#` line folded onto the line before it against what PowerShell's parser reads."""

    def test_the_folding_oracle_reads_the_spec_examples(self) -> None:
        # The oracle itself, on the shapes it is used for: one break is a space, an empty line is a break, blanks go.
        self.assertEqual(_yaml_flow_folded(["a`  ", "  #; b", "  "]), "a` #; b ")
        self.assertEqual(_yaml_flow_folded(["a`", "  ", "#; b", ""]), "a`\n#; b ")
        self.assertEqual(_yaml_flow_folded(["a", "", "", "b"]), "a\n\nb")

    @unittest.skipUnless(PWSH, "pwsh is needed as the oracle")
    def test_every_call_the_folded_run_body_makes_is_refused_in_the_raw_text(self) -> None:
        targets = ("Wait-Job $j", "Stop-Job $j", "iex $x", "[T]::WaitOne()")
        prefixes = ("Write-Output x", "$j = 1")
        # r11 pass f5de02bc A1: and YAML escapes that write the backtick (decoded by the oracle in a double-quoted scalar;
        # literal text in a single-quoted one).
        endings = ("", "`", "` ", "`\t", "``", " ", "\\x60", "\\u0060 ", "\\U00000060", "\\x60\\x60")
        middles: tuple[tuple[str, ...], ...] = ((), ("",), ("#a`",), ("#a",))
        comments = ("#; {}", "# {}", "#{}", "#;{}", "#|{}")
        cases = [
            (quote, [prefix + ending, *middle, comment.format(target), ""])
            for quote in "'\""
            for prefix in prefixes
            for ending in endings
            for middle in middles
            for comment in comments
            for target in targets
        ]
        with tempfile.TemporaryDirectory() as tmp:
            source, script = Path(tmp) / "bodies.json", Path(tmp) / "parse.ps1"
            # Folded first (only unescaped blanks are stripped), then a double-quoted scalar's escapes decoded (spec 5.7).
            bodies = [_yaml_flow_folded(lines) for _quote, lines in cases]
            bodies = [_yaml_double_quoted(body) if quote == '"' else body for (quote, _lines), body in zip(cases, bodies)]
            source.write_text(json.dumps(bodies), encoding="utf-8")
            script.write_text(_PARSE_ORACLE, encoding="utf-8")
            done = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), "-In", str(source)],
                capture_output=True, text=True, encoding="utf-8", timeout=300, creationflags=_NO_WINDOW,
            )
        self.assertEqual(done.returncode, 0, done.stderr)
        called = json.loads(done.stdout)
        self.assertEqual(len(called), len(cases))
        blocking = {name.upper() for name in BLOCKING_NAMES}
        positives, negatives, admitted = 0, 0, []
        for (quote, lines), names in zip(cases, called):
            if not {str(name).rsplit("\\", 1)[-1].upper() for name in names} & blocking:
                negatives += 1
                continue
            positives += 1
            text = f"steps:\n  - shell: pwsh\n    run: {quote}" + "\n      ".join(lines) + f"{quote}\n"
            if blocking_names(text) == []:
                admitted.append(repr(lines))
        self.assertEqual(admitted, [])
        # Not vacuous both ways (3200 cases; 648 calls and 2552 comments measured): the escape endings make calls, and the
        # plain endings, an escaped backtick and two line breaks leave comments.
        self.assertEqual(len(cases), 3200)
        self.assertGreaterEqual(positives, 600, positives)
        self.assertGreaterEqual(negatives, 2000, negatives)


class GuardQuotedNameOracleTests(unittest.TestCase):
    """r11 (adversary 3294e417 A4; FIX-ROUND-CLASS-SWEEP-1 item 4): differential, quotes inside a command name against what
    PowerShell's parser reads as the command's name."""

    @unittest.skipUnless(PWSH, "pwsh is needed as the oracle")
    def test_every_command_name_powershell_reads_through_quotes_is_refused(self) -> None:
        rng = random.Random(20261219)
        pairs = ("''", '""', "‘’", "“”")
        cases: list[str] = []
        for name in BLOCKING_NAMES:
            if len(name) < 2:
                continue
            for _ in range(4):
                cut = rng.randrange(1, len(name))
                stop = rng.randrange(cut, len(name) + 1)
                open_, close = rng.choice(pairs)
                # An empty pair inside the name, the tail quoted, and a middle piece quoted.
                cases += [name[:cut] + open_ + close + name[cut:], name[:cut] + open_ + name[cut:] + close]
                cases.append(name[:cut] + open_ + name[cut:stop] + close + name[stop:])
        cases = [case + " $x" for case in dict.fromkeys(cases)]
        with tempfile.TemporaryDirectory() as tmp:
            source, script = Path(tmp) / "bodies.json", Path(tmp) / "parse.ps1"
            source.write_text(json.dumps(cases), encoding="utf-8")
            script.write_text(_PARSE_ORACLE, encoding="utf-8")
            done = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), "-In", str(source)],
                capture_output=True, text=True, encoding="utf-8", timeout=300, creationflags=_NO_WINDOW,
            )
        self.assertEqual(done.returncode, 0, done.stderr)
        called = json.loads(done.stdout)
        self.assertEqual(len(called), len(cases))
        blocking = {name.upper() for name in BLOCKING_NAMES}
        positives, admitted = 0, []
        for body, names in zip(cases, called):
            if not {str(name).rsplit("\\", 1)[-1].upper() for name in names} & blocking:
                continue
            positives += 1
            if blocking_names(f"steps:\n  - shell: pwsh\n    run: |\n      {body}\n") == []:
                admitted.append(body)
        self.assertEqual(admitted, [])
        # Not vacuous: PowerShell reads most of these as the name itself (463 measured; 3294e417 admitted 387 of them).
        self.assertGreaterEqual(positives, 400, positives)


# r12 (r11 OPEN, BOUNDED-WAIT-GUARD-BASH-BRACE-EXPANSION-1; FIX-ROUND-CLASS-SWEEP-1 item 4): bash is the oracle for _braced.
# Git for Windows' bash by its install path on Windows (a bare `bash` there can be WSL's launcher); `bash` on PATH elsewhere.
_GIT_BASH = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Git" / "bin" / "bash.exe"
BASH = (str(_GIT_BASH) if _GIT_BASH.is_file() else None) if os.name == "nt" else shutil.which("bash")
# Pieces of a generated word: groups, sequences (letters only within one case: a sequence that crosses `Z..a` writes a backtick,
# which bash then runs as a command substitution), quotes, escapes and a parameter expansion of an unset variable.
_BRACE_TOKENS = (
    "{", "}", ",", "a", "b", "c", "..", "{a..c}", "{1..3}", "{a..e..2}", "{c..a}", "{01..3}", "{-2..1}", "{,}", "{a}",
    "'{a,b}'", '"x,y"', "'a'", '"b"', "\\,", "\\{", "\\}", "${x}", "{!..#}", "'}'", '"{"', "\\..", "{A..C}", "{z..x}",
)


def _bash_quote_removal(word: str) -> str:
    """bash's quote removal of one word made of _BRACE_TOKENS pieces (`${x}` expands to nothing: x is unset)."""
    out, k, word = [], 0, word.replace("${x}", "")
    while k < len(word):
        c = word[k]
        if c == "\\" and k + 1 < len(word):
            out.append(word[k + 1])
            k += 2
        elif c == "'":
            end = word.index("'", k + 1)
            out.append(word[k + 1 : end])
            k = end + 1
        elif c == '"':
            end = word.index('"', k + 1)
            out.append(word[k + 1 : end])
            k = end + 1
        else:
            out.append(c)
            k += 1
    return "".join(out)


def _bash_words(words: list[str]) -> list[list[str]]:
    """Each word as bash expands it (`printf '<%s>\\n' <word>`), in one bash process fed on stdin; empty words dropped."""
    script = "".join(f"printf '<%s>\\n' {word}; echo @@\n" for word in words)
    env = {key: value for key, value in os.environ.items() if key != "x"}
    done = subprocess.run(
        [BASH, "--noprofile", "--norc", "-s"], input=script, capture_output=True, text=True, encoding="utf-8", timeout=240,
        env=env, creationflags=_NO_WINDOW,
    )
    if done.returncode != 0 or done.stderr:
        raise AssertionError(f"bash failed: {done.returncode} {done.stderr[:500]}")
    chunks = done.stdout.split("@@\n")[: len(words)]
    if len(chunks) != len(words):
        raise AssertionError(f"bash answered {len(chunks)} of {len(words)} words")
    return [[line[1:-1] for line in chunk.splitlines() if line.startswith("<") and line.endswith(">") and line != "<>"] for chunk in chunks]


@unittest.skipUnless(BASH, "bash is needed as the oracle")
class GuardBraceExpansionOracleTests(unittest.TestCase):
    """r12: differential, _brace_words against bash's own brace expansion, and every name bash expands a word to refused."""

    def test_every_generated_word_expands_to_exactly_the_words_bash_gives(self) -> None:
        rng = random.Random(20261219)
        words = ["".join(rng.choice(_BRACE_TOKENS) for _ in range(rng.randrange(1, 9))) for _ in range(1500)]
        expected = _bash_words(words)
        wrong = []
        for word, bash in zip(words, expected):
            try:
                ours = [each for each in (_bash_quote_removal(w) for w in _brace_words(word)) if each]
            except _BraceCap:
                ours = ["<cap>"]
            if ours != bash:
                wrong.append(f"{word!r}: bash={bash[:8]} ours={ours[:8]}")
        self.assertEqual(wrong, [])
        # Not vacuous: most words hold a group bash expands into more than one word.
        self.assertGreater(sum(len(each) > 1 for each in expected), 600)

    def test_every_name_bash_expands_a_word_to_is_refused(self) -> None:
        # Each blocking name cut into pieces and written through groups, sequences and quotes. Oracle: bash's words; every word
        # that holds a blocking name whole must have its line refused. Words that hold none are counted, not judged.
        rng = random.Random(20261219)
        shapes = (
            "{p}{{{m},}}{s}", "{p}{{x,{m}}}{s}", "{{{p},q}}{m}{{{s},}}", "{p}{{{{{m},y}},z}}{s}", "{p}{{'{m}',}}{s}",
            "{p}{{\"{m}\",x}}{s}", "{p}\\{{{m},}}\\}}{s}", "{p}{{{m}}}{s}", "{{x,}}{p}{m}{{,{s}}}", "{p}{{{m},}}{{,y}}{s}",
        )
        cases = []
        for name in BLOCKING_NAMES:
            for shape in shapes:
                cut = rng.randrange(1, len(name)) if len(name) > 1 else 1
                end = rng.randrange(cut, len(name) + 1)
                word = shape.format(p=name[:cut], m=name[cut:end] or "x", s=name[end:])
                letter = rng.randrange(len(name))
                if name[letter].isalpha():
                    cases.append(name[:letter] + "{" + name[letter] + ".." + name[letter] + "}" + name[letter + 1 :])
                cases.append(word)
        expanded = _bash_words(cases)
        blocking = {name.upper() for name in BLOCKING_NAMES}
        positives, admitted = 0, []
        # r12 pass 008a6e51 A2: bash expands a word inside a command or process substitution the same way, as a command
        # line of its own, wherever the substitution sits (inside double quotes too, and nested).
        placements = ("{} $x", "echo $({} $x)", "echo \"$({})\"", "echo `{}`", "cat <({})", "echo $(echo $({}))")
        for word, words in zip(cases, expanded):
            if not {each.upper() for each in words} & blocking:
                continue
            positives += 1
            for placement in placements:
                if blocking_names("steps:\n  - shell: bash\n    run: |\n      " + placement.format(word) + "\n") == []:
                    admitted.append(f"{placement.format(word)!r} -> {words[:6]}")
        self.assertEqual(admitted, [])
        self.assertGreater(positives, 5 * len(BLOCKING_NAMES))

    def test_every_sequence_number_at_the_bounds_expands_as_bash_expands_it(self) -> None:
        # r12 pass 3a163ba0 A2: ends and steps around Int64 and past Python's 4300-digit int() limit. bash reads a group whose
        # number does not fit Int64 as text; ours must give exactly bash's words, never raise.
        top, bottom = 2**63 - 1, -(2**63)
        numbers = [
            str(top), str(top + 1), str(bottom), str(bottom - 1), "9" * 19, "9" * 20, "9" * 4300, "9" * 4301,
            "0" * 4400 + "1", "-" + "0" * 4400 + "2", "+3", "-0", "007",
            # r12 pass 008a6e51 A4: digits bash's strtoimax does not read (Arabic-Indic, fullwidth).
            "١٥", "٥٠٠٠", "１０",
        ]
        words = []
        for number in numbers:
            words += [f"w{{1..{number}..{top}}}x", f"w{{{number}..{number}}}x", f"w{{1..2..{number}}}x", f"w{{a..b..{number}}}x"]
        words += [f"w{{{top}..{top - 2}}}x", f"w{{{bottom}..{bottom + 2}}}x", f"w{{{bottom + 3}..0..{top}}}x"]
        # (A count in the billions is not fed: bash tries to build it. Ours refuses any group past _BRACE_WORDS words.)
        expected = _bash_words(words)
        wrong = []
        for word, bash in zip(words, expected):
            try:
                ours = [each for each in (_bash_quote_removal(w) for w in _brace_words(word)) if each]
            except _BraceCap:
                ours = ["<cap>"]
            if ours != bash:
                wrong.append(f"{word[:60]!r}: bash={[w[:40] for w in bash[:4]]} ours={[w[:40] for w in ours[:4]]}")
        self.assertEqual(wrong, [])

    def test_a_word_past_the_bounds_is_refused_as_unread(self) -> None:
        # Past _BRACE_WORDS words, or groups nested past _BRACE_DEPTH, the line is refused, not skipped.
        for label, word in {
            "13 groups of two": "{a,b}" * 13,
            "a long sequence": "{1..5000}",
            "deep nesting": "{" * 60 + "a,b" + "}" * 60,
            "deep ${": "${" * 60 + "x,y" + "}" * 60,
        }.items():
            with self.subTest(label):
                self.assertIn(f"4: {BRACE_UNREAD}", blocking_names("steps:\n  - shell: bash\n    run: |\n      " + word + "\n"))
        # A line with no comma and no `..` holds no group, however deep its ${...} nest: it is read as written only.
        self.assertEqual(blocking_names("steps:\n  - shell: bash\n    run: |\n      " + "${" * 60 + "x" + "}" * 60 + "\n"), [])
        # Just inside the bounds, an ordinary line is read and admitted.
        self.assertEqual(blocking_names("steps:\n  - shell: bash\n    run: |\n      echo {a,b}{a,b}{a,b} {1..4000}\n"), [])


# r7 (FIX-ROUND-CLASS-SWEEP-1 item 4): the guard parses PowerShell numbers, so it is checked against PowerShell itself. Every
# generated timeout the guard admits must convert, the way the method binder converts it, to a non-negative Int32 (or fail to
# convert, so the wait throws instead of waiting).
_ORACLE_ATOMS = (
    "0", "1", "15000", "007", "0x1", "0xFFFFFFFF", "0x7FFFFFFF", "-1", "- 1", "-0x1", "-0", "(1)", "(- (1))",
    "[int]::Parse('-1')", "[int]'-1'", "'-1'", "-bnot 0", "[Threading.Timeout]::Infinite", "[int]::MinValue",
    "[int]::MaxValue", "1e0", "-1e0", "1kb", "0.4", "-0.4", "-0.6", "[double]::NaN", "$Bound", "-$Bound", "$Bound - 1001",
    "[int](2 - 3)", "[Math]::Max(0, -5)", "[int][Math]::Max(0, -5)", "[Math]::Max(-1, -5)", "[Math]::Min(0, -1)",
    "[int][Math]::Max(0, $Bound - 2000)", "[int][Math]::Max(0, [double]::NaN)",
)
_ORACLE_PRELUDE = "param([ValidateRange(0, 3600000)][int]$Bound = 1000)\n"


def _oracle_expressions() -> list[str]:
    exprs = list(_ORACLE_ATOMS)
    for a in _ORACLE_ATOMS:
        exprs += [f"-({a})", f"[int]({a})", f"[Math]::Max(0, {a})", f"[int][Math]::Max(0, {a})", f"[Math]::Max({a}, 0)"]
        for b in _ORACLE_ATOMS:
            exprs += [f"{a} - {b}", f"[int][Math]::Max({a}, {b})"]
    return list(dict.fromkeys(exprs))


_ORACLE_SCRIPT = r"""
param([string]$In)
$Bound = 1000
$exprs = Get-Content -LiteralPath $In -Raw | ConvertFrom-Json
$out = foreach ($x in $exprs) {
  try { $v = Invoke-Expression $x; try { $i = [int]$v; if ($i -lt 0) { 'NEG' } else { 'OK' } } catch { 'THROW' } } catch { 'ERR' }
}
ConvertTo-Json -Compress -InputObject @($out)
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class GuardTimeoutOracleTests(unittest.TestCase):
    """Differential: the guard's verdict on each generated timeout against PowerShell's own value for it."""

    def test_every_timeout_the_guard_admits_is_non_negative_in_powershell(self) -> None:
        exprs = _oracle_expressions()
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "exprs.json"
            source.write_text(json.dumps(exprs), encoding="utf-8")
            script = Path(tmp) / "oracle.ps1"
            script.write_text(_ORACLE_SCRIPT, encoding="utf-8")
            proc = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), "-In", str(source)],
                capture_output=True, text=True, timeout=240, creationflags=_NO_WINDOW,
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        verdicts = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len(verdicts), len(exprs))
        oracle = dict(zip(exprs, verdicts))
        self.assertTrue(set(verdicts) <= {"OK", "NEG", "THROW", "ERR"}, set(verdicts))
        admitted: dict[str, list[str]] = {}
        for expr in exprs:
            for shape in (f"$p.WaitForExit({expr})", f"$ms = {expr}\n$p.WaitForExit($ms)", f"[Threading.Tasks.Task]::WaitAll($pumps, {expr})"):
                if unbounded_waits(_ORACLE_PRELUDE + shape + "\n") == []:
                    admitted.setdefault(expr, []).append(shape)
        wrong = {expr: shapes for expr, shapes in admitted.items() if oracle[expr] == "NEG"}
        self.assertEqual(wrong, {}, "the guard admitted a timeout PowerShell reads as negative (infinite or out of range)")
        # Not vacuous: the oracle saw negative values, and the guard still admits the plain bounded shapes.
        self.assertGreater(verdicts.count("NEG"), 100)
        for expr in ("0", "15000", "$Bound", "[int][Math]::Max(0, $Bound - 2000)"):
            with self.subTest(admitted=expr):
                self.assertEqual(oracle[expr], "OK")
                self.assertIn(expr, admitted)


# r8 (adversary f6977241 A5; FIX-ROUND-CLASS-SWEEP-1 item 4): the guarded difference `[int]($t - $e)` is admitted only after
# `$e -le $t -and`, and what PowerShell does with the text before that comparison decides whether the wait can see a negative
# difference. Generated condition lines are run by PowerShell with a recording WaitForExit, and every line on which PowerShell
# passed a negative timeout must be refused by the guard.
_DIFFERENCE_LEADS = (
    "", "$true -or ", "$false -or ", "$true -and ", "-not ", "!", "1 -eq 1 -or ", "$null -or ", "$true -xor ", "0 -lt 1 -or ",
    # r8 pass 2 (adversary 39457f73 A3): the disjunct on the line before, with and without a backtick continuation.
    "$true -or\n", "$true -or `\n",
)
_DIFFERENCE_WRAPPERS = ("{0}", "if ({0}) {{ }}", "$r = {0}", "$r += {0}", "$r = ({0})", "$r = -not ({0})", "$r = @({0})", "while ({0}) {{ break }}", "$r = $({0})")
_DIFFERENCE_VALUES = (("[long]1", "0"), ("[long]0", "5"))


def _difference_bodies() -> list[str]:
    bodies = []
    for e, t in _DIFFERENCE_VALUES:
        for op in ("-le", "-lt"):
            for lead in _DIFFERENCE_LEADS:
                for wrapper in _DIFFERENCE_WRAPPERS:
                    condition = f"{lead}$e {op} $t -and $p.WaitForExit([int]($t - $e))"
                    bodies.append(f"$e = {e}\n$t = {t}\n" + wrapper.format(condition))
    return bodies


_DIFFERENCE_ORACLE = r"""
param([string]$In)
$bodies = Get-Content -LiteralPath $In -Raw | ConvertFrom-Json
$out = foreach ($b in $bodies) {
  $script:seen = [Collections.Generic.List[object]]::new()
  $p = [pscustomobject]@{}
  $p | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { $script:seen.Add($args[0]); $true }
  try { $null = Invoke-Expression $b; if (@($script:seen | Where-Object { [long]$_ -lt 0 }).Count) { 'NEG' } else { 'OK' } } catch { 'ERR' }
}
ConvertTo-Json -Compress -InputObject @($out)
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class GuardDifferenceOracleTests(unittest.TestCase):
    """Differential: the guard's verdict on each generated guarded-difference line against what PowerShell passes to the wait."""

    def test_every_guarded_difference_the_guard_admits_is_non_negative_in_powershell(self) -> None:
        bodies = _difference_bodies()
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "bodies.json"
            source.write_text(json.dumps(bodies), encoding="utf-8")
            script = Path(tmp) / "oracle.ps1"
            script.write_text(_DIFFERENCE_ORACLE, encoding="utf-8")
            proc = subprocess.run(
                [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script), "-In", str(source)],
                capture_output=True, text=True, timeout=240, creationflags=_NO_WINDOW,
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        verdicts = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertEqual(len(verdicts), len(bodies))
        self.assertTrue(set(verdicts) <= {"OK", "NEG", "ERR"}, set(verdicts))
        admitted = [body for body in bodies if unbounded_waits(body + "\n") == []]
        wrong = [body for body, verdict in zip(bodies, verdicts) if verdict == "NEG" and body in admitted]
        self.assertEqual(wrong, [], "the guard admitted a guarded difference PowerShell passed to the wait as negative")
        # Not vacuous: PowerShell did pass negative differences, and the runner's own shapes are still admitted.
        self.assertGreater(verdicts.count("NEG"), 20)
        for body in ("$e = [long]1\n$t = 0\n$r = -not ($e -le $t -and $p.WaitForExit([int]($t - $e)))",
                     "$e = [long]1\n$t = 0\nif ($e -le $t -and $p.WaitForExit([int]($t - $e))) { }"):
            with self.subTest(admitted=body):
                self.assertIn(body, admitted)


_PRELUDE = r"""
$ErrorActionPreference = 'Stop'
Set-StrictMode -Off
# Start-BoundedPipelineChild resolves tests\build-ci-pipeline\release\pipeline_tests.exe; the stub child is pwsh.
function Resolve-Path { param([Parameter(ValueFromRemainingArguments = $true)]$Ignored) [pscustomobject]@{ Path = $env:BC_PWSH } }
$env:GITHUB_WORKSPACE = $env:BC_TMP
"""


def run_ps(body: str, seams: dict[str, str] | None = None, code: str = "") -> dict:
    """Runs the runner taken from tests.yml, then `code` (other step lines, verbatim), then `body`; returns the last JSON line.

    `seams`: text of the runner or of `code` replaced by a fake's name; each must occur, so a seam cannot silently miss.
    """
    assert PWSH, "pwsh is required"
    block = runner_block(_pipeline_step(_part_job())) + code
    for old, new in (seams or {}).items():
        assert old in block, f"the seam text is not in the step: {old!r}"
        block = block.replace(old, new)
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "probe.ps1"
        script.write_text(_PRELUDE + block + body, encoding="utf-8")
        env = dict(os.environ, BC_PWSH=PWSH, BC_TMP=tmp)
        proc = subprocess.run(
            [PWSH, "-NoProfile", "-NonInteractive", "-File", str(script)],
            capture_output=True, text=True, timeout=240, env=env, creationflags=_NO_WINDOW,
        )
    if proc.returncode != 0:
        raise AssertionError(f"probe failed rc={proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}")
    line = [ln for ln in proc.stdout.splitlines() if ln.startswith("{")][-1]
    return json.loads(line)


_CHILD = r"""
function Start-Stub([string]$Name, [string]$Command) {
    Start-BoundedPipelineChild -Name $Name -Arguments @('-NoProfile', '-NonInteractive', '-Command', $Command) -OutputPath (Join-Path $env:BC_TMP "pipeline-tests-$Name.txt")
}
$talk = "[Console]::Out.WriteLine('child-started'); [Console]::Out.Flush(); [Console]::Error.WriteLine('child-err'); [Console]::Error.Flush()"
# Adversary r2 pass 1 A12: a timeout fixture arms its wait only once the stub has written both lines to the spools, so a slow
# stub start cannot be read as lost output.
# Adversary r2 A12: the 90 s budget is measured on a monotonic Stopwatch, so a wall-clock step cannot stretch it.
function Wait-StubTalked($Child) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($clock.ElapsedMilliseconds -lt 90000) {
        $seen = -join @(foreach ($stream in 'stdout', 'stderr') {
            $file = [System.IO.File]::Open("$($Child.OutputPath).$stream.txt", 'Open', 'Read', 'ReadWrite')
            try { [System.IO.StreamReader]::new($file).ReadToEnd() } finally { $file.Dispose() }
        })
        if ($seen -match 'child-started' -and $seen -match 'child-err') { return }
        Start-Sleep -Milliseconds 50
    }
    throw 'the stub never wrote its start lines'
}
"""


# r3 (adversary r2 A2): the seam for a stalled spool read. The runner decodes each spool with $Child.Encoding.GetString inside
# its reader runspace; this Encoding blocks there until the probe opens the gate (60 s at most), and counts the entries.
_GATED_ENCODING = r"""
if (-not ('BcGatedEncoding' -as [type])) {
  Add-Type -TypeDefinition @'
public class BcGatedEncoding : System.Text.UTF8Encoding {
    public static readonly System.Threading.ManualResetEventSlim Gate = new System.Threading.ManualResetEventSlim(false);
    public static int Entered;
    // Per instance: which decode (1 = stdout, 2 = stderr) waits on the gate (0 = none); the file whose text is captured at the
    // first decode (the suite log: what it held when the spool read began); a file truncated at the first decode (r3 pass 1
    // A1: another writer between the stdout and stderr reads); and a delay added to every decode.
    public int BlockAt = 1;
    public int Calls;
    public string Probe;
    public string LogAtEntry;
    public string TruncateTarget;
    public string TruncateResult;
    public int DelayMs;
    public readonly System.Threading.ManualResetEventSlim EnteredEvent = new System.Threading.ManualResetEventSlim(false);
    public readonly System.Threading.ManualResetEventSlim LeftEvent = new System.Threading.ManualResetEventSlim(false);
    private string Pass(byte[] bytes, int index, int count) {
        System.Threading.Interlocked.Increment(ref Entered);
        int call = System.Threading.Interlocked.Increment(ref Calls);
        if (call == 1) {
            if (Probe != null) {
                try { using (var s = new System.IO.FileStream(Probe, System.IO.FileMode.Open, System.IO.FileAccess.Read, System.IO.FileShare.ReadWrite | System.IO.FileShare.Delete)) using (var r = new System.IO.StreamReader(s)) LogAtEntry = r.ReadToEnd(); }
                catch (System.IO.FileNotFoundException) { LogAtEntry = ""; }
                catch (System.Exception e) { LogAtEntry = "unreadable: " + e.GetType().Name; }
            }
            if (TruncateTarget != null) {
                try { using (new System.IO.FileStream(TruncateTarget, System.IO.FileMode.Truncate, System.IO.FileAccess.Write, System.IO.FileShare.ReadWrite)) { } TruncateResult = "truncated"; }
                catch (System.Exception e) { TruncateResult = "denied: " + e.GetType().Name; }
            }
            EnteredEvent.Set();
        }
        if (call == BlockAt) { Gate.Wait(60000); }
        if (DelayMs > 0) { System.Threading.Thread.Sleep(DelayMs); }
        string text = base.GetString(bytes, index, count);
        if (call == 2) { LeftEvent.Set(); }
        return text;
    }
    public override string GetString(byte[] bytes) { return Pass(bytes, 0, bytes.Length); }
    public override string GetString(byte[] bytes, int index, int count) { return Pass(bytes, index, count); }
}
'@
}
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class BoundedRunnerBehaviourTests(unittest.TestCase):
    """The runner taken verbatim from tests.yml, against real pwsh stub children."""

    def test_a_child_that_exits_keeps_its_exit_code_and_both_streams(self) -> None:
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'exit3' "$talk; exit 3"
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output
  noteFile = (Test-Path -LiteralPath $child.OutputPath); spools = (-join @(foreach ($s in 'stdout', 'stderr') { Get-Content -LiteralPath "$($child.OutputPath).$s.txt" -Raw })) } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 3)
        self.assertFalse(out["timedOut"])
        self.assertTrue(out["drained"])
        self.assertIn("child-started", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertNotIn("BOUNDED-CHILD", out["output"])
        # r3 pass 1 A5: the per-child file holds the note only (written inside the bounded reader); a clean child has none, and
        # its output is the two spools (uploaded with the forensics).
        self.assertFalse(out["noteFile"])
        self.assertEqual(out["spools"], out["output"])

    def test_an_unreadable_spool_still_returns_the_typed_result_with_the_other_stream(self) -> None:
        # Adversary r2 pass 2 A1: a spool that cannot be read (gone, or a byte-range lock on Windows) threw before the note
        # and the result. The read failure is recorded and the other stream, the exit and the timeout verdict still return.
        # r3 (adversary r2 A1, blocker): an unreadable spool may hold the [FAIL] line an ordinary shard's exit 1 is judged by,
        # so the result is INCOMPLETE (Drained=false, which every caller refuses), never a complete exit 1 with a note.
        # r3 (adversary r2 A6): both cases wait for the pumps to finish (and check that they did) before touching the spool,
        # so the lock cannot catch a queued pump write instead of the read.
        out = run_ps(_CHILD + r"""
$results = @{}
foreach ($case in 'missing', 'locked') {
  if ($case -eq 'locked' -and -not $IsWindows) { continue }
  $child = Start-Stub "spool-$case" "$talk; exit 5"
  if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
  if (-not [System.Threading.Tasks.Task]::WaitAll($child.Pumps, 30000)) { throw 'the pumps did not finish' }
  $spool = "$($child.OutputPath).stderr.txt"
  if ((Get-Item -LiteralPath $spool).Length -lt 9) { throw 'the stderr spool is shorter than the lock' }
  $holder = $null
  if ($case -eq 'missing') { $child.Sinks[1].Dispose(); Remove-Item -LiteralPath $spool }
  else { $holder = [System.IO.File]::Open($spool, 'Open', 'Read', 'ReadWrite'); $holder.Lock(0, 9) }
  $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000
  if ($holder) { $holder.Unlock(0, 9); $holder.Dispose() }
  $results[$case] = [pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output }
}
[pscustomobject]$results | ConvertTo-Json -Compress -Depth 4
""")
        cases = ["missing"] + (["locked"] if os.name == "nt" else [])
        for case in cases:
            with self.subTest(case=case):
                self.assertEqual(out[case]["exit"], 5)
                self.assertFalse(out[case]["timedOut"])
                self.assertFalse(out[case]["drained"], "an unreadable spool must make the result incomplete")
                self.assertIn("child-started", out[case]["output"])
                self.assertRegex(out[case]["output"], r"stderr=unreadable\(.+\)")

    def test_a_stalled_spool_read_returns_bounded_and_the_note_is_written_first(self) -> None:
        # r3 (adversary r2 A2): the spool Open/Length/Read had no I/O deadline, so a read stalled after the 240 s wait and the
        # two grace waits could reach the job cap before 124 was returned. The read now runs in its own runspace behind a
        # bounded wait, and the BOUNDED-CHILD-TIMEOUT note reaches the per-child file, the job log and the suite log BEFORE
        # the read starts. The stall is a seam: an Encoding whose GetString blocks on a gate the probe opens only afterwards.
        # r3 pass 1 A4: the stall is on the SECOND decode (stderr), so the stdout text already read must still be returned.
        # r3 pass 1 A5: the suite log is captured by the seam at the first decode, i.e. while the read is under way, not after
        # the call returned (a note written after the wait would pass a check made at return).
        out = run_ps(_GATED_ENCODING + _CHILD + r"""
$child = Start-Stub 'stall' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
# r4 it1 (A6): the note goes to the child's own note file (the suite log is the caller's); the seam reads that file.
$enc = [BcGatedEncoding]::new(); $enc.BlockAt = 2; $enc.Probe = $child.OutputPath
$child.Encoding = $enc
$clock = [Diagnostics.Stopwatch]::StartNew()
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1500 -GraceMilliseconds 5000 -ReadMilliseconds 750
$ms = $clock.ElapsedMilliseconds
$entered = $enc.EnteredEvent.Wait(10000)
$calls = $enc.Calls
$held = @($child.Sinks | Where-Object { $_.CanWrite }).Count
[BcGatedEncoding]::Gate.Set()
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ms = $ms; entered = $entered; calls = $calls; held = $held
  log = $enc.LogAtEntry; file = (Get-Content -LiteralPath $child.OutputPath -Raw) } | ConvertTo-Json -Compress
""")
        self.assertTrue(out["entered"], "the read must have reached the first decode")
        self.assertEqual(out["calls"], 2, "the read must have stalled in the stderr decode")
        # r3 pass 2 A4: the reader is still running, so the spools stay held (no other writer may truncate them under it).
        self.assertEqual(out["held"], 2)
        self.assertEqual(out["exit"], 124)
        self.assertTrue(out["timedOut"])
        self.assertFalse(out["drained"], "a read that did not finish leaves the result incomplete")
        self.assertIn("spool=read-timeout(readMs=750)", out["output"])
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=stall waitMs=1500 kill=requested", out["output"])
        self.assertTrue(out["output"].startswith("child-started"), "the stdout text read before the stall is kept (A4)")
        self.assertNotIn("child-err", out["output"].split("BOUNDED-CHILD-TIMEOUT")[0])
        # Written before the read: the note file held the note when the first spool was decoded.
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=stall waitMs=1500", out["log"])
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=stall", out["file"])
        self.assertLess(out["ms"], 1500 + 2 * 5000 + 750 + 5000)

    # r3 pass 2 A2: FileShare is advisory on Linux, so the refusal this pins holds on Windows only (the hosted runner).
    @unittest.skipUnless(os.name == "nt", "FileShare is enforced between handles on Windows only")
    def test_a_spool_another_writer_would_truncate_is_kept_until_it_is_read(self) -> None:
        # r3 pass 1 A1 (blocker): the sinks were closed before the read, so another writer could truncate the stderr spool
        # between the stdout and stderr reads; the empty text read as complete and an exit-1 [FAIL] line was lost. The sinks
        # now share the spools for reading only and stay open until the read is over: the truncation is refused and the
        # [FAIL] line is returned (or, at worst, the result is incomplete; never complete without it).
        out = run_ps(_GATED_ENCODING + _CHILD + r"""
$child = Start-Stub 'trunc' "$talk; [Console]::Error.WriteLine('[FAIL] RawLevelsPipeline.P5_X - regression'); [Console]::Error.Flush(); exit 1"
if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
if (-not [System.Threading.Tasks.Task]::WaitAll($child.Pumps, 30000)) { throw 'the pumps did not finish' }
$enc = [BcGatedEncoding]::new(); $enc.BlockAt = 0; $enc.TruncateTarget = "$($child.OutputPath).stderr.txt"
$child.Encoding = $enc
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000
[pscustomobject]@{ exit = $r.ExitCode; drained = $r.Drained; output = $r.Output; truncate = $enc.TruncateResult } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 1)
        self.assertTrue(out["truncate"].startswith("denied"), out["truncate"])
        self.assertTrue(out["drained"])
        self.assertIn("[FAIL] RawLevelsPipeline.P5_X - regression", out["output"])

    def test_a_read_that_completes_after_its_deadline_is_incomplete(self) -> None:
        # r3 pass 1 A2: a read that finished after ReadMilliseconds was accepted whenever the waiting thread reached WaitOne
        # late (descheduled) and found the handle already signalled. The reader stamps its own completion; one after the
        # deadline is read-late, an incomplete result. Seam: the stderr decode takes 600 ms against a 200 ms deadline, and the
        # caller is held (a Pumps getter, read after the bounded wait) until that decode has left, i.e. the read completed late.
        out = run_ps(_GATED_ENCODING + _CHILD + r"""
$child = Start-Stub 'late' "$talk; exit 0"
if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
if (-not [System.Threading.Tasks.Task]::WaitAll($child.Pumps, 30000)) { throw 'the pumps did not finish' }
$enc = [BcGatedEncoding]::new(); $enc.BlockAt = 0; $enc.DelayMs = 300
$child.Encoding = $enc
$pumps = $child.Pumps
$child.PSObject.Properties.Remove('Pumps')
$child | Add-Member -NotePropertyName Reads -NotePropertyValue 0
$child | Add-Member -NotePropertyName PumpList -NotePropertyValue $pumps
$child | Add-Member -NotePropertyName Enc -NotePropertyValue $enc
# Pumps reads: the drain wait (1), its status check (2), the hand-off to the reader (3, r4 it1 A5), then the caller's own
# check after the bounded read wait (4): the caller is held there.
$child | Add-Member -MemberType ScriptProperty -Name Pumps -Value {
  $this.Reads++
  if ($this.Reads -eq 4) { [void]$this.Enc.LeftEvent.Wait(30000); [System.Threading.Thread]::Sleep(200) }
  , $this.PumpList
}
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000 -ReadMilliseconds 200
[pscustomobject]@{ exit = $r.ExitCode; drained = $r.Drained; output = $r.Output; reads = $child.Reads } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 0)
        self.assertGreaterEqual(out["reads"], 4)
        self.assertFalse(out["drained"], "a read completed after its deadline must not be complete")
        self.assertRegex(out["output"], r"spool=read-late\(doneMs=\d+ readMs=200\)")
        self.assertIn("child-started", out["output"])

    def test_each_child_s_budget_runs_from_its_launch(self) -> None:
        # r3 pass 1 A3: stress children all launch at once and are collected in order; each wait was a fresh 240 s, so a child
        # collected second could run 240 s past the first one's exit and still count as passed. The budget now runs from the
        # child's own launch (Clock). r4: the r3 shape (exits at 2.5 s and 4 s against a 3 s budget) left 0.5 s for a pwsh
        # start, which a loaded host overruns (red-r4-9cedd12f.txt: child 1 itself timed out). Real children now carry only the
        # coarse claim with wide margins: child 1 exits at once, child 2 never, both are judged in one call (r4 A4), and child
        # 2's verdict and kill come by its own launch plus the budget, not after child 1's collection. The exact boundaries are
        # swept on the fake clock (test_a_batch_is_judged_and_killed_at_each_child_s_own_deadline).
        out = run_ps(_CHILD + r"""
$first = Start-Stub 'first' "$talk; exit 0"
$second = Start-Stub 'second' "$talk; Start-Sleep -Seconds 120"
$r = @(Wait-BoundedPipelineChild -Child @($first, $second) -WaitMilliseconds 15000 -GraceMilliseconds 5000)
$secondAlive = -not $second.Process.HasExited
[pscustomobject]@{ first = $r[0].ExitCode; second = $r[1].ExitCode; secondTimedOut = $r[1].TimedOut; secondMs = $second.Clock.ElapsedMilliseconds; secondAlive = $secondAlive } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["first"], 0)
        self.assertTrue(out["secondTimedOut"], out)
        self.assertEqual(out["second"], 124)
        self.assertFalse(out["secondAlive"])
        # The budget (15 s) runs from the launch; the kill's grace wait (5 s), the drain grace (5 s) and the read (15 s) bound
        # the rest of the call.
        self.assertLess(out["secondMs"], 15000 + 5000 + 5000 + 15000)

    def test_an_exit_observed_after_the_deadline_is_a_timeout_whatever_the_sample_before_the_wait(self) -> None:
        # r4 it1 (adversary r4 pass 1 A1, blocker): the whole-millisecond sample taken BEFORE the wait decided the verdict, so an
        # exit 0.125 ms past the deadline, observed at 240000.25 ms (sampled as 240000), was in time; so was any exit observed
        # after a pause between the sample and the wait. The clock is read again AFTER the wait. Fake clock: ElapsedMilliseconds
        # is the truncated pre-wait sample, Elapsed the exact time, which a pause can move on before the wait. The fakes have no
        # ExitTime: an exit first seen after the deadline whose own time cannot be read is a timeout (r13; one whose time can be
        # read is judged by it, test_a_verdict_comes_from_the_exit_s_own_time).
        out = run_ps(r"""
$done = [System.Threading.Tasks.Task]::CompletedTask
$cases = @(
  @{ name = 'sub-ms-late'; pre = [long]240000; post = 240000.25; expect = $true },
  @{ name = 'paused-before-wait'; pre = [long]239990; post = 240020.0; expect = $true },
  @{ name = 'observed-at-deadline'; pre = [long]239990; post = 240000.0; expect = $false },
  @{ name = 'observed-early'; pre = [long]1000; post = 1000.5; expect = $false }
)
$results = @{}
foreach ($case in $cases) {
  $fake = [pscustomobject]@{ Waits = [System.Collections.Generic.List[object]]::new() }
  $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($Milliseconds) $this.Waits.Add($Milliseconds); if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw 'unbounded' }; $true }
  $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) }
  $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 0 }
  $path = Join-Path $env:BC_TMP ("a1-{0}.txt" -f $case.name)
  $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
  $clock = [pscustomobject]@{ ElapsedMilliseconds = $case.pre; Elapsed = [TimeSpan]::FromTicks([long]($case.post * 10000)) }
  $child = [pscustomobject]@{ Name = $case.name; Process = $fake; Clock = $clock; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; Pumps = [System.Threading.Tasks.Task[]]@($done, $done) }
  $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 240000 -GraceMilliseconds 5
  $results[$case.name] = [pscustomobject]@{ timedOut = $r.TimedOut; exit = $r.ExitCode; expect = $case.expect }
}
[pscustomobject]$results | ConvertTo-Json -Compress -Depth 4
""")
        for name in ("sub-ms-late", "paused-before-wait", "observed-at-deadline", "observed-early"):
            with self.subTest(case=name):
                self.assertEqual(out[name]["timedOut"], out[name]["expect"], out[name])
                self.assertEqual(out[name]["exit"], 124 if out[name]["expect"] else 0)

    def test_a_child_that_exited_after_its_budget_before_collection_timed_out(self) -> None:
        # r3 pass 2 A1 (blocker): a stress child collected after another one could exit after its own deadline but before its
        # turn; WaitForExit(0) then returned true and the late exit counted as passed. The exit time is checked against the
        # budget too. Child exits about 1.5 s after launch, the budget is 1 s, and it is collected only after it exited.
        # r6: `ran` no longer reads Process.StartTime/ExitTime. On Linux .NET reads StartTime from /proc/<pid>/stat, which is
        # gone once the exited child is reaped, so the old read gave $null and the subtraction threw (hosted ubuntu shard 5/7),
        # and both are wall-clock times (r6 pass A6: a pause or a clock step broke them). The stub prints the system-wide
        # monotonic Stopwatch timestamp just before it exits; the launch timestamp is the runner's own launch Clock start, read
        # in one step from the Stopwatch (r6 pass 2 A6: deriving it from ElapsedTicks and a second GetTimestamp read made a pause
        # between the two reads shift the launch later and fail a correct timeout). The Clock is started once (StartNew) and is
        # still running here, so its start timestamp is the launch instant; a .NET without that field fails loudly, never flakily.
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'lateexit' "$talk; Start-Sleep -Milliseconds 1500; [Console]::Out.WriteLine('stub-exit-ts=' + [Diagnostics.Stopwatch]::GetTimestamp()); [Console]::Out.Flush(); exit 0"
$startField = [Diagnostics.Stopwatch].GetField('_startTimeStamp', [Reflection.BindingFlags]'NonPublic,Instance')
if ($null -eq $startField -or -not $child.Clock.IsRunning) { throw 'the launch Clock start timestamp is not readable' }
$launchTs = [long]$startField.GetValue($child.Clock)
if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1000 -GraceMilliseconds 5000
if (($r.Output -join "`n") -notmatch 'stub-exit-ts=(\d+)') { throw "the stub did not report its exit timestamp: $($r.Output)" }
$ran = ([long]$Matches[1] - $launchTs) * 1000.0 / [Diagnostics.Stopwatch]::Frequency
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; output = $r.Output; ran = $ran } | ConvertTo-Json -Compress
""")
        self.assertGreater(out["ran"], 1000)
        self.assertTrue(out["timedOut"], out)
        self.assertEqual(out["exit"], 124)
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=lateexit waitMs=1000", out["output"])

    def test_a_child_collected_after_its_deadline_is_judged_by_its_own_exit_time(self) -> None:
        # r13 (sol r12 blocker 4): a real child, collected only after its budget has passed. The budget is set from the child's
        # own run (seen exited at `ran` ms), so no host speed changes the expected verdict: a budget just over `ran` is an exit
        # inside it, whenever the caller gets to it; a budget of half the run is an exit after it.
        out = run_ps(_CHILD + r"""
$results = @{}
foreach ($case in 'inside', 'after') {
  $child = Start-Stub "own-$case" "$talk; exit 0"
  if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
  $ran = $child.Clock.Elapsed.TotalMilliseconds
  $budget = $(if ($case -eq 'inside') { [int][Math]::Ceiling($ran) + 1 } else { [int]($ran / 2) })
  while ($child.Clock.ElapsedMilliseconds -le $budget + 50) { Start-Sleep -Milliseconds 10 }
  $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds $budget -GraceMilliseconds 5000
  $results[$case] = [pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ran = $ran; budget = $budget }
}
[pscustomobject]$results | ConvertTo-Json -Compress -Depth 4
""")
        self.assertEqual((out["inside"]["exit"], out["inside"]["timedOut"], out["inside"]["drained"]), (0, False, True), out)
        self.assertNotIn("BOUNDED-CHILD", out["inside"]["output"])
        self.assertEqual((out["after"]["exit"], out["after"]["timedOut"]), (124, True), out)

    def test_a_caller_paused_in_the_read_wait_keeps_a_read_that_finished_in_time(self) -> None:
        # r13 (sol r12 blocker 4, the reader waits): the caller samples what is left of the read deadline, is paused past it, and
        # only then waits. The verdict is the reader's own completion stamp, so the pause cannot turn an in-time read into an
        # incomplete one. This held before r13 too; it is pinned here because the wait has the same sample-then-wait shape.
        left = "$left = [int][Math]::Max(0, $ReadMilliseconds - $watch.ElapsedMilliseconds)\n"
        pause = (
            "$script:bcBox = $box; $held = [Diagnostics.Stopwatch]::StartNew(); "
            "while ($null -eq $box.Done -and $held.ElapsedMilliseconds -lt 30000) { Start-Sleep -Milliseconds 5 }; "
            "while ($watch.ElapsedMilliseconds -le $ReadMilliseconds + 50) { Start-Sleep -Milliseconds 5 }\n"
        )
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'readpause' "$talk; exit 0"
if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000 -ReadMilliseconds 1500
[pscustomobject]@{ drained = $r.Drained; output = $r.Output; done = $script:bcBox.Done } | ConvertTo-Json -Compress
""", {left: left + pause})
        self.assertEqual(out["drained"], out["done"] <= 1500, out)
        self.assertIn("child-started", out["output"])

    def test_a_note_that_cannot_be_written_makes_the_result_incomplete(self) -> None:
        # r3 pass 1 A5: Set-Content/Add-Content of the note failed silently under the job shell's Continue preference (a
        # FileShare.None holder on the suite log), and the read went ahead as if the note were recorded. The note is written
        # inside the bounded reader; a write that fails is note=unwritten(...), an incomplete result, and the job log still
        # has the note.
        out = run_ps(_CHILD + r"""
$holder = [System.IO.File]::Open((Join-Path $env:BC_TMP 'pipeline-tests-unlogged.txt'), 'Create', 'ReadWrite', 'None')
$child = Start-Stub 'unlogged' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 500 -GraceMilliseconds 5000 6>&1 | ForEach-Object { if ($_ -is [System.Management.Automation.InformationRecord]) { $script:hostLine = "$_" } else { $_ } }
$holder.Dispose()
[pscustomobject]@{ exit = $r.ExitCode; drained = $r.Drained; output = $r.Output; hostLine = $script:hostLine } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 124)
        self.assertFalse(out["drained"])
        self.assertRegex(out["output"], r"note=unwritten\(.+\)")
        self.assertIn("child-started", out["output"])
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=unlogged", out["hostLine"] or "")

    def test_spools_are_closed_when_the_pumps_end_after_the_caller_and_before_the_reader(self) -> None:
        # r4 it1 (adversary r4 pass 1 A5): a pump still pending when the caller sampled it (after its drain grace and its read
        # wait), then ended, and the reader finished after that: no one closed the spools, because the hand-off to the reader
        # was made only when the caller saw every pump closed. The reader now gets the pumps and closes the spools once they
        # have ended (waiting at most one grace after its read); it never closes them under a live pump.
        out = run_ps(_GATED_ENCODING + r"""
$fake = [pscustomobject]@{}
$fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($Milliseconds) if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw 'unbounded' }; $true }
$fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) }
$fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 0 }
$path = Join-Path $env:BC_TMP 'pipeline-tests-a5.txt'
$sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
$sinks[0].Write([byte[]][char[]]'early-out', 0, 9)
$pending = [System.Threading.Tasks.TaskCompletionSource[object]]::new()
$enc = [BcGatedEncoding]::new(); $enc.BlockAt = 2
$child = [pscustomobject]@{ Name = 'a5'; Process = $fake; OutputPath = $path; Sinks = $sinks; Encoding = $enc; Pumps = [System.Threading.Tasks.Task[]]@($pending.Task, [System.Threading.Tasks.Task]::CompletedTask) }
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1000 -GraceMilliseconds 3000 -ReadMilliseconds 200
$heldAtReturn = @($sinks | Where-Object { $_.CanWrite }).Count
[void]$pending.TrySetResult($null)
[BcGatedEncoding]::Gate.Set()
$left = $enc.LeftEvent.Wait(10000)
$clock = [Diagnostics.Stopwatch]::StartNew()
while (@($sinks | Where-Object { $_.CanWrite }).Count -ne 0 -and $clock.ElapsedMilliseconds -lt 10000) { Start-Sleep -Milliseconds 20 }
[pscustomobject]@{ drained = $r.Drained; output = $r.Output; heldAtReturn = $heldAtReturn; left = $left; heldAfter = @($sinks | Where-Object { $_.CanWrite }).Count } | ConvertTo-Json -Compress
""")
        self.assertTrue(out["left"])
        self.assertFalse(out["drained"])
        self.assertEqual(out["heldAtReturn"], 2, "a pump was live and the reader still ran: the spools stay held")
        self.assertEqual(out["heldAfter"], 0, "once the pumps ended and the reader finished, the spools are closed")

    def test_a_reader_that_finishes_after_the_caller_returned_closes_the_spools(self) -> None:
        # r4 (adversary r3 pass 3 A5): when the read outlived its deadline the caller returned with the spools held (r3 pass 2
        # A4: never closed under a live reader), and nothing closed them once the reader finished. The caller hands the sinks
        # to the reader, which closes them when it is done.
        out = run_ps(_GATED_ENCODING + _CHILD + r"""
$child = Start-Stub 'latereader' "$talk; exit 0"
if (-not $child.Process.WaitForExit(60000)) { throw 'the stub did not exit' }
if (-not [System.Threading.Tasks.Task]::WaitAll($child.Pumps, 30000)) { throw 'the pumps did not finish' }
$enc = [BcGatedEncoding]::new(); $enc.BlockAt = 2
$child.Encoding = $enc
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 60000 -GraceMilliseconds 5000 -ReadMilliseconds 300
$heldAtReturn = @($child.Sinks | Where-Object { $_.CanWrite }).Count
[BcGatedEncoding]::Gate.Set()
$left = $enc.LeftEvent.Wait(10000)
$clock = [Diagnostics.Stopwatch]::StartNew()
while (@($child.Sinks | Where-Object { $_.CanWrite }).Count -ne 0 -and $clock.ElapsedMilliseconds -lt 10000) { Start-Sleep -Milliseconds 20 }
[pscustomobject]@{ drained = $r.Drained; output = $r.Output; heldAtReturn = $heldAtReturn; left = $left; heldAfter = @($child.Sinks | Where-Object { $_.CanWrite }).Count } | ConvertTo-Json -Compress
""")
        self.assertTrue(out["left"], "the reader must have finished once the gate opened")
        self.assertFalse(out["drained"])
        self.assertIn("spool=read-timeout(readMs=300)", out["output"])
        self.assertEqual(out["heldAtReturn"], 2, "the spools stay held while the reader still runs")
        self.assertEqual(out["heldAfter"], 0, "the reader closes the spools once it is done")

    @unittest.skipUnless(os.name == "nt", "FileShare.None is enforced between handles on Windows only")
    def test_a_launch_that_throws_releases_the_spools_it_opened(self) -> None:
        # r3 (adversary r2 A4): the stdout spool was opened, then the stderr spool (held elsewhere) or Process.Start threw, and
        # the opened handle stayed open, unowned, until GC: the next launch or cleanup of that path met a sharing violation.
        out = run_ps(_CHILD + r"""
$results = @{}
$base = Join-Path $env:BC_TMP 'pipeline-tests-held'
$holder = [System.IO.File]::Open("$base.stderr.txt", 'Create', 'ReadWrite', 'None')
try { [void](Start-BoundedPipelineChild -Name 'held' -Arguments @('-NoProfile') -OutputPath $base); $results.held = 'started' } catch { $results.held = 'threw' }
$holder.Dispose()
try { $probe = [System.IO.File]::Open("$base.stdout.txt", 'Open', 'ReadWrite', 'None'); $probe.Dispose(); $results.heldStdout = 'released' } catch { $results.heldStdout = "held: $($_.Exception.GetBaseException().Message)" }
$env:BC_PWSH = Join-Path $env:BC_TMP 'no-such-child.exe'
$base = Join-Path $env:BC_TMP 'pipeline-tests-nostart'
try { [void](Start-BoundedPipelineChild -Name 'nostart' -Arguments @('-NoProfile') -OutputPath $base); $results.nostart = 'started' } catch { $results.nostart = 'threw' }
foreach ($stream in 'stdout', 'stderr') {
  try { $probe = [System.IO.File]::Open("$base.$stream.txt", 'Open', 'ReadWrite', 'None'); $probe.Dispose(); $results["nostart-$stream"] = 'released' } catch { $results["nostart-$stream"] = "held: $($_.Exception.GetBaseException().Message)" }
}
[pscustomobject]$results | ConvertTo-Json -Compress
""")
        self.assertEqual(out["held"], "threw")
        self.assertEqual(out["heldStdout"], "released")
        self.assertEqual(out["nostart"], "threw")
        self.assertEqual(out["nostart-stdout"], "released")
        self.assertEqual(out["nostart-stderr"], "released")

    def test_a_timed_out_child_is_killed_and_returns_124_with_its_output(self) -> None:
        out = run_ps(_CHILD + r"""
$child = Start-Stub 'hang' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
$clock = [Diagnostics.Stopwatch]::StartNew()
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1500 -GraceMilliseconds 10000
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ms = $clock.ElapsedMilliseconds
  alive = -not $child.Process.HasExited } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["exit"], 124)
        self.assertTrue(out["timedOut"])
        self.assertTrue(out["drained"])
        self.assertFalse(out["alive"])
        self.assertIn("child-started", out["output"])
        self.assertIn("kill=requested exitedAfterKill=True", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertLess(out["ms"], 1500 + 2 * 10000)

    def test_a_kill_that_throws_still_returns_124_bounded_with_the_output_read_so_far(self) -> None:
        # sol B2: WaitForExit(240000) is false, Kill(true) throws and the child stays alive. The failure is recorded, every
        # later wait is bounded, and the output the child wrote before the hang is returned.
        # r13 (sol r12 blocker 5): the 1500 ms budget ran from the stub's launch, so a stub that took longer than that to start
        # failed the test though the runner was right. The budget's clock now starts once the stub is ready and wrapped. The
        # second case spends the whole budget before the call (what a slow start did): the order of events is the same.
        for spent in (0, 1600):
            with self.subTest(spent=spent):
                self._a_kill_that_throws(spent)

    def _a_kill_that_throws(self, spent: int) -> None:
        out = run_ps(_CHILD + f"$spent = {spent}\n" + r"""
$child = Start-Stub 'stuck' "$talk; Start-Sleep -Seconds 120"
Wait-StubTalked $child
$real = $child.Process
# r3 pass 2 A6: Write-Host is recorded, and each process wait records how many host lines were out when it began.
$script:hostLines = [System.Collections.Generic.List[string]]::new()
function Write-Host { param([Parameter(ValueFromRemainingArguments = $true)]$Text) $script:hostLines.Add("$Text") }
$wrapper = [pscustomobject]@{ Real = $real; Waits = [System.Collections.Generic.List[object]]::new(); HostAtWait = [System.Collections.Generic.List[int]]::new() }
$wrapper | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
  param($Milliseconds)
  $this.Waits.Add($Milliseconds)
  $this.HostAtWait.Add($script:hostLines.Count)
  if ($null -eq $Milliseconds) { throw 'a wait with no bound' }
  $this.Real.WaitForExit([int]$Milliseconds)
}
$wrapper | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) throw [System.ComponentModel.Win32Exception]::new(5, 'Access is denied (stub)') }
$wrapper | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { $this.Real.ExitCode }
$child.Process = $wrapper
$child.Clock = [Diagnostics.Stopwatch]::StartNew()
while ($child.Clock.ElapsedMilliseconds -lt $spent) { Start-Sleep -Milliseconds 10 }
$clock = [Diagnostics.Stopwatch]::StartNew()
$r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1500 -GraceMilliseconds 1000
$ms = $clock.ElapsedMilliseconds
$alive = -not $real.HasExited
$real.Kill($true); [void]$real.WaitForExit(10000)
[pscustomobject]@{ exit = $r.ExitCode; timedOut = $r.TimedOut; drained = $r.Drained; output = $r.Output; ms = $ms; alive = $alive
  waits = @($wrapper.Waits); file = (Get-Content -LiteralPath "$($child.OutputPath).stdout.txt" -Raw); note = (Get-Content -LiteralPath $child.OutputPath -Raw)
  hostAtWait = @($wrapper.HostAtWait); hostLines = @($script:hostLines) } | ConvertTo-Json -Compress
""")
        # r3 pass 2 A6: the job log has the timeout and the kill failure BEFORE the post-kill grace wait begins.
        self.assertEqual(out["hostAtWait"], [0, 1])
        self.assertIn("BOUNDED-CHILD-TIMEOUT name=stuck waitMs=1500 kill=failed(Win32Exception", out["hostLines"][0])
        self.assertTrue(out["alive"], "the stub kill must leave the child running")
        self.assertEqual(out["exit"], 124)
        self.assertTrue(out["timedOut"])
        self.assertFalse(out["drained"])
        # r3 pass 1 A3: the first wait is what is left of the 1500 ms budget since the launch; the post-kill wait is the grace.
        self.assertEqual(len(out["waits"]), 2)
        self.assertGreaterEqual(out["waits"][0], 0)
        self.assertLessEqual(out["waits"][0], max(0, 1500 - spent))
        self.assertEqual(out["waits"][1], 1000)
        self.assertIn("kill=failed(Win32Exception", out["note"])
        self.assertIn("child-started", out["output"])
        self.assertIn("child-err", out["output"])
        self.assertIn("kill=failed(Win32Exception: Access is denied (stub))", out["output"])
        self.assertIn("BOUNDED-CHILD-UNDRAINED name=stuck graceMs=1000", out["output"])
        self.assertIn("child-started", out["file"])
        self.assertLess(out["ms"], 1500 + 2 * 1000 + 5000)


# Fake clock: the process wait advances a fake `now`; the pumps are tasks that are either complete or never complete.
_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$never = [long]::MaxValue
foreach ($wait in 0, 1, 25, 1000, 240000, 900000) {
  foreach ($grace in 0, 1, 5, 25) {
    $exits = @(0, ([Math]::Max(0, $wait - 1)), ($wait), ($wait + 1), ($wait + $grace), ($wait + $grace + 1), ($never))
    foreach ($exitAt in $exits) {
      foreach ($killMode in 'ok', 'ok-late', 'throws') {
        foreach ($drainMode in 'closes', 'never', 'closes-after-deadline', 'faulted') {
          $drains = $drainMode -eq 'closes'
          $points++
          $fake = [pscustomobject]@{ Now = [long]0; ExitAt = [long]$exitAt; Waits = [System.Collections.Generic.List[object]]::new(); Kills = 0; Mode = $killMode; Grace = $grace }
          $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
            param($Milliseconds)
            $this.Waits.Add($Milliseconds)
            if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw "unbounded wait ($Milliseconds)" }
            if ($this.ExitAt -le $this.Now + $Milliseconds) { $this.Now = [Math]::Max($this.Now, $this.ExitAt); return $true }
            $this.Now += $Milliseconds; return $false
          }
          $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value {
            param($Tree)
            $this.Kills++
            switch ($this.Mode) {
              'ok' { $this.ExitAt = [Math]::Min($this.ExitAt, $this.Now) }
              'ok-late' { $this.ExitAt = [Math]::Min($this.ExitAt, $this.Now + $this.Grace + 1) }
              'throws' { throw [System.InvalidOperationException]::new('kill refused (fake)') }
            }
          }
          $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 7 }
          $path = Join-Path $tmp ("sweep-{0}.txt" -f $points)
          $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
          $sinks[0].Write([byte[]][char[]]'early-out', 0, 9); $sinks[1].Write([byte[]][char[]]'early-err', 0, 9)
          $pending = [System.Threading.Tasks.TaskCompletionSource[object]]::new()
          $done = [System.Threading.Tasks.Task]::CompletedTask
          $pumps = switch ($drainMode) {
            'closes' { [System.Threading.Tasks.Task[]]@($done, $done) }
            'faulted' { [System.Threading.Tasks.Task[]]@([System.Threading.Tasks.Task]::FromException([System.IO.IOException]::new('spool write failed (fake)')), $done) }
            default { [System.Threading.Tasks.Task[]]@($pending.Task, $done) }
          }
          # closes-after-deadline (adversary r2 pass 1 A3): the pending pump completes on the SECOND read of Pumps, i.e. after the
          # bounded WaitAll has returned false and before any later status sample; the verdict must stay "not drained".
          $child = [pscustomobject]@{ Name = "p$points"; Process = $fake; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; PumpList = $pumps; Reads = 0; Pending = $pending; Mode = $drainMode }
          $child | Add-Member -MemberType ScriptProperty -Name Pumps -Value {
            $this.Reads++
            if ($this.Mode -eq 'closes-after-deadline' -and $this.Reads -ge 2) { [void]$this.Pending.TrySetResult($null) }
            , $this.PumpList
          }
          # r4 it1 (A6): the runner writes the note to the child's own file only; the suite log is the caller's.
          $log = $path
          $clock = [Diagnostics.Stopwatch]::StartNew()
          $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds $wait -GraceMilliseconds $grace
          $realMs = $clock.ElapsedMilliseconds
          $id = "wait=$wait grace=$grace exitAt=$exitAt kill=$killMode drain=$drainMode"
          # r3 (adversary r2 A4): once every pump is terminal (closed or faulted) the runner owns and closes both spools.
          if ($drainMode -in 'closes', 'faulted' -and @($sinks | Where-Object { $_.CanWrite }).Count -ne 0) { $violations.Add("$id spool left open after every pump ended") }
          if (-not $drains) { foreach ($sink in $sinks) { $sink.Dispose() } }
          # r3 (adversary r2 A2): a timeout or undrained note is in the child's note file (written before the spool read).
          $logText = if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log -Raw } else { '' }
          if (($expectTimedOut = $exitAt -gt $wait) -or -not $drains) { if ($logText -notmatch "name=p$points ") { $violations.Add("$id note missing from the note file") } }
          elseif ($logText) { $violations.Add("$id note file on a clean exit") }
          if ($drainMode -eq 'faulted' -and $r.Output -notmatch 'pump=failed\(spool write failed \(fake\)\)') { $violations.Add("$id pump failure not recorded") }
          $expectTimedOut = $exitAt -gt $wait
          if ($r.TimedOut -ne $expectTimedOut) { $violations.Add("$id timedOut=$($r.TimedOut)") }
          $expectExit = if ($expectTimedOut) { 124 } else { 7 }
          if ($r.ExitCode -ne $expectExit) { $violations.Add("$id exit=$($r.ExitCode)") }
          if ($r.Drained -ne $drains) { $violations.Add("$id drained=$($r.Drained)") }
          if ($fake.Now -gt $wait + $grace) { $violations.Add("$id fakeElapsed=$($fake.Now) bound=$($wait + $grace)") }
          if ($fake.Waits.Count -gt 2 -or @($fake.Waits | Where-Object { $null -eq $_ }).Count -ne 0) { $violations.Add("$id waits=$($fake.Waits -join ',')") }
          if ($expectTimedOut -and @($fake.Waits).Count -ne 2) { $violations.Add("$id no bounded post-kill wait") }
          if ($fake.Kills -ne [int]$expectTimedOut) { $violations.Add("$id kills=$($fake.Kills)") }
          if ($realMs -gt $grace + 2000) { $violations.Add("$id realMs=$realMs") }
          if (-not $r.Output.StartsWith('early-outearly-err')) { $violations.Add("$id output=$($r.Output)") }
          if ($expectTimedOut -and $killMode -eq 'throws' -and $r.Output -notmatch 'kill=failed\(InvalidOperationException: kill refused \(fake\)\)') { $violations.Add("$id kill failure not recorded") }
          if ($expectTimedOut -and $killMode -ne 'throws' -and $r.Output -notmatch 'kill=requested') { $violations.Add("$id kill=requested missing") }
          if ($r.Output -match 'kill=ok') { $violations.Add("$id a kill reported as ok before the exit is confirmed") }
          if ($expectTimedOut -and $killMode -eq 'ok' -and $r.Output -notmatch 'exitedAfterKill=True') { $violations.Add("$id kill ok but not exited") }
          if ($expectTimedOut -and $killMode -eq 'ok-late' -and $exitAt -gt $wait + $grace -and $r.Output -notmatch 'exitedAfterKill=False') { $violations.Add("$id late exit read as exited") }
          if (-not $drains -and $r.Output -notmatch "BOUNDED-CHILD-UNDRAINED name=p$points graceMs=$grace") { $violations.Add("$id undrained not reported") }
          if (-not $expectTimedOut -and $drains -and $r.Output -match 'BOUNDED-CHILD') { $violations.Add("$id note on a clean exit") }
        }
      }
    }
  }
}
# Adversary r2 pass 1 A7: an infinite (-1) or out-of-range budget is refused at binding, never waited on.
$refused = 0
foreach ($bad in @{ WaitMilliseconds = -1 }, @{ GraceMilliseconds = -1 }, @{ WaitMilliseconds = 3600001 }, @{ GraceMilliseconds = [int]::MaxValue }) {
  try { [void](Wait-BoundedPipelineChild -Child $null @bad); $violations.Add("budget $($bad.Keys) = $($bad.Values) accepted") }
  catch [System.Management.Automation.ParameterBindingException] { $refused++ }
}
[pscustomobject]@{ points = $points; refused = $refused; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


# r3 (adversary r2 A2): the spool read deadline swept across its bound. The process and pumps are fakes that finish at once
# (or time out at once), so the only real wait is the bounded read; the stalled read is the BcGatedEncoding seam.
_READ_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$completedOpen = 0
$done = [System.Threading.Tasks.Task]::CompletedTask
foreach ($read in 0, 1, 5, 25, 100, 5000) {
  foreach ($gate in 'open', 'stalled') {
    foreach ($exitAt in [long]0, [long]::MaxValue) {
      $points++
      if ($gate -eq 'open') { [BcGatedEncoding]::Gate.Set() } else { [BcGatedEncoding]::Gate.Reset() }
      $enc = [BcGatedEncoding]::new()
      $fake = [pscustomobject]@{ ExitAt = $exitAt }
      $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($Milliseconds) if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw 'unbounded' }; $this.ExitAt -le $Milliseconds }
      $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) $this.ExitAt = 0 }
      $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 1 }
      $path = Join-Path $tmp ("read-{0}.txt" -f $points)
      $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
      $sinks[0].Write([byte[]][char[]]'early-out', 0, 9); $sinks[1].Write([byte[]][char[]]'[FAIL] x', 0, 8)
      # r4 it1 (A6): the probe reads the child's own note file, the only file the runner writes.
      $enc.Probe = $path
      $child = [pscustomobject]@{ Name = "r$points"; Process = $fake; OutputPath = $path; Sinks = $sinks; Encoding = $enc; Pumps = [System.Threading.Tasks.Task[]]@($done, $done) }
      $clock = [Diagnostics.Stopwatch]::StartNew()
      $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 10 -GraceMilliseconds 5 -ReadMilliseconds $read
      $realMs = $clock.ElapsedMilliseconds
      # r3 pass 1 A5: what the suite log held when the first spool was decoded (the seam captures it there, before the gate).
      if (-not $enc.EnteredEvent.Wait(10000)) { $violations.Add("read=$read gate=$gate exitAt=$exitAt the read never reached a decode") }
      $logText = [string]$enc.LogAtEntry
      [BcGatedEncoding]::Gate.Set()
      $id = "read=$read gate=$gate exitAt=$exitAt"
      $late = $r.Output -match ("spool=read-(timeout\(readMs={0}\)|late\(doneMs=\d+ readMs={0}\))" -f $read)
      if ($realMs -gt $read + 2000) { $violations.Add("$id realMs=$realMs") }
      if ($late -and $r.Drained) { $violations.Add("$id a read that did not finish was reported complete") }
      if ($gate -eq 'stalled' -and -not $late) { $violations.Add("$id a stalled read was reported finished") }
      if (-not $late) {
        if ($gate -eq 'open') { $completedOpen++ }
        if (-not $r.Output.StartsWith('early-out[FAIL] x')) { $violations.Add("$id output=$($r.Output)") }
        if ($r.Drained -ne $true) { $violations.Add("$id a finished read with closed pumps was not complete") }
      }
      if ($gate -eq 'open' -and $read -ge 5000 -and $late) { $violations.Add("$id an open read missed a 5 s deadline") }
      if ($exitAt -gt 0) {
        if ($r.ExitCode -ne 124 -or -not $r.TimedOut) { $violations.Add("$id exit=$($r.ExitCode) timedOut=$($r.TimedOut)") }
        if ($logText -notmatch "BOUNDED-CHILD-TIMEOUT name=r$points ") { $violations.Add("$id the timeout note was not in the note file before the read") }
      } elseif ($logText) { $violations.Add("$id note file on a clean exit") }
    }
  }
}
# r3 pass 1 A3: the child's budget runs from its launch (Clock). The time already gone since the launch (0, the budget - 1, at,
# + 1) against the exit time measured from the wait's start (0, what is left - 1, at, + 1, never).
$clockPoints = 0
foreach ($wait in 0, 1, 1000, 240000) {
  foreach ($pre in 0, ([Math]::Max(0, $wait - 1)), $wait, ($wait + 1)) {
    $left = [Math]::Max(0, $wait - $pre)
    foreach ($step in -60000, 60000) {
    foreach ($exitAt in [long]0, [long][Math]::Max(0, $left - 1), [long]$left, [long]($left + 1), [long]::MaxValue) {
      $clockPoints++
      # r4 (adversary r3 pass 3 A1, blocker): the wall clock stepped 60 s back (or forward) during the run, so ExitTime - StartTime
      # reads 60 s short of (or past) the monotonic run time (pre + exitAt). Only the monotonic clock may decide the verdict.
      $ran = [Math]::Max(0, [Math]::Min([long]3600000, $exitAt) + $pre + $step)
      $fake = [pscustomobject]@{ ExitAt = $exitAt; Waits = [System.Collections.Generic.List[object]]::new(); StartTime = [datetime]::new(2026, 1, 1); ExitTime = [datetime]::new(2026, 1, 1).AddMilliseconds($ran) }
      $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($Milliseconds) $this.Waits.Add($Milliseconds); if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw 'unbounded' }; $this.ExitAt -le $Milliseconds }
      $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) $this.ExitAt = 0 }
      $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 0 }
      $path = Join-Path $tmp ("clock-{0}.txt" -f $clockPoints)
      $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
      $child = [pscustomobject]@{ Name = "c$clockPoints"; Process = $fake; Clock = [pscustomobject]@{ ElapsedMilliseconds = [long]$pre; Elapsed = [TimeSpan]::FromMilliseconds($pre) }; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; Pumps = [System.Threading.Tasks.Task[]]@($done, $done) }
      $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds $wait -GraceMilliseconds 5
      $id = "clock wait=$wait pre=$pre step=$step exitAt=$exitAt"
      # r4 (A1): a child first collected after its budget (pre > wait) exited, if at all, at pre + exitAt > wait: a timeout,
      # whatever WaitForExit(0) or the wall clock say. r13: its exit wait is 0 ms (it only asks whether the child has exited);
      # this child has no launch wall time, so no exit time is read for it and the exit seen late stays a timeout.
      if ($fake.Waits[0] -ne $left) { $violations.Add("$id first wait=$($fake.Waits[0]) expected=$left") }
      if ($pre -gt $wait -and $fake.Waits.Count -ne 2) { $violations.Add("$id waits=$($fake.Waits -join ',') expected 0 and the grace") }
      if ($r.TimedOut -ne ($pre -gt $wait -or $exitAt -gt $left)) { $violations.Add("$id timedOut=$($r.TimedOut)") }
    }
    }
  }
}
$refused = 0
foreach ($bad in @{ ReadMilliseconds = -1 }, @{ ReadMilliseconds = 3600001 }) {
  try { [void](Wait-BoundedPipelineChild -Child $null @bad); $violations.Add("budget $($bad.Keys) = $($bad.Values) accepted") }
  catch [System.Management.Automation.ParameterBindingException] { $refused++ }
}
[pscustomobject]@{ points = $points; clockPoints = $clockPoints; refused = $refused; completedOpen = $completedOpen; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


# r4 (adversary r3 pass 3 A4 and A1): a stress batch is collected in ONE call. Every child's verdict comes from a wait that starts
# by its own deadline, and every overdue child is killed before any child's post-kill grace, drain or read wait. One fake clock
# is shared by the whole batch (each child's Clock reads it from that child's launch); only the process waits move it.
_BATCH_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$done = [System.Threading.Tasks.Task]::CompletedTask
$never = [long]::MaxValue
foreach ($wait in 0, 1000, 240000) {
 foreach ($grace in 0, 25) {
  foreach ($count in 1, 2, 3) {
   foreach ($gap in 0, 10) {
    foreach ($shape in 'all-late', 'first-late', 'last-late', 'all-in', 'edge') {
     # r4 it1 (adversary r4 pass 1 A4): 'slow' is a kill that takes 100 ms (a delayed process-tree enumeration); no other
     # child's exit wait may begin after it, or that child is observed past its own deadline.
     foreach ($killMode in 'ok', 'throws', 'slow') {
      $points++
      $shared = [pscustomobject]@{ Now = [long](($count - 1) * $gap) }
      $kids = @(for ($i = 0; $i -lt $count; $i++) {
        $launch = [long]($i * $gap)
        $deadline = $launch + $wait
        $exitAt = switch ($shape) {
          'all-late' { $never }
          'first-late' { if ($i -eq 0) { $never } else { $deadline } }
          'last-late' { if ($i -eq $count - 1) { $deadline + 1 } else { [Math]::Max($launch, $deadline - 1) } }
          'all-in' { $launch }
          'edge' { $deadline + ($i % 2) }
        }
        $fake = [pscustomobject]@{ Shared = $shared; ExitAt = [long]$exitAt; Mode = $killMode; KilledAt = $null; Waits = 0; ExitWaitAt = $null }
        $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
          param($Milliseconds)
          $this.Waits++
          if ($null -eq $this.KilledAt -and $null -eq $this.ExitWaitAt) { $this.ExitWaitAt = $this.Shared.Now }
          if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw "unbounded wait ($Milliseconds)" }
          if ($this.ExitAt -le $this.Shared.Now + $Milliseconds) { $this.Shared.Now = [Math]::Max($this.Shared.Now, $this.ExitAt); return $true }
          $this.Shared.Now += $Milliseconds; return $false
        }
        $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value {
          param($Tree)
          $this.KilledAt = $this.Shared.Now
          if ($this.Mode -eq 'throws') { throw [System.InvalidOperationException]::new('kill refused (fake)') }
          if ($this.Mode -eq 'slow') { $this.Shared.Now += 100 }
          $this.ExitAt = [Math]::Min($this.ExitAt, $this.Shared.Now)
        }
        $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 7 }
        $clock = [pscustomobject]@{ Shared = $shared; Launch = $launch }
        $clock | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]($this.Shared.Now - $this.Launch) }
        $clock | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromMilliseconds($this.Shared.Now - $this.Launch) }
        $path = Join-Path $tmp ("batch-{0}-{1}.txt" -f $points, $i)
        $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
        $sinks[0].Write([byte[]][char[]]"out-$i", 0, 5)
        [pscustomobject]@{ Name = "b$points-$i"; Process = $fake; Clock = $clock; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; Pumps = [System.Threading.Tasks.Task[]]@($done, $done); Deadline = $deadline; Late = ($exitAt -gt $deadline) }
      })
      $lastDeadline = ($kids | Measure-Object -Property Deadline -Maximum).Maximum
      # A child whose deadline passed before the collection began (a budget shorter than the launch spread) and whose exit time
      # cannot be read (these fakes have none) cannot be shown to have exited in time: a timeout. Every other child's exit
      # wait must start by its own deadline.
      $batchStart = $shared.Now
      foreach ($kid in $kids) { if ($kid.Deadline -lt $batchStart) { $kid.Late = $true } }
      $clockStart = [Diagnostics.Stopwatch]::StartNew()
      $results = @(Wait-BoundedPipelineChild -Child $kids -WaitMilliseconds $wait -GraceMilliseconds $grace)
      $realMs = $clockStart.ElapsedMilliseconds
      $id = "wait=$wait grace=$grace count=$count gap=$gap shape=$shape kill=$killMode"
      if ($results.Count -ne $count) { $violations.Add("$id results=$($results.Count)"); continue }
      for ($i = 0; $i -lt $count; $i++) {
        $kid = $kids[$i]; $r = $results[$i]
        if ($r.Name -ne $kid.Name) { $violations.Add("$id result $i is for $($r.Name)") }
        if ($r.TimedOut -ne $kid.Late) { $violations.Add("$id child $i timedOut=$($r.TimedOut) expected=$($kid.Late)") }
        if ($r.ExitCode -ne $(if ($kid.Late) { 124 } else { 7 })) { $violations.Add("$id child $i exit=$($r.ExitCode)") }
        if (-not $r.Output.StartsWith("out-$i")) { $violations.Add("$id child $i output=$($r.Output)") }
        if ($kid.Late -and $null -eq $kid.Process.KilledAt) { $violations.Add("$id child $i overdue and never killed") }
        if (-not $kid.Late -and $null -ne $kid.Process.KilledAt) { $violations.Add("$id child $i killed though it exited in time") }
        # The kill lands by the batch's last deadline (plus the earlier kills, 100 ms each when slow): never after another
        # child's grace wait (A4).
        $killBound = $lastDeadline + $(if ($killMode -eq 'slow') { 100 * ($count - 1) } else { 0 })
        if ($null -ne $kid.Process.KilledAt -and $kid.Process.KilledAt -gt $killBound) { $violations.Add("$id child $i killed at $($kid.Process.KilledAt) after $killBound") }
        if ($kid.Process.Waits -gt 2) { $violations.Add("$id child $i waits=$($kid.Process.Waits)") }
        if ($kid.Deadline -ge $batchStart -and ($null -eq $kid.Process.ExitWaitAt -or $kid.Process.ExitWaitAt -gt $kid.Deadline)) { $violations.Add("$id child $i exit wait began at $($kid.Process.ExitWaitAt) after its deadline $($kid.Deadline)") }
      }
      $fakeBound = $lastDeadline + $count * ($grace + $(if ($killMode -eq 'slow') { 100 } else { 0 }))
      if ($shared.Now -gt $fakeBound) { $violations.Add("$id fakeElapsed=$($shared.Now) bound=$fakeBound") }
      if ($realMs -gt $count * $grace + 3000) { $violations.Add("$id realMs=$realMs") }
     }
    }
   }
  }
 }
}
[pscustomobject]@{ points = $points; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


# r5 (adversary r4 pass 2 A4, blocker): WaitAll returned true, but the thread that called it was paused, and a pump completed
# after the drain grace. The drain counts only when the launch Clock, read AFTER WaitAll, is still within the grace of the clock
# read just before it. The seam: the first read of Pumps (the WaitAll argument) moves the shared fake clock by `pause` and
# completes the pending stderr pump at that moment, so WaitAll itself returns true at once.
_DRAIN_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$done = [System.Threading.Tasks.Task]::CompletedTask
foreach ($grace in 0, 1, 25, 15000) {
  foreach ($pause in 0, ([Math]::Max(0, $grace - 1)), $grace, ($grace + 1), ($grace + 1000)) {
    foreach ($exit in 'in-time', 'timed-out') {
      $points++
      $shared = [pscustomobject]@{ Now = [long]0 }
      $fake = [pscustomobject]@{ Shared = $shared; ExitAt = $(if ($exit -eq 'in-time') { [long]0 } else { [long]::MaxValue }) }
      $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
        param($Milliseconds)
        if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw "unbounded wait ($Milliseconds)" }
        if ($this.ExitAt -le $this.Shared.Now + $Milliseconds) { $this.Shared.Now = [Math]::Max($this.Shared.Now, $this.ExitAt); return $true }
        $this.Shared.Now += $Milliseconds; return $false
      }
      $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) $this.ExitAt = $this.Shared.Now }
      $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 0 }
      $clock = [pscustomobject]@{ Shared = $shared }
      $clock | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]$this.Shared.Now }
      $clock | Add-Member -MemberType ScriptProperty -Name Elapsed -Value { [TimeSpan]::FromMilliseconds($this.Shared.Now) }
      $path = Join-Path $tmp ("drain-{0}.txt" -f $points)
      $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
      $sinks[0].Write([byte[]][char[]]'early-out', 0, 9)
      $pending = [System.Threading.Tasks.TaskCompletionSource[object]]::new()
      $child = [pscustomobject]@{ Name = "d$points"; Process = $fake; Clock = $clock; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; PumpList = [System.Threading.Tasks.Task[]]@($done, $pending.Task); Pending = $pending; Reads = 0; Shared = $shared; Pause = [long]$pause }
      $child | Add-Member -MemberType ScriptProperty -Name Pumps -Value {
        $this.Reads++
        if ($this.Reads -eq 1) { $this.Shared.Now += $this.Pause; [void]$this.Pending.TrySetResult($null) }
        , $this.PumpList
      }
      $threw = $null
      $r = $null
      try { $r = Wait-BoundedPipelineChild -Child $child -WaitMilliseconds 1000 -GraceMilliseconds $grace } catch { $threw = $_.Exception.Message }
      [void]$pending.TrySetResult($null)
      foreach ($sink in $sinks) { $sink.Dispose() }
      $id = "grace=$grace pause=$pause exit=$exit"
      if ($null -ne $threw) { $violations.Add("$id threw: $threw"); continue }
      $expectDrained = $pause -le $grace
      if ($r.Drained -ne $expectDrained) { $violations.Add("$id drained=$($r.Drained) expected=$expectDrained") }
      if (-not $expectDrained -and $r.Output -notmatch "BOUNDED-CHILD-UNDRAINED name=d$points graceMs=$grace") { $violations.Add("$id a late drain was not reported") }
      if ($r.TimedOut -ne ($exit -eq 'timed-out')) { $violations.Add("$id timedOut=$($r.TimedOut)") }
      if ($r.ExitCode -ne $(if ($exit -eq 'timed-out') { 124 } else { 0 })) { $violations.Add("$id exit=$($r.ExitCode)") }
      if (-not $r.Output.StartsWith('early-out')) { $violations.Add("$id output=$($r.Output)") }
    }
  }
}
[pscustomobject]@{ points = $points; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


# r5 (adversary r4 pass 2 A6, major): a native process wait can throw (DuplicateHandle fails with Windows error 8). A throw in a
# child's exit wait ended the whole call before the kill pass, and a throw in the post-kill wait ended it before the 124 result:
# no child of the batch got a recorded outcome. A wait that throws is a wait that did not see the exit in time.
_THROWING_WAIT_SWEEP = r"""
$tmp = $env:BC_TMP
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0
$done = [System.Threading.Tasks.Task]::CompletedTask
foreach ($throwAt in 'exit-wait', 'post-kill-wait', 'every-wait') {
  foreach ($thrower in 0, 1) {
    foreach ($other in 'in-time', 'hangs') {
      $points++
      $kids = @(for ($i = 0; $i -lt 2; $i++) {
        $hangs = $(if ($i -eq $thrower) { $throwAt -ne 'exit-wait' } else { $other -eq 'hangs' })
        $fake = [pscustomobject]@{ ExitAt = $(if ($hangs) { [long]::MaxValue } else { [long]0 }); Now = [long]0; Calls = 0; Throws = $(if ($i -eq $thrower) { $throwAt } else { '' }); Killed = $false }
        $fake | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
          param($Milliseconds)
          $this.Calls++
          if ($null -eq $Milliseconds -or $Milliseconds -lt 0) { throw "unbounded wait ($Milliseconds)" }
          if ($this.Throws -eq 'every-wait' -or ($this.Throws -eq 'exit-wait' -and $this.Calls -eq 1) -or ($this.Throws -eq 'post-kill-wait' -and $this.Calls -eq 2)) { throw [System.ComponentModel.Win32Exception]::new(8) }
          if ($this.ExitAt -le $this.Now + $Milliseconds) { return $true }
          $this.Now += $Milliseconds; return $false
        }
        $fake | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($Tree) $this.Killed = $true; $this.ExitAt = 0 }
        $fake | Add-Member -MemberType ScriptProperty -Name ExitCode -Value { 0 }
        $path = Join-Path $tmp ("throw-{0}-{1}.txt" -f $points, $i)
        $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
        $sinks[0].Write([byte[]][char[]]"out-$i", 0, 5)
        [pscustomobject]@{ Name = "t$points-$i"; Process = $fake; Clock = [pscustomobject]@{ ElapsedMilliseconds = [long]0 }; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; Pumps = [System.Threading.Tasks.Task[]]@($done, $done) }
      })
      $id = "throwAt=$throwAt thrower=$thrower other=$other"
      $threw = $null
      $results = @()
      try { $results = @(Wait-BoundedPipelineChild -Child $kids -WaitMilliseconds 1000 -GraceMilliseconds 25) } catch { $threw = $_.Exception.Message }
      if ($null -ne $threw) { $violations.Add("$id the call threw: $threw"); continue }
      if ($results.Count -ne 2) { $violations.Add("$id results=$($results.Count)"); continue }
      for ($i = 0; $i -lt 2; $i++) {
        $r = $results[$i]; $kid = $kids[$i]
        # The thrower is overdue in every mode: its exit wait threw (no exit was seen in time), or it hung until its budget.
        $late = $(if ($i -eq $thrower) { $true } else { $other -eq 'hangs' })
        if ($r.Name -ne $kid.Name) { $violations.Add("$id result $i is for $($r.Name)") }
        if ($r.TimedOut -ne $late) { $violations.Add("$id child $i timedOut=$($r.TimedOut) expected=$late") }
        if ($r.ExitCode -ne $(if ($late) { 124 } else { 0 })) { $violations.Add("$id child $i exit=$($r.ExitCode)") }
        if ($late -and -not $kid.Process.Killed) { $violations.Add("$id child $i overdue and never killed") }
        if ($late -and $r.Output -notmatch "BOUNDED-CHILD-TIMEOUT name=$($kid.Name) ") { $violations.Add("$id child $i timeout not recorded") }
        if (-not $r.Output.StartsWith("out-$i")) { $violations.Add("$id child $i output=$($r.Output)") }
      }
    }
  }
}
[pscustomobject]@{ points = $points; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


# r13 (sol r12 blocker 4): one fake is the Process and the Clock of a child. The verdict must follow the child's own exit time
# whatever the waiter does: `Start` is when the collection begins, `PauseBefore` is a pause between the clock sample and the wait,
# `PauseAfter` one between the wait's return and the next clock read. The wall clock may step at StepAt (fake ms). UtcNow is read
# off the same fake (the seam below), so the wall clock moves with the fake clock.
_EXIT_TIME_FAKE = r"""
Add-Type -TypeDefinition @'
public class BcKid {
    static readonly System.DateTime Base = new System.DateTime(2026, 1, 1, 0, 0, 0, System.DateTimeKind.Utc);
    public double Now, ExitAt, PauseBefore, PauseAfter, StepMs, StepAt = 1e12; public int Kills, Waits; bool killed;
    public System.DateTime Wall(double at) { return Base.AddTicks((long)((at + (at >= StepAt ? StepMs : 0)) * 10000)); }
    public System.DateTime Launched { get { return Wall(0); } }
    public System.DateTime WallNow { get { return Wall(Now); } }
    public System.DateTime ExitTime { get { if (ExitAt > Now) throw new System.InvalidOperationException("still running"); return Wall(ExitAt); } }
    public long ElapsedMilliseconds { get { return (long)Now; } }
    public System.TimeSpan Elapsed { get { return System.TimeSpan.FromTicks((long)(Now * 10000)); } }
    public int ExitCode { get { return 7; } }
    public bool WaitForExit(int ms) {
        if (ms < 0) throw new System.ArgumentOutOfRangeException("ms");
        Waits++;
        if (killed) { return true; }
        Now += PauseBefore;
        bool seen = ExitAt <= Now + ms;
        Now = seen ? System.Math.Max(Now, ExitAt) : Now + ms;
        if (seen) { Now += PauseAfter; }
        return seen;
    }
    public void Kill(bool tree) { Kills++; killed = true; }
}
'@
"""
_EXIT_TIME_SEAM = {"$now = [DateTime]::UtcNow": "$now = $c.Clock.WallNow"}
_EXIT_TIME_SWEEP = _EXIT_TIME_FAKE + r"""
$violations = [System.Collections.Generic.List[string]]::new()
$points = 0; $rescued = 0
$done = [System.Threading.Tasks.Task]::CompletedTask
$wait = 240000
foreach ($exitAt in 0, 1000, ($wait - 20), ($wait - 0.25), $wait, ($wait + 0.25), ($wait + 20), ($wait + 2000), 1e11) {
  # Children of one batch share nothing here (each has its own fake), so one call judges many points.
  $kids = @(foreach ($begin in 0, ($wait - 50), $wait, ($wait + 100)) {
    foreach ($pause in @(0, 0), @(50, 0), @(1000, 0), @(0, 50), @(0, 1000)) {
      foreach ($step in @(0, 0), @(-60000, 500), @(60000, 500), @(-60000, 'seen'), @(60000, 'seen')) {
        $points++
        $kid = [BcKid]::new(); $kid.Now = $begin; $kid.ExitAt = $exitAt; $kid.PauseBefore = $pause[0]; $kid.PauseAfter = $pause[1]; $kid.StepMs = $step[0]
        # A step either early in the run (after the launch, before a late exit) or between the exit and the moment it is seen.
        if ($step[0] -ne 0) { $kid.StepAt = $(if ($step[1] -eq 'seen') { $exitAt + 0.125 } else { $step[1] }) }
        $path = Join-Path $env:BC_TMP "own-$points.txt"
        $sinks = @(foreach ($stream in 'stdout', 'stderr') { [System.IO.FileStream]::new("$path.$stream.txt", 'Create', 'Write', 'ReadWrite', 1) })
        [pscustomobject]@{ Name = "own-$points"; Process = $kid; Clock = $kid; Launched = $kid.Launched; OutputPath = $path; Sinks = $sinks; Encoding = [System.Text.Encoding]::ASCII; Pumps = [System.Threading.Tasks.Task[]]@($done, $done)
          Id = "exitAt=$exitAt begin=$begin pause=$($pause -join '/') step=$($step -join '@')"; Stepped = $step[0] -ne 0 }
      }
    }
  })
  $results = @(Wait-BoundedPipelineChild -Child $kids -WaitMilliseconds $wait -GraceMilliseconds 25)
  if ($results.Count -ne $kids.Count) { $violations.Add("exitAt=$exitAt results=$($results.Count)"); continue }
  for ($i = 0; $i -lt $kids.Count; $i++) {
    $r = $results[$i]; $kid = $kids[$i]
    $late = $exitAt -gt $wait
    if ($r.ExitCode -ne $(if ($r.TimedOut) { 124 } else { 7 })) { $violations.Add("$($kid.Id) exit=$($r.ExitCode) timedOut=$($r.TimedOut)") }
    if ($kid.Process.Kills -ne [int]$r.TimedOut) { $violations.Add("$($kid.Id) kills=$($kid.Process.Kills) timedOut=$($r.TimedOut)") }
    # An exit after the deadline (or none) is a timeout at every point, steps included.
    if ($late -and -not $r.TimedOut) { $violations.Add("$($kid.Id) a late exit passed") }
    # An exit inside the budget is never one, unless the wall clock stepped AND the exit was first seen after the deadline.
    if (-not $late -and $r.TimedOut -and -not ($kid.Stepped -and $kid.Process.Now -gt $wait)) { $violations.Add("$($kid.Id) an exit inside the budget was a timeout, seen at $($kid.Process.Now)") }
    if (-not $late -and -not $r.TimedOut -and $kid.Process.Now -gt $wait) { $rescued++ }
  }
}
[pscustomobject]@{ points = $points; rescued = $rescued; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
"""


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class BoundedRunnerTimingSweepTests(unittest.TestCase):
    """TIMING-BOUND-SWEEP: every timing input of the wait swept across its bound against a fake clock."""

    def test_every_timing_input_is_bounded_across_its_bound(self) -> None:
        # Inputs: the wait budget (0 .. 900000 ms), the grace budget (0 .. 25 ms), the child's exit time (0, the budget - 1,
        # at, + 1, + grace, + grace + 1, never), the kill (succeeds at once, succeeds one ms after the grace, throws) and the
        # drain (closes; never closes; closes only after the bounded drain wait returned, adversary r2 A3; a pump that faulted,
        # A2). At every point: a timeout iff the exit is after the budget, exit 124 iff timed out, at most two process waits and
        # each bounded, fake elapsed at most wait + grace, real elapsed at most grace (+ slack), the early output returned, a
        # kill failure recorded with its exception, a kill never reported as ok (A8), drained only when every pump closed in
        # time, a pump failure recorded, and an out-of-range budget refused at binding (A7).
        out = run_ps(_SWEEP)
        self.assertEqual(out["points"], 6 * 4 * 7 * 3 * 4)
        self.assertEqual(out["refused"], 4)
        self.assertEqual(out["count"], 0, out["violations"])

    def test_the_spool_read_deadline_is_bounded_across_its_bound(self) -> None:
        # r3 (adversary r2 A2): the read deadline (0 .. 5000 ms) against a read that finishes at once (gate open) and one that
        # stalls past it (gate shut until the call has returned), for a clean exit and a timed-out child. At every point: the
        # call returns within the read deadline (+ slack); a read that did not finish is a read-timeout note and an incomplete
        # result (A1); a finished read returns both spools and, with closed pumps, a complete result; a stalled read is never
        # reported as finished; the timeout note is in the suite log while the read is still stalled (written before it).
        out = run_ps(_GATED_ENCODING + _READ_SWEEP)
        self.assertEqual(out["points"], 6 * 2 * 2)
        self.assertEqual(out["clockPoints"], 4 * 4 * 2 * 5)
        self.assertEqual(out["refused"], 2)
        self.assertGreaterEqual(out["completedOpen"], 2, "the widest deadlines must let an open read finish")
        self.assertEqual(out["count"], 0, out["violations"])

    def test_a_batch_is_judged_and_killed_at_each_child_s_own_deadline(self) -> None:
        # r4 (adversary r3 pass 3 A4, A1): inputs: the wait budget (0 .. 240000 ms), the grace (0, 25 ms), the batch size (1 .. 3),
        # the launch gap between children (0, 10 ms), the exit of each child against its own deadline (never; at; one before;
        # one after; at launch) and the kill (succeeds, throws). At every point: one result per child, in launch order; a
        # timeout iff that child's exit is after its own deadline (no wall clock, and no exit observed only after the deadline
        # counts as in time); every overdue child killed, none killed after the batch's last deadline (no grace, drain or read
        # wait of another child comes first); fake elapsed at most the last deadline plus one grace per child.
        # r4 it1 (adversary r4 pass 1 A1, A4): the kill may also take 100 ms of fake time ('slow'), and the clock reports the
        # exact elapsed time read after each wait.
        out = run_ps(_BATCH_SWEEP)
        self.assertEqual(out["points"], 3 * 2 * 3 * 2 * 5 * 3)
        self.assertEqual(out["count"], 0, out["violations"])

    def test_a_verdict_comes_from_the_exit_s_own_time(self) -> None:
        # r13 (sol r12 blocker 4): inputs: the child's exit (at launch; 1000 ms; 20 ms and 0.25 ms before the deadline; at it;
        # 0.25, 20 and 2000 ms after; never), when its collection begins (0, 50 ms before the deadline, at it, 100 ms after), a
        # pause of the waiter before or after the wait (0, 50, 1000 ms), and a wall-clock step of 60 s back or forward (early in
        # the run, or between the exit and the moment it is seen). At every point: an exit after the deadline is killed and 124;
        # an exit inside it keeps its own exit code however late it is seen, unless a clock step hides when it was (fails closed).
        # The seam is checked last, so a runner that reads no wall clock fails on what it does and not on its text.
        block = runner_block(_pipeline_step(_part_job()))
        out = run_ps(_EXIT_TIME_SWEEP, {old: new for old, new in _EXIT_TIME_SEAM.items() if old in block})
        self.assertEqual(out["points"], 9 * 4 * 5 * 5)
        self.assertEqual(out["count"], 0, out["violations"])
        self.assertTrue(all(old in block for old in _EXIT_TIME_SEAM), "the wall-clock seam is not in the runner")
        self.assertGreater(out["rescued"], 50, "the sweep must hold exits inside the budget first seen after it")

    def test_a_drain_is_complete_only_if_the_clock_after_waitall_is_within_the_grace(self) -> None:
        # r5 (adversary r4 pass 2 A4, blocker): inputs: the drain grace (0, 1, 25, 15000 ms) and the time from the clock read
        # before WaitAll to the moment the last pump completes and WaitAll returns (0, grace - 1, at, + 1, + 1000), for an in-time
        # exit and a timed-out child. At every point: drained iff that time is within the grace, a late drain is reported
        # undrained, and the exit verdict and output are unchanged.
        out = run_ps(_DRAIN_SWEEP)
        self.assertEqual(out["points"], 4 * 5 * 2)
        self.assertEqual(out["count"], 0, out["violations"])

    def test_a_process_wait_that_throws_is_a_recorded_timeout_for_that_child_only(self) -> None:
        # r5 (adversary r4 pass 2 A6, major): inputs: where the wait throws (the exit wait, the post-kill wait, every wait), which
        # child of a two-child batch throws, and whether the other child exits in time or hangs. At every point: the call
        # returns one result per child; the throwing child is killed, timed out and exit 124 with its timeout note and output;
        # the other child keeps its own verdict.
        out = run_ps(_THROWING_WAIT_SWEEP)
        self.assertEqual(out["points"], 3 * 2 * 2)
        self.assertEqual(out["count"], 0, out["violations"])


def _step_lines(first: str, stop: str) -> str:
    """The pipeline step's run lines from the first one that starts with `first` up to the next that starts with `stop`, dedented."""
    lines = [line for line in _pipeline_step(_part_job()) if not budget._is_dropped(line.strip())]
    start = next(i for i, line in enumerate(lines) if line.strip().startswith(first))
    end = next(i for i in range(start + 1, len(lines)) if lines[i].strip().startswith(stop))
    return textwrap.dedent("\n".join(lines[start:end])) + "\n"


def _suite_log_writer() -> str:
    """The step's Write-SuiteLog line, or nothing on a step that has none."""
    return "".join(line.strip() + "\n" for line in _pipeline_step(_part_job()) if line.strip().startswith("function Write-SuiteLog"))


# r13 (sol r12 blocker 3): the stress leg's own lines and the runner, on one fake clock. Creating spool number `StallAt` takes
# `StallMs`; the child launched as number `Hang` never exits. Every other child exits 5 ms after its launch.
_STRESS_FAKE = r"""
Add-Type -TypeDefinition @'
using System; using System.Collections.Generic; using System.IO;
public static class BcSim {
    public static double Now; public static int Made, StallAt, Hang, FailAt; public static double StallMs, Gap, StepMs, StepAt = 1e18;
    public static List<BcProc> Procs = new List<BcProc>(); public static List<int> MadeAtLaunch = new List<int>(); public static List<BcSink> Sinks = new List<BcSink>();
    public static void Reset(int stallAt, double stallMs, int hang, int failAt) { Now = 0; Gap = 0; StepMs = 0; StepAt = 1e18; Made = 0; StallAt = stallAt; StallMs = stallMs; Hang = hang; FailAt = failAt; Procs.Clear(); MadeAtLaunch.Clear(); Sinks.Clear(); }
    public static DateTime At(double t) { return new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc).AddTicks((long)((t + (t >= StepAt ? StepMs : 0)) * 10000)); }
    public static DateTime Wall { get { DateTime read = At(Now); Now += Gap; return read; } }
}
public class BcSink : FileStream {
    public BcSink(string p, FileMode m, FileAccess a, FileShare s, int b) : base(p, m, a, s, b) { if (BcSim.Made++ == BcSim.StallAt) BcSim.Now += BcSim.StallMs; BcSim.Sinks.Add(this); }
}
public class BcWatch {
    public readonly double Began = BcSim.Now;
    public static BcWatch StartNew() { BcWatch watch = new BcWatch(); BcSim.Now += BcSim.Gap; return watch; }
    double Read() { double read = BcSim.Now - Began; BcSim.Now += BcSim.Gap; return read; }
    public long ElapsedMilliseconds { get { return (long)Read(); } }
    public TimeSpan Elapsed { get { return TimeSpan.FromTicks((long)(Read() * 10000)); } }
}
public class BcProc {
    public System.Diagnostics.ProcessStartInfo StartInfo; public double LaunchedAt, ExitAt, FirstWaitAt = -1, KilledAt = -1; public int Number;
    public StreamReader StandardOutput = new StreamReader(new MemoryStream(new byte[] { 111, 107 })), StandardError = new StreamReader(new MemoryStream());
    public bool Start() {
        Number = BcSim.Procs.Count; if (Number == BcSim.FailAt) throw new InvalidOperationException("launch refused (fake)");
        LaunchedAt = BcSim.Now; ExitAt = Number == BcSim.Hang ? 1e15 : LaunchedAt + 5; BcSim.Procs.Add(this); BcSim.MadeAtLaunch.Add(BcSim.Made); return true;
    }
    public bool WaitForExit(int ms) {
        if (ms < 0) throw new ArgumentOutOfRangeException("ms");
        if (FirstWaitAt < 0) FirstWaitAt = BcSim.Now;
        bool seen = ExitAt <= BcSim.Now + ms; BcSim.Now = seen ? Math.Max(BcSim.Now, ExitAt) : BcSim.Now + ms; return seen;
    }
    public void Kill(bool tree) { KilledAt = BcSim.Now; ExitAt = Math.Min(ExitAt, BcSim.Now); }
    public int ExitCode { get { return 0; } }
    public DateTime ExitTime { get { return BcSim.At(ExitAt); } }
}
'@
$env:RUNNER_TEMP = $env:BC_TMP
$suiteOutput = Join-Path $env:BC_TMP 'suite.txt'
if ($stressText) { $stressLeg = [scriptblock]::Create($stressText) }
"""
_STRESS_SEAMS = {
    "[IO.FileStream]::new(": "[BcSink]::new(", "[Diagnostics.Process]::new()": "[BcProc]::new()",
    "$clock = [Diagnostics.Stopwatch]::StartNew()": "$clock = [BcWatch]::StartNew()", "[DateTime]::UtcNow": "[BcSim]::Wall",
}


def _stress_seams() -> dict[str, str]:
    # A seam whose text an older runner does not hold (the wall-clock read) is left out, so the same probe runs on it.
    block = runner_block(_pipeline_step(_part_job()))
    return {old: new for old, new in _STRESS_SEAMS.items() if old in block}


def _run_stress(body: str) -> dict:
    leg = _step_lines("$stressFilter = ", "& tools").rstrip()
    assert leg.endswith("\n}"), "the part-2 leg ends with the bracket that closes `if ($part -eq 2) {`"
    text = "$stressText = @'\n" + textwrap.dedent(leg[: leg.rindex("\n}")]) + "\n'@\n"
    return run_ps(text + _STRESS_FAKE + body, _stress_seams(), _suite_log_writer())


@unittest.skipUnless(PWSH, "pwsh not on PATH")
class PipelineStepBehaviourTests(unittest.TestCase):
    """The step's own caller lines, taken verbatim from tests.yml and run."""

    def _shard_loop(self, output: str, code: int, setup: str) -> subprocess.CompletedProcess[str]:
        """The shard loop and the manifest check for one shard whose child exits `code` with `output`, run by the job's shell."""
        checker = plan.REPO_ROOT / "tools" / "testing" / "check-expected-failures.ps1"
        lines = [line.strip() for line in _pipeline_step(_part_job()) if line.strip()]
        tail = lines[next(i for i, line in enumerate(lines) if line.startswith("& tools\\testing\\check-expected-failures.ps1")) :]
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "step.ps1"
            script.write_text(
                "$env:RUNNER_TEMP = $PSScriptRoot; $suiteOutput = Join-Path $PSScriptRoot 'suite.txt'; New-Item -ItemType File -Force $suiteOutput | Out-Null\n"
                "$myShards = @(@{ Name = 'exact-00'; Filter = 'CaseProbe.Name' })\n$held = @{}\n"
                "function Start-BoundedPipelineChild { param($Name, $Arguments, $OutputPath) }\n"
                + setup
                + "function Wait-BoundedPipelineChild { param($Child) Lock-SuiteLog; [pscustomobject]@{ Name = 'exact-00'; ExitCode = " + str(code)
                + "; Output = '" + output + "'; TimedOut = $false; Drained = $true } }\n"
                + _suite_log_writer()
                + _step_lines("foreach ($shard in $myShards) {", "if ($part -eq 2) {")
                + "\n".join(tail).replace("tools\\testing\\check-expected-failures.ps1", f"'{checker}'") + "\n",
                encoding="utf-8",
            )
            # The job's shell: no ErrorActionPreference is set, so a cmdlet error alone does not end the step.
            return subprocess.run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", f". '{script}'"],
                capture_output=True, text=True, encoding="utf-8", timeout=240, creationflags=_NO_WINDOW,
            )

    def test_a_failed_append_of_a_shard_s_output_fails_the_step(self) -> None:
        # r13 (sol r12 blocker 2): the child exits 1 with an unlisted [FAIL] line and the append that carries it fails. The step
        # went on, the manifest reader saw no failure, and the part was green.
        fail = "[FAIL] CaseProbe.Name - regression"
        open_log = "function Lock-SuiteLog { }\n"
        refuse = open_log + (
            "function Add-Content { [CmdletBinding()] param($Path, [object[]]$Value) if (\"$Value\" -match 'FAIL\\]') { Write-Error 'sharing violation (stub)' }"
            " else { Microsoft.PowerShell.Management\\Add-Content -Path $Path -Value $Value } }\n"
        )
        cases = {"refused": refuse}
        if os.name == "nt":
            # The real thing: the file is held by another handle, or its bytes are locked so that the open works and the write fails.
            cases["held"] = "function Lock-SuiteLog { $held.f = [IO.File]::Open($suiteOutput, 'Open', 'Read', 'None') }\n"
            cases["bytes locked"] = "function Lock-SuiteLog { $held.f = [IO.File]::Open($suiteOutput, 'Open', 'ReadWrite', 'ReadWrite'); $held.f.Lock(0, 1MB) }\n"
        for label, setup in cases.items():
            with self.subTest(append=label):
                result = self._shard_loop(fail, 1, setup)
                self.assertNotEqual(result.returncode, 0, "the step passed with the [FAIL] line missing from the suite log\n" + result.stdout + result.stderr)
                self.assertIn("suite log append failed", result.stdout + result.stderr)
                self.assertIn(fail, result.stdout, "the job log still has the shard's output")
        # Controls: the append works, and the verdict is the manifest reader's.
        for label, output, code, passed in (("unlisted failure", fail, 1, False), ("clean", "[PASS] CaseProbe.Name", 0, True)):
            with self.subTest(control=label):
                result = self._shard_loop(output, code, open_log)
                self.assertEqual(result.returncode == 0, passed, result.stdout + result.stderr)
                self.assertIn(output, result.stdout)
                self.assertIn(f"===== SHARD exact-00 FILTER CaseProbe.Name EXIT {code} =====", result.stdout)

    def test_a_slow_spool_create_holds_up_no_running_child(self) -> None:
        # r13 (sol r12 blocker 3): a create that takes 300 s for a later child began after an earlier child was launched, so that
        # child's 240 s cap was first looked at 60 s late. Swept: which of the batch's 12 creates is slow, how slow (0, around the
        # budget, 300 s), and which child hangs. At every point: all 12 spools are made before the first launch, every child's
        # exit wait starts by its own deadline, and the hung child is killed at its own deadline.
        out = _run_stress(r"""
$violations = [System.Collections.Generic.List[string]]::new(); $points = 0
foreach ($stallAt in 0, 1, 2, 3, 11) {
  foreach ($stallMs in 0, 239999, 240001, 300000) {
    foreach ($hang in 0, 4) {
      $points++; $id = "stallAt=$stallAt stallMs=$stallMs hang=$hang"
      [BcSim]::Reset($stallAt, $stallMs, $hang, -1)
      $threw = ''; try { $null = & $stressLeg 6>$null } catch { $threw = $_.Exception.Message }
      if ($threw -notmatch '^STRESS-ABORT achieved=6 planned=24 failures=stress-b01-r0\d-a00\d:124$') { $violations.Add("$id threw=$threw") }
      if ([BcSim]::Procs.Count -ne 6) { $violations.Add("$id launched=$([BcSim]::Procs.Count)"); continue }
      if (@([BcSim]::MadeAtLaunch | Where-Object { $_ -ne 12 }).Count) { $violations.Add("$id spools made at each launch: $([BcSim]::MadeAtLaunch -join ',')") }
      foreach ($p in [BcSim]::Procs) {
        if ($p.FirstWaitAt -gt $p.LaunchedAt + 240000) { $violations.Add("$id child $($p.Number) first waited on at $($p.FirstWaitAt - $p.LaunchedAt) ms") }
        if ($p.Number -eq $hang -and $p.KilledAt -ne $p.LaunchedAt + 240000) { $violations.Add("$id the hung child was killed at $($p.KilledAt - $p.LaunchedAt) ms") }
        if ($p.Number -ne $hang -and $p.KilledAt -ge 0) { $violations.Add("$id child $($p.Number) exited in time and was killed") }
      }
    }
  }
}
[pscustomobject]@{ points = $points; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
""")
        self.assertEqual(out["points"], 5 * 4 * 2)
        self.assertEqual(out["count"], 0, out["violations"])

    def test_a_pause_between_two_clock_reads_never_passes_a_late_exit(self) -> None:
        # r13 (adversary 78b1a14a A1, blocker): the launch and the late verdict each read two clocks. With the Clock read first, a
        # pause between them made the run look shorter: a child that exited 500 ms late returned its own exit code. Swept: a pause
        # after EVERY clock read (0, 50, 1000 ms), the exit around the deadline (measured from the start of the child's Clock),
        # when the collection begins, and a 60 s wall-clock step back or forward during the run or after the exit. At every point
        # a late exit is killed and 124; an in-time exit keeps its code unless the pause itself reaches past the deadline.
        out = run_ps(_STRESS_FAKE + r"""
$violations = [System.Collections.Generic.List[string]]::new(); $points = 0; $rescued = 0; $wait = 240000
foreach ($gap in 0, 50, 1000) {
  foreach ($run in 5, ($wait - 1000), ($wait - 50), ($wait - 0.25), $wait, ($wait + 0.25), ($wait + 50), ($wait + 500), ($wait + 1999), 1e12) {
    foreach ($begin in 0, $wait, ($wait + 2000)) {
      foreach ($step in @(0, ''), @(-60000, 'run'), @(60000, 'run'), @(-60000, 'exit'), @(60000, 'exit')) {
        $points++; $id = "gap=$gap run=$run begin=$begin step=$($step -join '@')"
        [BcSim]::Reset(-1, 0, -1, -1); [BcSim]::Gap = $gap
        $kid = Start-BoundedPipelineChild -Name "gap-$points" -Arguments @() -OutputPath (Join-Path $env:BC_TMP "gap-$points.txt")
        $exitAt = $kid.Process.ExitAt = [Math]::Max($kid.Process.LaunchedAt, $kid.Clock.Began + $run)
        if ($step[0] -ne 0) { [BcSim]::StepMs = $step[0]; [BcSim]::StepAt = $(if ($step[1] -eq 'run') { [Math]::Min([BcSim]::Now + 1, $exitAt) } else { $exitAt + 0.125 }) }
        [BcSim]::Now = [Math]::Max([BcSim]::Now, $kid.Clock.Began + $begin)
        $r = Wait-BoundedPipelineChild -Child $kid -WaitMilliseconds $wait
        $took = $exitAt - $kid.Clock.Began
        if ($r.TimedOut -ne ($r.ExitCode -eq 124) -or $r.TimedOut -ne ($kid.Process.KilledAt -ge 0)) { $violations.Add("$id exit=$($r.ExitCode) timedOut=$($r.TimedOut) killedAt=$($kid.Process.KilledAt)") }
        if ($took -gt $wait -and -not $r.TimedOut) { $violations.Add("$id a late exit passed") }
        if ($step[0] -eq 0 -and $took + $gap -le $wait -and $r.TimedOut) { $violations.Add("$id an exit inside the budget was a timeout") }
        if ($took -le $wait -and $begin -gt $wait -and -not $r.TimedOut) { $rescued++ }
      }
    }
  }
}
[pscustomobject]@{ points = $points; rescued = $rescued; violations = @($violations | Select-Object -First 20); count = $violations.Count } | ConvertTo-Json -Compress
""", _stress_seams())
        self.assertEqual(out["points"], 3 * 10 * 3 * 5)
        self.assertEqual(out["count"], 0, out["violations"])
        self.assertGreater(out["rescued"], 10)

    def test_a_batch_runs_24_attempts_and_a_failed_launch_keeps_the_children_already_started(self) -> None:
        # The leg still launches four batches of six under the same names and filter; a launch that throws ends that batch's
        # launches, the children before it are judged, and the spools of the ones never launched are closed.
        out = _run_stress(r"""
[BcSim]::Reset(-1, 0, -1, -1)
$null = & $stressLeg 6>$null
$all = [pscustomobject]@{ launched = [BcSim]::Procs.Count; filters = @([BcSim]::Procs | ForEach-Object { $_.StartInfo.ArgumentList -join ' ' } | Sort-Object -Unique)
  names = @([BcSim]::Sinks | ForEach-Object { Split-Path $_.Name -Leaf }); log = (Get-Content -LiteralPath $suiteOutput -Raw) }
Remove-Item -LiteralPath $suiteOutput
[BcSim]::Reset(-1, 0, -1, 2)
$threw = ''; $said = @(); try { & $stressLeg 6>$null | ForEach-Object { $said += "$_" } } catch { $threw = $_.Exception.Message }
[pscustomobject]@{ all = $all; launched = [BcSim]::Procs.Count; waited = @([BcSim]::Procs | Where-Object { $_.FirstWaitAt -ge 0 }).Count; threw = $threw; said = $said
  open = @([BcSim]::Sinks | Where-Object { $_.CanWrite }).Count; log = (Get-Content -LiteralPath $suiteOutput -Raw) } | ConvertTo-Json -Compress -Depth 4
""")
        names = [f"stress-b{b:02d}-r{r:02d}-a{(b - 1) * 6 + r:03d}" for b in range(1, 5) for r in range(1, 7)]
        self.assertEqual(out["all"]["launched"], 24)
        self.assertEqual(out["all"]["filters"], ["--gtest_filter=ProcessingFilters.AggressiveX*"])
        self.assertEqual(out["all"]["names"], [f"pipeline-tests-{name}.txt.{stream}.txt" for name in names for stream in ("stdout", "stderr")])
        self.assertIn("STRESS-COMPLETE achieved=24 planned=24 failures=0", out["all"]["log"])
        for name in names:
            self.assertIn(f"===== STRESS {name} FILTER ProcessingFilters.AggressiveX* EXIT 0 =====", out["all"]["log"])
        self.assertEqual((out["launched"], out["waited"], out["open"]), (2, 2, 0), out)
        failure = "stress-b01-r03-a003:start-failed(launch refused (fake))"
        self.assertIn(f"STRESS-START-FAILED {failure}", out["said"])
        self.assertEqual(out["threw"], f"STRESS-ABORT achieved=2 planned=24 failures={failure}")
        self.assertIn(out["threw"], out["log"])


if __name__ == "__main__":
    unittest.main()
