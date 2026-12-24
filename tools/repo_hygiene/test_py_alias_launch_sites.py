"""PY-ALIAS-SITES-SYS-EXECUTABLE-1: tracked code starts Python directly, never through the `py` launcher.

On a host where `py` is only the app-execution alias WindowsApps\\py.exe, every launch through it makes the Windows service AppXSvc keep
about 1.44 MiB for good. Python code starts ``sys.executable``; PowerShell takes its interpreter from tools/Resolve-RepoPython.ps1, whose
fallback is `py -3` on a host with no installed runtime.

The guard reads every tracked .py, .ps1, .psm1, .cmd, .bat and .sh file, the extensionless git hooks and closeout.config.json. A new
launch through `py` fails with its file and line. ALLOWED holds what remains: a digest of the text of each site and a reason per file, so a
new launch cannot take the place of an old one and a removed site has to leave the table too. It is a spelling check, not a data-flow
analysis: a program name assembled at run time is out of its reach, and so are an allowed line moved unchanged to a place where it runs and
a spelling that no pattern below names, such as `{py}` without spaces, which is also a placeholder in a text. Text that only shows a command (a docstring, a comment, a one-line message) is not a launch.
"""
from __future__ import annotations

import ast
import codecs
import functools
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tokenize
import unittest
import warnings
from pathlib import Path

try:
    from tools.repo_hygiene.hidden_spawn import no_window_flags
except ImportError:  # run from this directory
    from hidden_spawn import no_window_flags

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / "tools" / "Resolve-RepoPython.ps1"
PWSH = shutil.which("pwsh")

# Trees this guard does not judge.
EXCLUDED = {
    "tools/agent-bridge/": "its source of truth is the agent-bridge repository; in-tree changes are suspended",
    ".claude/": "hook and session configuration, guarded by NA-10",
}

# path -> (the digest of each site, as the failure message prints it; why they stay)
ALLOWED = {
    "tools/Resolve-RepoPython.ps1": (("8527da8469cf", "17c91390d481"), "the shared resolver itself: its fallback on a host with no installed runtime"),
    "tools/dependencies/update-python-locks.ps1": (("ec03444261b8",), "asks the launcher for the exact .python-version minor; by hand or hosted, after `python`"),
    "tools/factory/capture-github-acceptance.ps1": (("6e8d66ffecd1",), "defaults to the exact 3.13 runtime through -PythonArguments; by hand, -Python overrides it"),
    "tools/profiling/bachelor/playback-attr-3-cuda-job.ps1": (("6bce5cdf837d",), "text of the emitted venue job: it runs on the venue host, where the helper does not travel"),
    "tools/workstation/Setup-MlvWorkstation.ps1": (("ea71c1bc40a7", "06f6f74cc83f", "6298c345184f", "25e73b96f9a4", "4ccb8eea5e6a", "d641587fb0ad", "fd2971c1bee6"),
                                                   "installs and checks the Python install manager itself; runs from C:\\ProgramData, without the helper"),
    "tools/repo_hygiene/runtime_floor_suites.py": (("f15d095d6af7", "5584c109b720"), "last resort for an exact minor that has no pythoncore directory"),
    "tests/coordination/test_doctrine_outbox_routes.py": (("67a76d897901",), "an argv handed to the route parser under test; never launched"),
    "tools/repo_hygiene/test_runtime_floor_suites.py": (("27991affc90a",), "a task record's argv_prefix; never launched"),
    "tools/repo_hygiene/test_venue_package_ffmpeg_layout.py": (("0cc429cd6e96",), "a which() capability check; nothing is launched"),
    "tools/repo_hygiene/test_mlv_never_authorized.py": (("6b9988d1baf5",), "a command text handed to the hook under test; never run"),
    "tools/repo_hygiene/test_py_alias_launch_sites.py": ((), "this guard's own samples are built at run time"),
}

PY = r"py(?:\.exe)?"
PY_NAME = re.compile(rf"^(?:.*[\\/])?{PY}$", re.I)
PY_COMMAND = re.compile(rf"^\s*(?:\"(?:[^\"]*[\\/])?{PY}\"|'(?:[^']*[\\/])?{PY}'|(?:[^\s\"']*[\\/])?{PY})\s+\S", re.I)
SCRIPT_SUFFIXES = (".ps1", ".psm1", ".cmd", ".bat", ".sh")
# Every pattern names the launcher token `at`, so one launch that two patterns see is counted once and two on one line are counted twice.
AT = rf"(?P<at>{PY})"
# The launcher as a quoted program name: & 'py', Get-Command "py.exe", $exe = 'py' (but not a comparison with the name).
NAME_PATTERN = re.compile(rf"(?<![\w$])(?<!-eq )(?<!-ne )(['\"])(?:[^'\"\n]*[\\/])?{AT}\1", re.I)
SCRIPT_PATTERNS = [re.compile(p, re.I | re.M) for p in (
    # the launcher in command position: `py -3 x`, `& py $x`, `(py -3 ...)`, `= py -3`
    rf"(?:^|[;&|({{=]|\b(?:call|start|then|do|else|exec|env|command|nohup)[ \t])[ \t]*@?{AT}[ \t]+[-$@\"'%\w./\\`^]",
    # the same with no argument; after a bracket or a bar only with .exe, because `ps1|py)` in a regex is a file type
    rf"(?:^|[&;]|[|({{=](?=[ \t]*py\.exe))[ \t]*@?{AT}(?=[ \t]*(?:$|[|;)}}]))",
    # `start "title" /min py -3 x`
    rf"^[ \t]*@?start[ \t][^\n]*[ \t]{AT}[ \t]",
    # the launcher as an unquoted parameter value
    rf"(?:(?:Start-Process|Get-Command|\bgcm|\bsaps)[ \t]+|-(?:FilePath|FileName|Name|Exe)(?:[ \t]+|:[ \t]*)){AT}(?![\w.])",
)]
# These read the text with messages blanked: `Write-Host 'run C:\\Windows\\py.exe -3 x'` only shows a command.
QUIET_PATTERNS = [re.compile(p, re.I | re.M) for p in (
    # a full path to the launcher
    r"[\\/](?P<at>py\.exe)\b",
    # a command text handed to a shell: cmd /c "py -3 x", bash -c 'py -3 x', iex 'py -3 x'
    rf"(?:(?<![\w-])(?:/[ck]|-l?c|-Command)|\biex|\bInvoke-Expression)[ \t]+(?:['\"][ \t]*)?(?:&[ \t]*)?{AT}[ \t]",
    # alone in a block or a subexpression: `{ py }`, `"$(py)"`
    rf"(?:\{{[ \t]+|\$\([ \t]*){AT}[ \t]*[)}}]",
    # alone behind a condition: `if exist x py`
    rf"\bif[ \t]+(?:not[ \t]+)?exist[ \t]+\S+[ \t]+@?{AT}(?=[ \t]*(?:$|[&|)\"']))",
)]
# And this one the text without quoted strings and trailing comments: there a bare `py -3 ...` or `py x.py` is a launch wherever it stands,
# as in `if exist x py -3 x` or `NAME=1 py -3 x`. A `label: py -3 x` field is text.
BARE_PATTERN = re.compile(rf"(?<![\w$.\\/:-])(?<!: )(?<!:\*\* ){AT}[ \t]+(?:-(?:[23][\d.-]*|V:|[mcuBIESsx]|-list)(?![\w-])|[^\s;|&=]+\.pyw?\b)", re.I)
# `(py)` and `... | py` run too, but in a string they are text, such as `ps1|py`.
BRACKET_PATTERN = re.compile(rf"(?:(?<!\w)\((?=[^\n|()]*\))|\|)[ \t]*{AT}(?=[ \t]*(?:$|[|;)}}&]))", re.I | re.M)
TEXT = r"""'[^'\n]*'|"(?:[^"\n$`]|`.|\$(?!\())*\""""
# A variable as PowerShell spells it, with the members and indexes read from it: `$n`, `$env:OS`, `${any name}`, `$x.Name`, `$x[0]`, `$x['a']`.
VARIABLE = rf"(?:\$(?:\w+:)?[\w?]+|\$\{{(?:[^}}\n`]|`.)*\}}|\$[$^])(?:\.\w+|\[(?:-?\$?\w+|{TEXT})\])*"
# A bracket that holds only strings, variables, `+`, `,` and `-f` is text as well: `Write-Host ('use ' + '{ py }')`.
# A message ends at the first bracket that holds more, because that runs: `Write-Host (Invoke-Command { py })`.


def _message(command: str) -> tuple[re.Pattern, re.Pattern]:
    """A message that is first on its line, and one behind another statement, where a brace ends it: `if ($a) { throw 'x' } else { py }`."""
    return tuple(re.compile(rf"""{start}(?:{command})\b(?:{TEXT}|\((?:{TEXT}|[ \t+,]|-f\b|{VARIABLE})*\)|[^\n|&;'"($%s]|\$\{{[^}}\n]*\}}|\$(?!\())*""" % brace, re.I | re.M)
                 for start, brace in ((r"^[ \t]*@?", ""), ("", "{}")))


MESSAGE = _message(r"Write-\w+|echo|throw|printf")
DISPLAY = _message(r"Write-(?!Output|Object)\w+|throw")  # a program name handed on by Write-Output or echo can still be started
# PowerShell takes these curly quotes and long dashes for ' " and -. Other shells do not.
POWERSHELL_ASCII = str.maketrans("\u2018\u2019\u201a\u201b\u201c\u201d\u201e\u2013\u2014\u2015", "''''\"\"\"---")
# The next thing that matters to powershell_spans: in code, in a "string" and in a @"here-string"@. A `#` right behind `=`, `]` or a quote is
# a comment in an expression and a part of the word in a command (`echo a=#b; py x`); it is taken for the word, so nothing is missed.
STEPS = {"": re.compile(r"""`.|(?<![^\s;|&(){},])(?:<\#.*?(?:\#>|\Z)|\#[^\n]*)|@'[ \t]*\n(?:.*?\n)??'@|'[^']*'|@"[ \t]*\n|"|\(|\)""", re.S),
         '"': re.compile(r'`.|""|"|\$\(', re.S), '@"': re.compile(r'`.|(?<=\n)"@|\$\(', re.S)}
QUOTED = re.compile(r"""'[^'\n]*'|"[^"\n]*\"""")
LAUNCH_CALLS = {"run", "Popen", "call", "check_call", "check_output", "system", "popen", "getoutput", "getstatusoutput", "which",
                "create_subprocess_exec", "create_subprocess_shell", "startfile", "execv", "execvp", "execl", "execlp", "spawnv", "spawnl"}
# In an argv, the word after one of these is a program or a command text again.
WRAPPERS = {"/c", "/k", "-c", "-lc", "-command", "--", "call", "start", "env", "exec", "command", "nohup", "time", "sudo", "&"}
Site = tuple[int, str]  # the line, and the text its digest is made of


def _const(node: ast.AST | None) -> str:
    value = node.value if isinstance(node, ast.Constant) else None
    if isinstance(node, ast.JoinedStr) and node.values:
        return _const(node.values[0])
    if isinstance(value, bytes):
        return value.decode("latin-1")
    return value if isinstance(value, str) else ""


def _blank(match: re.Match) -> str:
    return re.sub(r"[^\n]", " ", match.group(0))


def _blank_spans(text: str, spans: list[tuple[int, int]]) -> str:
    out, at = [], 0
    for start, end in spans:
        out += [text[at:start], re.sub(r"[^\n]", " ", text[start:end])]
        at = end
    return "".join(out) + text[at:]


def powershell_spans(text: str) -> tuple[list[tuple[int, int]], list[tuple[int, int]]]:
    """Where the comments and the strings of a PowerShell text are. The code of a `$(...)` in a string belongs to neither."""
    comments: list[tuple[int, int]] = []
    strings: list[tuple[int, int]] = []
    outer: list[str] = []  # for each open bracket what it stands in: code, or a string
    inside, begun, at = "", 0, 0
    while step := STEPS[inside].search(text, at):
        what, at = step.group(), step.end()
        if inside and what == "$(":
            strings.append((begun, step.start()))
            outer.append(inside)
            inside = ""
        elif inside and what in ('"', '"@'):
            strings.append((begun, at))
            inside = ""
        elif inside or what[0] == "`":
            continue
        elif what[0] in "<#":
            comments.append(step.span())
        elif what[0] == "'" or what[:2] == "@'":
            strings.append(step.span())
        elif what[0] in '"@':
            inside, begun = what[:2], step.start()
            at -= inside == '@"'  # its line end may be the one before the closing "@
        elif what == "(":
            outer.append("")
        elif outer:
            inside, begun = outer.pop(), at
    return comments, strings + [(begun, len(text))] * bool(inside)


def script_sites(text: str, suffix: str = "") -> list[Site]:
    """Each launch or lookup of the py launcher in a PowerShell, batch or shell text (comments are skipped). Without a suffix the shell is
    not known, and a launch in either reading counts. Every step keeps the length, so a place in one reading is the same place in the other."""
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = text.split("\n")
    if suffix not in (".ps1", ".psm1", ".sh"):
        text = re.sub(r"(?im)^[ \t]*(?:::|@?rem\b).*$", _blank, text)
    for heredoc in re.findall(rf"<<-?[ \t]*['\"]?({PY})\b", text, re.I):  # `<<'PY'` and its closing line name no program
        text = re.sub(rf"<<-?[ \t]*['\"]?{re.escape(heredoc)}\b['\"]?|^[ \t]*{re.escape(heredoc)}[ \t]*$", _blank, text, flags=re.M)
    found: set[int] = set()
    if suffix in ("", ".ps1", ".psm1"):
        code = text.translate(POWERSHELL_ASCII)
        comments, strings = powershell_spans(code)
        code = _blank_spans(code, comments)
        for start, end in strings:  # a comment line of a script that is written out from a string
            if "\n" in code[start:end]:
                code = code[:start] + re.sub(r"(?m)^[ \t]*#.*$", _blank, code[start:end]) + code[end:]
        heads = [m.end() for m in re.finditer(r"[;{][ \t]*", _blank_spans(code, strings))]

        def without(message: tuple[re.Pattern, re.Pattern]) -> str:
            behind = [m.span() for m in (message[1].match(code, head) for head in heads) if m]
            return message[0].sub(_blank, _blank_spans(code, behind))

        found |= _launches(strings, without(MESSAGE), without(DISPLAY))
    if suffix not in (".ps1", ".psm1"):
        code = re.sub(r"(?m)^[ \t]*#.*$", _blank, text if suffix else re.sub(r"(?s)<#.*?#>", _blank, text))
        code = _blank_spans(code, [m.span() for m in re.finditer(r"(?<=[ \t])#[^\n]*", QUOTED.sub(_blank, code))])
        found |= _launches([m.span() for m in QUOTED.finditer(code)], MESSAGE[0].sub(_blank, code), code)
    return [(n + 1, lines[n].strip()) for n in (text.count("\n", 0, at) for at in sorted(found))]


def _launches(strings: list[tuple[int, int]], quiet: str, named: str) -> set[int]:
    """The places of the launcher in a text without comments. ``quiet`` is the text without its messages, ``named`` the text where a program
    name counts: in PowerShell all but what only reaches the screen."""
    return {m.start("at") for patterns, where in ((QUIET_PATTERNS, quiet), ([NAME_PATTERN, *SCRIPT_PATTERNS], named),
                                                  ([BARE_PATTERN, BRACKET_PATTERN], _blank_spans(quiet, strings)))
            for p in patterns for m in p.finditer(where)}


def _starts_py(command: str) -> bool:
    return bool(PY_COMMAND.match(command) or script_sites(command))


def script_launch_lines(text: str) -> list[int]:
    return [line for line, _ in script_sites(text)]


def argv_hits(argv: list[str]) -> list[int]:
    """Which items of a command line start the py launcher: the program itself, or what a wrapper such as `cmd /c` starts."""
    hits = []
    for i, item in enumerate(argv):
        before = argv[i - 1].lower() if i else ""
        wrapped = before in WRAPPERS or re.split(r"[\\/]", before)[-1] in WRAPPERS
        versioned = re.match(r"-[23](?:\.|$)|-V:", argv[i + 1]) if i + 1 < len(argv) else None
        if PY_NAME.match(item):
            if i == 0 or wrapped or versioned:
                hits.append(i)
        elif wrapped and script_sites(item):
            hits.append(i)
    return hits


def python_sites(data: bytes) -> list[Site]:
    """Each place in a Python source that launches, or names as a program, the py launcher."""
    text = python_text(data)  # only for the text of a site; the compiler reads the bytes itself
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", SyntaxWarning)  # another file's escapes are not this guard's business
        tree = ast.parse(data)
    docstrings = {id(n.value) for n in ast.walk(tree) if isinstance(n, ast.Expr) and isinstance(n.value, ast.Constant)}
    names: dict[str, str] = {}
    calls = set(LAUNCH_CALLS)  # and the names a file gives them: `import run as spawn`, `spawn = subprocess.run`
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom):
            calls.update(a.asname for a in node.names if a.asname and a.name in LAUNCH_CALLS)
        if isinstance(node, ast.Assign) and (getattr(node.value, "attr", "") or getattr(node.value, "id", "")) in LAUNCH_CALLS:
            calls.update(t.id for t in node.targets if isinstance(t, ast.Name))
        if isinstance(node, ast.Assign) and _const(node.value):
            names.update({t.id: _const(node.value) for t in node.targets if isinstance(t, ast.Name) and _starts_py(_const(node.value))})
    hits: dict[tuple[int, int, int], str] = {}  # line, column and which site of a script text -> the site's text
    lines = text.split("\n")

    def hit(node: ast.expr, whole: ast.AST | None = None) -> None:
        shown = ast.get_source_segment(text, whole) if whole is not None else ""
        hits[(node.lineno, node.col_offset, 0)] = f"{lines[node.lineno - 1].strip()}|{' '.join((shown or '').split())}"

    for node in ast.walk(tree):
        if isinstance(node, (ast.List, ast.Tuple)):
            for i in argv_hits([_const(e) for e in node.elts]):
                hit(node.elts[i], node)
        elif isinstance(node, (ast.Assign, ast.AnnAssign, ast.NamedExpr, ast.keyword)) and PY_NAME.match(_const(node.value)):
            hit(node.value)
        elif isinstance(node, ast.Dict):
            for value in node.values:
                if PY_NAME.match(_const(value)):
                    hit(value)
        elif isinstance(node, ast.arguments):
            for default in [*node.defaults, *node.kw_defaults]:
                if default is not None and PY_NAME.match(_const(default)):
                    hit(default)
        elif isinstance(node, ast.Call):
            func = node.func.attr if isinstance(node.func, ast.Attribute) else getattr(node.func, "id", "")
            if func in calls:
                for arg in [*node.args, *(k.value for k in node.keywords)]:
                    shown = names.get(arg.id, "") if isinstance(arg, ast.Name) else _const(arg)
                    if PY_NAME.match(shown) or _starts_py(shown):
                        hit(arg)
        elif isinstance(node, ast.Constant) and id(node) not in docstrings and "\n" in _const(node):
            # a script written out from a string: a .cmd shim, a job body
            for nth, (_, line) in enumerate(script_sites(_const(node))):
                hits[(node.lineno, node.col_offset, nth)] = line
    return [(key[0], hits[key]) for key in sorted(hits)]


def json_launches(value: object) -> int:
    """How many commands in the argv arrays of a JSON document start the py launcher."""
    if isinstance(value, dict):
        return sum(json_launches(v) for v in value.values())
    if isinstance(value, list):
        return len(argv_hits([v if isinstance(v, str) else "" for v in value])) + sum(json_launches(v) for v in value)
    return 0


def python_text(data: bytes) -> str:
    """A Python source as the compiler reads it: by its byte order mark or its coding line. detect_encoding of Python 3.12 refuses a
    non-ASCII byte in the coding line itself, which the compiler accepts, so it sees only the ASCII part. Line ends are made alike before
    decoding; a carriage return that decoding makes (unicode_escape) is no line end and becomes a blank."""
    data = data.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
    encoding = tokenize.detect_encoding(io.BytesIO(re.sub(rb"[\x80-\xff]", b"?", data)).readline)[0]
    return data.decode("utf-8-sig" if encoding == "utf-8" else encoding).replace("\r", " ")


def script_text(data: bytes) -> str:
    """A script as PowerShell 7 reads it: by its byte order mark, else as UTF-8."""
    for mark, encoding in ((codecs.BOM_UTF32_LE, "utf-32-le"), (codecs.BOM_UTF32_BE, "utf-32-be"), (codecs.BOM_UTF16_LE, "utf-16-le"),
                           (codecs.BOM_UTF16_BE, "utf-16-be"), (codecs.BOM_UTF8, "utf-8")):
        if data.startswith(mark):
            return data[len(mark):].decode(encoding, "replace")
    return data.decode("utf-8", "replace")


def launch_sites(rel: str, data: bytes) -> list[Site]:
    if rel.lower().endswith(".py"):
        return python_sites(data)
    return script_sites(script_text(data), os.path.splitext(rel)[1].lower())


def launch_lines(rel: str, data: bytes) -> list[int]:
    return [line for line, _ in launch_sites(rel, data)]


def digest(site: Site) -> str:
    return hashlib.sha256(site[1].encode("utf-8")).hexdigest()[:12]


def census_problem(rel: str, data: bytes) -> str:
    """What is wrong with one file's launches, or '' when they are exactly the allowed ones."""
    sites = launch_sites(rel, data)
    allowed = ALLOWED.get(rel, ((), ""))[0]
    if sorted(map(digest, sites)) == sorted(allowed):
        return ""
    shown = ", ".join(f"line {site[0]} ({digest(site)})" for site in sites) or "none"
    return f"{rel}: {len(sites)} py launch(es) where the table allows {len(allowed)}; seen: {shown}"


def tracked_files() -> list[str]:
    out = subprocess.run(["git", "-C", str(ROOT), "-c", "core.quotepath=off", "ls-files", "-z"], capture_output=True, check=True,
                         creationflags=no_window_flags()).stdout.decode("utf-8")
    return [f for f in out.split("\0") if f.lower().endswith((".py",) + SCRIPT_SUFFIXES) or ("/hooks/" in f and "." not in f.rsplit("/", 1)[1])]


class TrackedLaunchSiteTests(unittest.TestCase):
    def test_no_tracked_file_starts_python_through_the_py_launcher(self) -> None:
        problems = []
        seen = set()
        for rel in tracked_files():
            path = ROOT / rel
            if rel.startswith(tuple(EXCLUDED)) or not path.is_file():
                continue
            seen.add(rel)
            problems.append(census_problem(rel, path.read_bytes()))
        problems = [p for p in problems if p]
        problems += [f"{rel}: in ALLOWED but not a tracked file" for rel in ALLOWED if rel not in seen]
        self.assertEqual(problems, [], "\nLaunch sys.executable from Python; take the interpreter from tools/Resolve-RepoPython.ps1 in "
                                       "PowerShell. A site that must stay needs a row with a reason in ALLOWED:\n" + "\n".join(problems))

    def test_a_new_launch_cannot_take_the_place_of_an_allowed_one(self) -> None:
        rel, p = "tests/coordination/test_doctrine_outbox_routes.py", "p" + "y"
        text = (ROOT / rel).read_bytes().decode("utf-8").replace("\r\n", "\n")
        self.assertEqual(census_problem(rel, text.encode("utf-8")), "")
        swapped = text.replace(f'["{p}", "-3", "tools/gone.py"]', '[chr(112) + "y", "-3", "tools/gone.py"]')
        self.assertNotEqual(swapped, text)
        swapped += f'\n\ndef extra():\n    subprocess.run(["{p}", "-3", "-c", "print(1)"])\n'
        self.assertNotEqual(census_problem(rel, swapped.encode("utf-8")), "")

    def test_no_closeout_validation_command_names_the_py_launcher(self) -> None:
        config = json.loads((ROOT / "closeout.config.json").read_text(encoding="utf-8"))
        self.assertEqual(json_launches(config), 0, 'use "python": brokered_closeout runs it as sys.executable')


class DetectorTests(unittest.TestCase):
    P = "p" + "y"

    def test_python_launches_are_found(self) -> None:
        for sample in ('subprocess.run(["{p}", "-3", "x"])', 'subprocess.run(("{p}.exe", "x"))', 'cmd = ["{p}"] + args', 'EXE = "{p}"',
                       'start(python_executable="{p}")', 'c = {{"command": "{p}"}}', 'def f(exe="{p}.exe"): pass', 'os.system("{p} -3 x")',
                       'c = "{p} -3 x"\nsubprocess.run(c, shell=True)', 'subprocess.run(f"{p} -3 {{x}}", shell=True)', 'shutil.which("{p}")',
                       'shim.write_bytes(b"@echo off\\r\\n{p}.exe %*\\r\\n")', r'subprocess.run(["C:\\w\\{p}.exe", "x"])',
                       'subprocess.run(["\\x70y", "-3", "x"])', 'subprocess.run(r\'"C:\\Program Files\\V\\{p}.exe" -3 x\')',
                       'from subprocess import run as spawn\nspawn("{p} -3 x", shell=True)', 'go = subprocess.run\ngo("{p} -3 x", shell=True)',
                       'subprocess.run(["cmd.exe", "/c", "{p}", "-3", "x"])', 'shim = "@echo off\\r\\ncall {p}.exe -3 x\\r\\n"',
                       'job = "@echo off\\nif exist a.{p} {p} -3 a.{p}\\n"', 'os.system("cd x && {p} -3 y")',
                       'c = "cmd /c {p} -3 x"\nsubprocess.run(c)'):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertTrue(launch_lines("x." + self.P, code.encode("utf-8")))

    def test_an_upper_case_suffix_is_still_python(self) -> None:
        self.assertEqual(launch_lines("x.PY", b'subprocess.run(["\\x70y", "-3", "x"])'), [1])

    def test_a_python_file_is_read_in_the_encoding_it_declares(self) -> None:
        """The oracle is the compiler itself: ast.parse of the bytes."""
        run = f'subprocess.run(["{self.P}", "-3", "x"])'
        checked = 0
        for encoding in ("", "utf-8", "latin-1", "cp1252", "iso-8859-15", "utf-8-sig"):
            for coding in ("# coding: {}", "# -*- coding: {} -*-", "# vim: set fileencoding={} : caf\xe9") if encoding else ("# caf\xe9",):
                for first in ("", "#!/usr/bin/env python\n", "\n"):
                    for end in ("\n", "\r\n", "\r"):
                        text = f"{first}{coding.format(encoding.removesuffix('-sig'))}\nx = 'caf\xe9'\n{run}\n".replace("\n", end)
                        data = text.encode(encoding or "utf-8")
                        with self.subTest(data=data):
                            self.assertEqual(ast.dump(ast.parse(python_text(data))), ast.dump(ast.parse(data)))
                            self.assertEqual(launch_lines("x.PY", data), [4 if first else 3])
                            checked += 1
        self.assertEqual(checked, 144)
        for encoding in (b"raw_unicode_escape", b"unicode_escape"):  # here decoding itself makes a carriage return, inside a string
            data = b"# coding: " + encoding + b" \xe9\nx = '\\u000d'\n"
            try:
                ast.parse(data)
            except SyntaxError:
                continue  # Python 3.14 refuses such a file, 3.12 compiles it
            with self.subTest(data=data):
                self.assertEqual(launch_lines("x.PY", data), [])
                self.assertEqual(launch_lines("x.PY", data + run.encode("ascii")), [3])

    def test_python_text_that_launches_nothing_is_not_flagged(self) -> None:
        for sample in ('"""Run: {p} -3 x\n{p} -3 y\n"""', '# {p} -3 x', 'print("run {p} -3 x")', 'KNOWN = {{"python", "{p}"}}',
                       'subprocess.run([sys.executable, "x.{p}"])', 'EXT = ("sh", "{p}")', 'parts.append("{p} -3 x")', 'x = "happy"'):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertEqual(launch_lines("x." + self.P, code.encode("ascii")), [])

    def test_script_launches_are_found(self) -> None:
        for sample in ("& {p} -3 x", "{p} -3 x", "$x = {p} -3.13", "$x = (& {p} -3 -c 'x')", "& '{p}' x", "Get-Command {p}.exe -EA 0",
                       "Get-Command -Name '{p}'", "Start-Process {p} -Arg x", "Start-Process -FilePath {p}.exe", "[string]$Python = '{p}',",
                       "@{p} -3 %*", "call {p}.exe x", 'start "" /min {p} -3 x', "if ($a) {{ {p} $s }}", "& C:\\Windows\\{p}.exe x", "& {P} -3 x",
                       "& {p}.exe `\n  -3 x", "{p}.exe", "& {p}", "{p}.exe | more", "$x = ({p}.exe)", "Start-Process -FilePath:{p}.exe -ArgumentList '-3'", "command {p} -3 x",
                       "if exist setup.{p} {p} -3 setup.{p}", "PYTHONUTF8=1 {p} -3 x", "time {p} x.{p}", 'cmd /c "{p} -3 x"', "bash -c '{p} -3 x'",
                       "Start-Process cmd.exe -ArgumentList '/c {p} -3 x'", "if ($true) {{ {p} }}", 'Write-Host "$({p})"', 'cmd /c "if exist . {p}"',
                       "Write-Host $({p})", "echo x $({p}) y", "Write-Host 'x'; if ($true) {{ {p} }}", "Write-Host (Invoke-Command {{ {p} }})",
                       "Write-Host (cmd /c 'if exist . {p}')", "Write-Host 'x' @(& {{ {p} }})", "Write-Host ('a') (& {{ {p} }})", "Write-Host ('a' + (& {{ {p} }}))",'throw "a $(if (1) {{ {p} }})"'):
            code = sample.format(p=self.P, P=self.P.upper())
            with self.subTest(code=code):
                self.assertEqual(launch_lines("x.ps1", ("\n" + code).encode("utf-8")), [2])

    def test_script_text_that_launches_nothing_is_not_flagged(self) -> None:
        for sample in ("# {p} -3 x", "<#\n{p} -3 x\n#>", "rem {p} -3 x", ":: {p} -3 x", "Join-Path $r 'x.{p}'", "$px -gt 1 -or ${p} -gt 2",
                       "& ${p} $script", "Write-Host 'run {p} -3 x'", "echo {p} -3 x",
                       "'(?i)^(python|{p})$'", "'ps1|{p}|cmd'", "'install manager ({p})'", "Write-Host 'Run C:\\Windows\\{p}.exe -3 x'",
                       "Get-Date # then {p} -3 x", "Get-Date # example: Start-Process {p}.exe", 'Write-Host "use {p} -3 x"', "if ($n -eq '{p}.exe') {{ 1 }}", "cat <<'PY'\n1\nPY", "check: {p} -3 -m pytest x",
                       "Write-Host '{{ {p} }}'", "Write-Host '$({p})'", "Write-Host 'if exist . {p}'", 'echo "if exist . {p}"', 'throw "use {{ {p} }}"',
                       'Write-Host "example: `$({p})"', "Write-Host ('{{ {p} }}')", "Write-Host ('$({p})')", "Write-Host ('if exist . {p}')",
                       "Write-Host ('a {{0}} ' -f $n) ('use ' + \"{{ {p} }}\")","Write-Host ('Run C:\\Windows\\{p}.exe -3 x')"):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertEqual(script_launch_lines(code), [])

    def test_the_powershell_scanner_and_the_encoding_of_a_script(self) -> None:
        run = f"& {self.P} -3 x"
        for code, line in ((f'Write-Host "read `" # example"; {run}', 1), (f"Write-Host '<#'\n{run}\nWrite-Host '#>'", 2), (f"Write-Host ({self.P})", 1),
                           (f"Write-Host ({self.P}.exe) x", 1), (f"$a = \"$(\"x # y\")\"; {run}", 1), (f"$a = @'\n# don't\n'@\n{run}", 4),
                           (f"if ($a) {{ throw 'x' }} else {{ {self.P} }}", 1), (f"Write-Host ('a' + ({self.P}))", 1), (f"$a = 1; Write-Host ({self.P})", 1),
                           (f"Write-Host (cmd /c '{self.P} -3 x')", 1), (f"$a = 'x; echo '; & '{self.P}' -3 'x'", 1), (f'$a = @"\n"@; {run}', 2), (f"a#b; {run}", 1), (f"Write-Host a=#b; {run}", 1), (f"echo 'a'#b; {run}", 1),
                           (f"Write-Output 'print(1)' | {self.P}", 1), (f"rem; {run}", 1), (f"Write-Output '{self.P}' | % {{ & $_ -3 x }}", 1)):
            for encoding in ("utf-8", "utf-8-sig", "utf-16", "utf-32"):
                for end in ("\n", "\r\n", "\r"):
                    with self.subTest(code=code, encoding=encoding, end=end):
                        self.assertEqual(launch_lines("x.ps1", code.replace("\n", end).encode(encoding)), [line])
        self.assertEqual(launch_lines("x.ps1", codecs.BOM_UTF16_BE + run.encode("utf-16-be")), [1])
        for code in (f"$n = 1; Write-Host ('{{ {self.P} }}' + $x['a'])", f"Write-Host '{self.P}'", f"Write-Host 'C:\\Windows\\{self.P}.exe'",
                     f"Write-Host '<# '; <# {run} #>", f"$a = @'\n# {run}\n'@", f"Write-Host 'use Start-Process {self.P}.exe -ArgumentList --help'",
                     f"$a -match 'ps1|{self.P}'"):
            with self.subTest(code=code):
                self.assertEqual(launch_lines("x.ps1", code.encode("utf-8")), [])
        self.assertEqual(launch_lines("x.sh", f"echo '<#'\n{self.P} -3 x\necho '#>'\n".encode("ascii")), [2])

    @unittest.skipUnless(PWSH, "needs pwsh")
    def test_comments_are_where_powershell_sees_them(self) -> None:
        """The oracle is PowerShell's own tokenizer, over every tracked PowerShell file and over generated statements."""
        parts = ["'#'", "'a''# b'", '"`" # x"', '"a""# b"', '"$(\'#\') # c"', '"$("# d" + "e") # f"', "'<#'", "<# g ' #>", "a#b", "$x[0]", "('#')",
                 "@'\n# h '\n'@", '@"\n# i " $(\'j\')\n"@', "\u2018# k\u2019", "\u201c# l\u201e", "# m", "`# n", '""', "''", "@{a=1}"]
        texts = [script_text((ROOT / rel).read_bytes()) for rel in tracked_files() if rel.lower().endswith((".ps1", ".psm1")) and (ROOT / rel).is_file()]
        texts = [t.replace("\r\n", "\n") for t in texts] + [f"echo {a}{sep}{b}\n{c} # z" for a in parts for b in parts for c in ("$y = 1", "echo 'o'")
                                                            for sep in (" ", "\n", "; ")]
        ask = ("$texts = [Console]::In.ReadToEnd() | ConvertFrom-Json; ConvertTo-Json -Compress -Depth 4 @(foreach ($t in $texts) { $k = $null; $e = $null; "
               "$null = [Management.Automation.Language.Parser]::ParseInput($t, [ref]$k, [ref]$e); $todo = [Collections.Generic.Queue[object]]::new(); "
               "foreach ($x in $k) { $todo.Enqueue($x) }; $found = @(while ($todo.Count) { $x = $todo.Dequeue(); if ($x.Kind -eq 'Comment') { $x.Extent.StartOffset }; "
               "if ($x -is [Management.Automation.Language.StringExpandableToken]) { foreach ($n in $x.NestedTokens) { $todo.Enqueue($n) } } }); "
               "[pscustomobject]@{ bad = $e.Count; at = @($found | Sort-Object) } })")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", ask], input=json.dumps(texts), capture_output=True,
                              text=True, encoding="ascii", timeout=120, creationflags=no_window_flags())
        self.assertEqual(done.returncode, 0, done.stderr)
        answers = json.loads(done.stdout)
        self.assertEqual(len(answers), len(texts))
        wrong, judged = [], 0
        for text, answer in zip(texts, answers):
            if answer["bad"] or not text.isascii() and any(ord(c) > 0xffff for c in text):  # PowerShell counts such a character twice
                continue
            judged += 1
            ours = [start for start, _ in powershell_spans(text.translate(POWERSHELL_ASCII))[0]]
            if ours != answer["at"]:
                wrong.append((text[:60], sorted(set(ours) ^ set(answer["at"]))[:3]))
        self.assertGreater(judged, 1500)
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {judged}")

    @unittest.skipUnless(PWSH, "needs pwsh")
    def test_a_message_is_read_as_powershell_reads_it(self) -> None:
        """The oracle is PowerShell's own parser: does the statement hold a command named py?"""
        single, double = "'\u2018\u2019\u201a\u201b", '"\u201c\u201d\u201e'
        strings = [a + inner + b for own, other in ((single, double), (double, single)) for a in own for b in own
                   for inner in ("a", f"{{ {self.P} }}", f"$({self.P})", f"a{other[-1]}b", f"a{own[0]}{own[-1]}b")]
        joins = [" + ", f" + $({self.P}) + "] + [f" + {v} + " for v in ("$env:OS", "${a b}", "${env:OS}", "$script:x", "$x.Name", "$x[0]", "$x['a']", "$?")]
        frames = ("Write-Host ({})", "Write-Host {}", "$n = 1; Write-Host ({})", "if ($n) {{ Write-Host {} }} else {{ 2 }}")
        codes = [frame.format(first + join + last) for frame in frames for first in strings[::1 if frame[0] == "W" else 7] for join in joins
                 for last in ("'b'", "\u2018b\u2019", f"\u201c{{ {self.P} }}\u201d")]
        ask = ("$codes = [Console]::In.ReadToEnd() | ConvertFrom-Json; $n = 'p' + 'y'; ConvertTo-Json -Compress @(foreach ($c in $codes) { $e = $null; "
               "$ast = [Management.Automation.Language.Parser]::ParseInput($c, [ref]$null, [ref]$e); if ($e.Count) { -1 } else { "
               "$ast.FindAll({ $args[0] -is [Management.Automation.Language.CommandAst] -and $args[0].GetCommandName() -eq $n }, $true).Count } })")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", ask], input=json.dumps(codes), capture_output=True,
                              text=True, encoding="ascii", timeout=120, creationflags=no_window_flags())
        self.assertEqual(done.returncode, 0, done.stderr)
        counts = json.loads(done.stdout)
        self.assertEqual((len(counts), counts.count(-1)), (len(codes), 0))
        self.assertTrue(0 in counts and 1 in counts)
        wrong = [code for code, count in zip(codes, counts) if bool(launch_lines("x.ps1", code.encode("utf-8"))) != bool(count)]
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {len(codes)}")

    def test_a_curly_quote_is_a_quote_only_in_powershell(self) -> None:
        message = f"Write-Host ('a\u2019 + $({self.P}) + \u2018b')"
        self.assertEqual(launch_lines("x.PSM1", message.encode("utf-8")), [1])
        self.assertEqual(launch_lines("x.ps1", f"Start-Process \u2013FilePath {self.P}".encode("utf-8")), [1])
        shell = f"echo \u2018$({self.P})\u2019"
        for rel in ("x.sh", ".github/hooks/pre-push"):
            self.assertEqual(launch_lines(rel, shell.encode("utf-8")), [1], rel)
        for argv in (["pwsh", "-Command", message], ["bash", "-c", shell]):  # a text whose shell is not known is read both ways
            self.assertEqual(json_launches({"argv": argv}), 1, argv)

    def test_two_launches_on_one_line_count_twice(self) -> None:
        one = f"$launcher = Get-Command -Name '{self.P}.exe' -CommandType Application"
        self.assertEqual(launch_lines("x.ps1", one.encode()), [1])
        self.assertEqual(launch_lines("x.ps1", f"{self.P} -3 -c 'print(1)' | Out-Null; {one}".encode()), [1, 1])
        self.assertEqual(launch_lines("x.ps1", f"{self.P}; {self.P};".encode()), [1, 1])
        two = f'run(["{self.P}", "a"]); run(["{self.P}", "b"])'
        self.assertEqual(launch_lines("x." + self.P, two.encode()), [1, 1])

    def test_a_json_argv_is_found(self) -> None:
        self.assertEqual(json_launches({"commands": [{"argv": [self.P, "-3", "x"]}, {"argv": ["python", self.P]}]}), 1)
        for argv in (["cmd.exe", "/c", self.P, "-3", "x"], ["cmd", "/d", "/c", f"{self.P} -3 x"], ["env", self.P, "x"], ["pwsh", "-Command", f"& {self.P} -3 x"],
                     ["cmd.exe", "/c", f"if exist . {self.P}"]):
            with self.subTest(argv=argv):
                self.assertEqual(json_launches({"argv": argv}), 1)
        self.assertEqual(json_launches({"argv": ["bash", "-c", f'echo "if exist . {self.P}"']}), 0)


@unittest.skipUnless(os.name == "nt" and PWSH, "needs Windows and pwsh")
class ResolverTests(unittest.TestCase):
    FAKE_VERSION = ("function Get-RepoPythonMinor([string]$Exe) { if ([IO.File]::Exists($Exe) -and [IO.FileInfo]::new($Exe).Length) "
                    "{ return [int][regex]::Match($Exe, 'core-3\\.(\\d+)').Groups[1].Value }; return -1 }; ")

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="repo python ")
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def pwsh(self, command: str, **env: str) -> subprocess.CompletedProcess:
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], capture_output=True, text=True,
                              timeout=120, env={**os.environ, **env}, creationflags=no_window_flags())

    def resolve(self, local_app_data: str, prelude: str = "", fake: bool = True) -> dict:
        # LOCALAPPDATA is set inside the shell, so its own startup sees the real one
        done = self.pwsh(f"{prelude}. '{HELPER}'; {self.FAKE_VERSION if fake else ''}$env:LOCALAPPDATA = $env:RP_LAD; Resolve-RepoPython | ConvertTo-Json -Compress",
                         RP_LAD=local_app_data)
        self.assertEqual(done.returncode, 0, done.stderr)
        return json.loads(done.stdout)

    def test_the_highest_64_bit_pythoncore_wins(self) -> None:
        python = self.tmp / "Python"
        for name in ("pythoncore-3.9-64", "pythoncore-3.14-64", "pythoncore-3.15-32", "pythoncore-3.16t-64", "pythoncore-3.17-arm64", "bin"):
            (python / name).mkdir(parents=True)
            (python / name / "python.exe").write_bytes(b"MZ")
            (python / name / "python3.exe").write_bytes(b"")
        for minor in (9, 14, 18, 99):
            (python / f"pythoncore-3.{minor}-64").mkdir(exist_ok=True)  # 3.18 has no python.exe in it
            (python / f"pythoncore-3.{minor}-64" / f"python3{minor}.dll").write_bytes(b"MZ")
        (python / "pythoncore-3.99-64" / "python.exe").write_bytes(b"")  # an unfinished install
        # Windows CI may spell TEMP with an 8.3 alias. The resolver returns the full path.
        want = str((python / "pythoncore-3.14-64" / "python.exe").resolve(strict=True))
        self.assertEqual(self.resolve(str(self.tmp)), {"Exe": want, "Lead": [], "Fallback": False, "Path": want})

    def test_without_a_runtime_the_answer_is_py_3(self) -> None:
        (self.tmp / "Python" / "bin").mkdir(parents=True)
        (self.tmp / "Python" / "bin" / "python3.exe").write_bytes(b"")
        for label, value in (("no pythoncore", str(self.tmp)), ("unset", ""), ("relative", "AppData"), ("drive-relative", "C:AppData"), ("unc", r"\\h\s")):
            with self.subTest(label):
                got = self.resolve(value)
                self.assertEqual((got["Exe"], got["Lead"], got["Fallback"]), ("p" + "y", ["-3"], True))

    def fake_runtime(self, minor: int) -> None:
        core = self.tmp / "Python" / f"pythoncore-3.{minor}-64"
        core.mkdir(parents=True)
        (core / "python.exe").write_bytes(b"MZ")
        (core / f"python3{minor}.dll").write_bytes(b"MZ")

    def test_a_runtime_without_its_dll_leaves_the_next_one(self) -> None:
        self.fake_runtime(12)
        self.fake_runtime(14)
        dll = self.tmp / "Python" / "pythoncore-3.14-64" / "python314.dll"

        def chosen() -> str:
            return Path(self.resolve(str(self.tmp))["Exe"]).parent.name

        self.assertEqual(chosen(), "pythoncore-3.14-64")
        dll.write_bytes(b"")
        self.assertEqual(chosen(), "pythoncore-3.12-64", "an empty DLL")
        dll.unlink()
        self.assertEqual(chosen(), "pythoncore-3.12-64", "no DLL")
        dll.mkdir()
        self.assertEqual(chosen(), "pythoncore-3.12-64", "a directory of that name")
        dll.rmdir()
        try:
            os.symlink(self.tmp / "Python" / "pythoncore-3.12-64" / "python312.dll", dll)
        except OSError as error:
            self.skipTest(f"no right to create a symbolic link: {error}")
        self.assertEqual(chosen(), "pythoncore-3.12-64", "a linked DLL")

    def test_a_second_colon_makes_no_profile_path(self) -> None:
        # Combining C:\ with "Z:" gives Z:, so such a value would lead the path walk to another drive.
        for local in ("C:\\Z:\\Profiles\\alice", "C:\\Profiles\\a:b", "C:\\Profiles\\Z:"):
            with self.subTest(local):
                done = self.pwsh(f". '{HELPER}'; $env:LOCALAPPDATA = $env:RP_LAD; $script:walked = @(); "
                                 "function Get-RepoPythonDriveType { 'Fixed' }; function Test-RepoPythonPlain($Path) { $script:walked += $Path; $false }; "
                                 "$rp = Resolve-RepoPython; '{0} {1}' -f $rp.Fallback, $script:walked.Count", RP_LAD=local)
                self.assertEqual(done.stdout.split(), ["True", "0"], done.stderr)

    def test_a_runtime_below_3_10_is_left_to_the_callers_own_chain(self) -> None:
        self.fake_runtime(9)
        self.assertTrue(self.resolve(str(self.tmp))["Fallback"])
        self.fake_runtime(10)
        self.assertFalse(self.resolve(str(self.tmp))["Fallback"])

    def test_a_network_drive_is_never_listed(self) -> None:
        self.fake_runtime(14)
        done = self.pwsh(f". '{HELPER}'; {self.FAKE_VERSION}$env:LOCALAPPDATA = $env:RP_LAD; Get-RepoPythonDriveType $env:RP_LAD; "
                         "function Get-RepoPythonDriveType { 'Network' }; (Resolve-RepoPython).Fallback", RP_LAD=str(self.tmp))
        self.assertEqual(done.stdout.split(), ["Fixed", "True"], done.stderr)

    def test_a_linked_directory_is_never_read(self) -> None:
        import _winapi
        self.fake_runtime(14)
        python = self.tmp / "Python"
        for label, link, target in (("the root", self.tmp / "a" / "Python", python),
                                    ("a runtime", self.tmp / "b" / "Python" / "pythoncore-3.14-64", python / "pythoncore-3.14-64")):
            with self.subTest(label):
                link.parent.mkdir(parents=True)
                _winapi.CreateJunction(str(target), str(link))
                self.assertTrue(self.resolve(str(self.tmp / ("a" if label == "the root" else "b")))["Fallback"])
        self.assertFalse(self.resolve(str(self.tmp))["Fallback"])

    def test_a_link_above_the_profile_is_never_followed(self) -> None:
        import _winapi
        core = self.tmp / "real" / "Local" / "Python" / "pythoncore-3.14-64"
        core.mkdir(parents=True)
        (core / "python.exe").write_bytes(b"MZ")
        (core / "python314.dll").write_bytes(b"MZ")
        _winapi.CreateJunction(str(self.tmp / "real"), str(self.tmp / "profile"))
        self.assertFalse(self.resolve(str(self.tmp / "real" / "Local"))["Fallback"])
        self.assertTrue(self.resolve(str(self.tmp / "profile" / "Local"))["Fallback"])

    def test_a_linked_python_exe_is_not_a_runtime(self) -> None:
        core = self.tmp / "Python" / f"pythoncore-3.{sys.version_info[1]}-64"
        core.mkdir(parents=True)
        shutil.copyfile(Path(sys.base_prefix) / f"python3{sys.version_info[1]}.dll", core / f"python3{sys.version_info[1]}.dll")
        try:
            os.symlink(Path(sys.base_prefix) / "python.exe", core / "python.exe")
        except OSError as error:
            self.skipTest(f"no right to create a symbolic link: {error}")
        self.assertTrue(self.resolve(str(self.tmp), fake=False)["Fallback"])

    def test_a_runtime_that_disappears_leaves_the_next_one(self) -> None:
        self.fake_runtime(12)
        self.fake_runtime(14)
        gone = self.tmp / "Python" / "pythoncore-3.14-64"
        prelude = "$ErrorActionPreference = 'Stop'; "
        vanish = f"function Get-RepoPythonMinor([string]$Exe) {{ if ([IO.Directory]::Exists('{gone}')) {{ [IO.Directory]::Delete('{gone}', $true) }}; return 12 }}; "
        done = self.pwsh(f"{prelude}. '{HELPER}'; {vanish}$env:LOCALAPPDATA = $env:RP_LAD; (Resolve-RepoPython).Exe", RP_LAD=str(self.tmp))
        self.assertEqual((done.returncode, Path(done.stdout.strip()).parent.name), (0, "pythoncore-3.12-64"), done.stderr)
        self.assertFalse(gone.exists())

    def test_only_a_whole_python_exe_is_a_runtime(self) -> None:
        base, minor = Path(sys.base_prefix), sys.version_info[1]
        exe = (base / "python.exe").read_bytes()
        core = self.tmp / "Python" / f"pythoncore-3.{minor}-64"
        core.mkdir(parents=True)
        dll = (base / f"python3{minor}.dll").read_bytes()
        (core / f"python3{minor}.dll").write_bytes(dll)
        for label, data, fallback in (("python.exe", exe, False), ("the DLL", dll, True),
                                      ("cut off", exe[:len(exe) // 2], True)):
            with self.subTest(label):
                (core / "python.exe").write_bytes(data)
                self.assertEqual(self.resolve(str(self.tmp), fake=False)["Fallback"], fallback)

    def test_a_file_that_is_not_that_python_is_not_a_runtime(self) -> None:
        self.fake_runtime(14)  # two bytes, as a cut-off install leaves
        self.assertTrue(self.resolve(str(self.tmp), fake=False)["Fallback"])
        done = self.pwsh(f". '{HELPER}'; Get-RepoPythonMinor $env:RP_EXE", RP_EXE=sys.executable)
        self.assertEqual(done.stdout.strip(), str(sys.version_info[1]), done.stderr)

    def test_startup_output_is_not_taken_for_the_interpreter_path(self) -> None:
        banner = self.tmp / "banner"
        banner.mkdir()
        (banner / "sitecustomize.py").write_text(
            "import atexit, sys\nprint(sys.prefix + '\\\\LICENSE.txt')\nprint('REPO_PYTHON=' + __file__)\nprint('Python startup complete', end='')\n"
            "atexit.register(print, __file__)\natexit.register(print, 'REPO_PYTHON=' + __file__)\n", encoding="ascii")
        relay = self.tmp / "relay.py"
        relay.write_text("import subprocess, sys\nsys.exit(subprocess.run([sys.executable, *sys.argv[2:]]).returncode)\n", encoding="ascii")
        shim = self.tmp / "shim.cmd"
        shim.write_text(f'@echo off\nset "PYTHONPATH={banner}"\n"{sys.executable}" -I -S "{relay}" %*\n', encoding="ascii")
        done = self.pwsh(f". '{HELPER}'; $env:LOCALAPPDATA = ''; "
                         "function Get-Command { [pscustomobject]@{ Source = $env:RP_SHIM } }; Get-RepoPythonPath", RP_SHIM=str(shim))
        self.assertEqual(done.stdout.strip().lower(), sys.executable.lower(), done.stderr)
        shim.write_text(shim.read_text(encoding="ascii") + "exit /b 3\n", encoding="ascii")  # a launcher that failed proves nothing
        done = self.pwsh(f". '{HELPER}'; $env:LOCALAPPDATA = ''; "
                         "function Get-Command { [pscustomobject]@{ Source = $env:RP_SHIM } }; Get-RepoPythonPath", RP_SHIM=str(shim))
        self.assertEqual(done.stdout.strip(), "", done.stderr)

    def test_the_launcher_may_be_a_wrapper_and_the_path_may_hold_any_character(self) -> None:
        launcher = "p" + "y"
        exe = self.tmp / "\u5de5\u5177 caf\xe9" / "python.exe"  # CP1252 has no character for the first two
        exe.parent.mkdir()
        exe.write_bytes(b"MZ")
        (self.tmp / "fake.py").write_text(f"import sys\ncode = sys.argv[3]\nsys.executable = {ascii(str(exe))}\ndel sys.argv[1:4]\nexec(code)\n", encoding="ascii")
        (self.tmp / f"{launcher}.cmd").write_text(f'@"{sys.executable}" "%~dp0fake.py" %*\n', encoding="ascii")
        for encoding in ("cp1252", "utf-16-le"):
            with self.subTest(encoding):
                done = self.pwsh(f". '{HELPER}'; $env:LOCALAPPDATA = ''; $env:PATH = $env:RP_DIR; $rp = Resolve-RepoPython; $p = Get-RepoPythonPath; "
                                 "\"$($rp.Exe) $([IO.Path]::GetFileName($rp.Path)) $($p -ceq $env:RP_EXE)\"",
                                 RP_DIR=str(self.tmp), RP_EXE=str(exe), PYTHONIOENCODING=encoding)
                self.assertEqual(done.stdout.split(), [launcher, f"{launcher}.cmd", "True"], done.stderr)

    def test_path_is_empty_when_the_launcher_is_missing_too(self) -> None:
        self.assertEqual(self.resolve("", "$env:PATH = ''; ")["Path"], "")

    def test_the_interpreter_path_is_a_real_python_3(self) -> None:
        done = self.pwsh(f". '{HELPER}'; $p = Get-RepoPythonPath; & $p -c 'import sys; print(sys.version_info[0])'")
        self.assertEqual((done.returncode, done.stdout.strip()), (0, "3"), done.stderr)


@functools.cache
def runtime_found() -> bool:
    """Does the helper itself find a runtime here? Then the launcher rows run without py on PATH: only a direct launch can pass there."""
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f". '{HELPER}'; (Resolve-RepoPython).Fallback"],
                          capture_output=True, text=True, timeout=120, creationflags=no_window_flags())
    return done.stdout.strip() == "False"


# What each fake target does: print its interpreter and arguments, then leave with 7.
ECHO = "import json, sys\nprint('ECHO=' + json.dumps([sys.executable, sys.argv[1:]]))\n"


@unittest.skipUnless(os.name == "nt" and PWSH, "needs Windows and pwsh")
class ChangedLauncherTests(unittest.TestCase):
    """Real launchers copied into a scratch checkout, each with a fake Python target beside it."""

    ODD = ["two words", 'a "quoted" word', "", "tail\\"]

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="py launch ")
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name).resolve() / "repo"
        self.put("tools/Resolve-RepoPython.ps1")

    def put(self, rel: str, text: str | None = None) -> Path:
        path = self.repo / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes((ROOT / rel).read_bytes() if text is None else text.encode("ascii"))
        return path

    def launch(self, command: str, code: int = 7) -> list:
        """Run a launcher; its exit code must be the child's. Returns the arguments the child saw."""
        odd = ", ".join("'" + a + "'" for a in self.ODD)
        script = f"$ErrorActionPreference = 'Stop'\n$odd = @({odd})\n{command}\nexit $LASTEXITCODE\n"
        runner = self.repo / "runner.ps1"
        runner.write_text(script, encoding="ascii")
        env = dict(os.environ)
        if runtime_found():
            env["PATH"] = os.path.join(os.environ["SystemRoot"], "System32")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner)], capture_output=True, text=True, timeout=120,
                              cwd=self.repo, env=env, creationflags=no_window_flags())
        self.assertEqual(done.returncode, code, done.stdout + done.stderr)
        exe, argv = json.loads(next(line for line in done.stdout.splitlines() if line.startswith("ECHO=")).removeprefix("ECHO="))
        self.assertNotIn("\\windowsapps\\", exe.lower())
        return argv

    def test_the_helper_passes_arguments_and_the_exit_code_through(self) -> None:
        self.put("echo target.py", ECHO + "sys.exit(7)\n")
        argv = self.launch(". ./tools/Resolve-RepoPython.ps1\n$rp = Resolve-RepoPython\n$lead = @($rp.Lead)\n& $rp.Exe @lead 'echo target.py' @odd")
        self.assertEqual(argv, self.ODD)

    def test_doctrine_brief(self) -> None:
        self.put("tools/coordination/Get-DoctrineBrief.ps1")
        self.put("tools/coordination/get_doctrine_brief.py", ECHO + "sys.exit(7)\n")
        argv = self.launch("& ./tools/coordination/Get-DoctrineBrief.ps1 -DoctrineRepo $odd[1] -Ref $odd[2] -OutFile $odd[0]")
        self.assertEqual(argv, ["--repo", self.ODD[1], "--ref", "", "-o", self.ODD[0]])

    def test_coordination_heartbeat(self) -> None:
        self.put("tools/coordination/coordination-heartbeat.ps1")
        self.put("tools/coordination/coordination_watchdog.py", ECHO + "sys.exit(7)\n")
        argv = self.launch("& ./tools/coordination/coordination-heartbeat.ps1 -Once -RepoRoot $odd[1]")
        self.assertEqual(argv, ["--repo-root", self.ODD[1]])

    def test_the_heartbeat_loop_resolves_python_for_every_run(self) -> None:
        self.put("tools/coordination/coordination-heartbeat.ps1")
        self.put("tools/coordination/coordination_watchdog.py", "import sys\nprint('OPT=%d' % sys.flags.optimize)\n")
        self.put("tools/Resolve-RepoPython.ps1", "function Resolve-RepoPython { $n = [int]$env:HB_N; $env:HB_N = $n + 1\n"
                 f"  return [pscustomobject]@{{ Exe = '{sys.executable}'; Path = '{sys.executable}'; Fallback = $false; Lead = @('-O') * $n }} }}\n")
        runner = self.put("runner.ps1", "$script:naps = 0\nfunction Start-Sleep { if (++$script:naps -ge 2) { exit 7 } }\n"
                          "& ./tools/coordination/coordination-heartbeat.ps1 -RepoRoot .\nexit $LASTEXITCODE\n")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner)], capture_output=True, text=True, timeout=120,
                              cwd=self.repo, creationflags=no_window_flags())
        self.assertEqual((done.returncode, done.stdout.split()), (7, ["OPT=0", "OPT=1"]), done.stderr)

    def test_closeout_cli(self) -> None:
        self.put("tools/closeout/Invoke-CloseoutCli.ps1")
        self.put("tools/repo_hygiene/__init__.py", "")
        self.put("tools/repo_hygiene/brokered_closeout.py", ECHO + "def bounded_closeout_cli_main(argv):\n    return 7\n")
        argv = self.launch("try { & ./tools/closeout/Invoke-CloseoutCli.ps1 -RepoRoot . -Arguments $odd } catch { "
                           "if (\"$_\" -match 'exit code (\\d+)') { exit [int]$Matches[1] }; throw }")
        self.assertEqual(argv, ["--repo-root", ".", "--", *self.ODD])

    def test_output_budget(self) -> None:
        self.put("tools/gates/compare-output-budget.ps1")
        self.put("tools/gates/output_budget.py", ECHO + "sys.exit(7)\n")
        sha, digest = "a" * 40, "A" * 64
        argv = self.launch("& ./tools/gates/compare-output-budget.ps1 -RepoRoot . -SpecPath 'my spec.json' "
                           f"-BaselineExe $odd[1] -BaselineCommit {sha} -BaselineSha256 {digest} -CandidateExe $odd[0] -CandidateCommit {sha} -CandidateSha256 {digest}")
        self.assertEqual(argv[:3], ["preflight", "--spec", str(self.repo / "my spec.json")])
        self.assertEqual(argv[argv.index("--baseline-exe") + 1], self.ODD[1])
        self.assertEqual(argv[argv.index("--candidate-exe") + 1], self.ODD[0])

    def test_output_budget_resolves_python_again_after_the_long_collection(self) -> None:
        self.put("tools/gates/compare-output-budget.ps1")
        self.put("tools/gates/output_budget.py", "import sys\nprint(sys.argv[1], sys.flags.optimize)\n")
        self.put("tools/Resolve-RepoPython.ps1", "function Resolve-RepoPython { $n = [int]$env:OB_N; $env:OB_N = $n + 1\n"
                 f"  return [pscustomobject]@{{ Exe = '{sys.executable}'; Path = '{sys.executable}'; Fallback = $false; Lead = @('-O') * $n }} }}\n")
        sha, digest = "a" * 40, "A" * 64
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(self.repo / "tools/gates/compare-output-budget.ps1"),
                               "-RepoRoot", ".", "-EvidencePath", "e.json", "-BaselineExe", "b.exe", "-BaselineCommit", sha, "-BaselineSha256", digest,
                               "-CandidateExe", "c.exe", "-CandidateCommit", sha, "-CandidateSha256", digest],
                              capture_output=True, text=True, timeout=120, cwd=self.repo, creationflags=no_window_flags())
        self.assertEqual((done.returncode, done.stdout.split()), (0, ["preflight", "0", "evaluate", "1"]), done.stderr)


if __name__ == "__main__":
    sys.exit(unittest.main())
