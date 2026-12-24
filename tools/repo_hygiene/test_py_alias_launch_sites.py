"""PY-ALIAS-SITES-SYS-EXECUTABLE-1: tracked code starts Python directly, never through the `py` launcher.

On a host where `py` is only the app-execution alias WindowsApps\\py.exe, every launch through it makes the Windows service AppXSvc keep
about 1.44 MiB for good. Python code starts ``sys.executable``; PowerShell takes its interpreter from tools/Resolve-RepoPython.ps1, whose
fallback is `py -3` on a host with no installed runtime.

The guard reads every tracked .py, .ps1, .psm1, .cmd, .bat and .sh file, the extensionless git hooks and closeout.config.json. A new
launch through `py` fails with its file and line. ALLOWED holds what remains: an exact count and a reason per file, so a removed site has
to leave the table too. It is a spelling check, not a data-flow analysis: a program name assembled at run time is out of its reach.
Text that only shows a command (a docstring, a comment, a one-line message) is not a launch.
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

# path -> (number of launches, why they stay)
ALLOWED = {
    "tools/Resolve-RepoPython.ps1": (2, "the shared resolver itself: its fallback on a host with no installed runtime"),
    "tools/dependencies/update-python-locks.ps1": (1, "asks the launcher for the exact .python-version minor; by hand or hosted, after `python`"),
    "tools/factory/capture-github-acceptance.ps1": (1, "defaults to the exact 3.13 runtime through -PythonArguments; by hand, -Python overrides it"),
    "tools/profiling/bachelor/playback-attr-3-cuda-job.ps1": (1, "text of the emitted venue job: it runs on the venue host, where the helper does not travel"),
    "tools/workstation/Setup-MlvWorkstation.ps1": (7, "installs and checks the Python install manager itself; runs from C:\\ProgramData, without the helper"),
    "tools/repo_hygiene/runtime_floor_suites.py": (2, "last resort for an exact minor that has no pythoncore directory"),
    "tests/coordination/test_doctrine_outbox_routes.py": (1, "an argv handed to the route parser under test; never launched"),
    "tools/repo_hygiene/test_runtime_floor_suites.py": (1, "a task record's argv_prefix; never launched"),
    "tools/repo_hygiene/test_venue_package_ffmpeg_layout.py": (1, "a which() capability check; nothing is launched"),
    "tools/repo_hygiene/test_mlv_never_authorized.py": (1, "a command text handed to the hook under test; never run"),
    "tools/repo_hygiene/test_py_alias_launch_sites.py": (0, "this guard's own samples are built at run time"),
}

PY = r"py(?:\.exe)?"
PY_NAME = re.compile(rf"^(?:.*[\\/])?{PY}$", re.I)
PY_COMMAND = re.compile(rf"^\s*(?:\"(?:[^\"]*[\\/])?{PY}\"|'(?:[^']*[\\/])?{PY}'|(?:[^\s\"']*[\\/])?{PY})\s+\S", re.I)
SCRIPT_SUFFIXES = (".ps1", ".psm1", ".cmd", ".bat", ".sh")
# Every pattern names the launcher token `at`, so one launch that two patterns see is counted once and two on one line are counted twice.
AT = rf"(?P<at>{PY})"
SCRIPT_PATTERNS = [re.compile(p, re.I | re.M) for p in (
    # the launcher as a quoted program name: & 'py', Get-Command "py.exe", $exe = 'py'
    rf"(?<![\w$])(['\"])(?:[^'\"\n]*[\\/])?{AT}\1",
    # the launcher in command position: `py -3 x`, `& py $x`, `(py -3 ...)`, `= py -3`
    rf"(?:^|[;&|({{=]|\b(?:call|start|then|do|else|exec|env|command|nohup)[ \t])[ \t]*@?{AT}[ \t]+[-$@\"'%\w./\\`^]",
    # the same with no argument; after a bracket or a bar only with .exe, because `ps1|py)` in a regex is a file type
    rf"(?:^|[&;]|[|({{=](?=[ \t]*py\.exe))[ \t]*@?{AT}(?=[ \t]*(?:$|[|;)}}]))",
    # `start "title" /min py -3 x`
    rf"^[ \t]*@?start[ \t][^\n]*[ \t]{AT}[ \t]",
    # the launcher as an unquoted parameter value
    rf"(?:(?:Start-Process|Get-Command|\bgcm|\bsaps)[ \t]+|-(?:FilePath|FileName|Name|Exe)(?:[ \t]+|:[ \t]*)){AT}(?![\w.])",
    # a full path to it
    r"[\\/](?P<at>py\.exe)\b",
)]
LAUNCH_CALLS = {"run", "Popen", "call", "check_call", "check_output", "system", "popen", "getoutput", "getstatusoutput", "which",
                "create_subprocess_exec", "create_subprocess_shell", "startfile", "execv", "execvp", "execl", "execlp", "spawnv", "spawnl"}


def _const(node: ast.AST | None) -> str:
    value = node.value if isinstance(node, ast.Constant) else None
    if isinstance(node, ast.JoinedStr) and node.values:
        return _const(node.values[0])
    if isinstance(value, bytes):
        return value.decode("latin-1")
    return value if isinstance(value, str) else ""


def script_launch_lines(text: str) -> list[int]:
    """The line of each launch or lookup of the py launcher in a PowerShell, batch or shell text (whole-line comments are skipped)."""
    text = text.replace("\r\n", "\n")
    text = re.sub(r"<#.*?#>", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    text = re.sub(r"(?im)^[ \t]*(?:#|::|@?rem\b).*$", "", text)
    return [text.count("\n", 0, at) + 1 for at in sorted({m.start("at") for p in SCRIPT_PATTERNS for m in p.finditer(text)})]


def python_launch_lines(text: str) -> list[int]:
    """The line of each place in a Python source that launches, or names as a program, the py launcher."""
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", SyntaxWarning)  # another file's escapes are not this guard's business
        tree = ast.parse(text)
    docstrings = {id(n.value) for n in ast.walk(tree) if isinstance(n, ast.Expr) and isinstance(n.value, ast.Constant)}
    names: dict[str, str] = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and _const(node.value):
            names.update({t.id: _const(node.value) for t in node.targets if isinstance(t, ast.Name) and PY_COMMAND.match(_const(node.value))})
    hits: set[tuple[int, int, int]] = set()  # line, column, and which line of a script text

    def hit(node: ast.expr, nth: int = 0) -> None:
        hits.add((node.lineno, node.col_offset, nth))

    for node in ast.walk(tree):
        if isinstance(node, (ast.List, ast.Tuple)) and node.elts and PY_NAME.match(_const(node.elts[0])):
            hit(node.elts[0])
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
            if func in LAUNCH_CALLS:
                for arg in [*node.args, *(k.value for k in node.keywords)]:
                    shown = names.get(arg.id, "") if isinstance(arg, ast.Name) else _const(arg)
                    if PY_NAME.match(shown) or PY_COMMAND.match(shown):
                        hit(arg)
        elif isinstance(node, ast.Constant) and id(node) not in docstrings and "\n" in _const(node):
            # a script written out from a string: a .cmd shim, a job body
            for nth, line in enumerate(_const(node).replace("\r\n", "\n").split("\n")):
                if PY_COMMAND.match(line):
                    hit(node, nth)
    return [line for line, _, _ in sorted(hits)]


def json_launches(value: object) -> int:
    """How many argv arrays in a JSON document start with the py launcher."""
    if isinstance(value, dict):
        return sum(json_launches(v) for v in value.values())
    if isinstance(value, list):
        own = bool(value) and isinstance(value[0], str) and bool(PY_NAME.match(value[0]))
        return int(own) + sum(json_launches(v) for v in value)
    return 0


def launch_lines(rel: str, data: bytes) -> list[int]:
    text = data.decode("utf-8-sig", "replace")
    if rel.endswith(".py"):
        return python_launch_lines(text)
    return script_launch_lines(text)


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
            lines = launch_lines(rel, path.read_bytes())
            allowed = ALLOWED.get(rel, (0, ""))[0]
            if len(lines) != allowed:
                problems.append(f"{rel}: {len(lines)} py launch(es), {allowed} allowed; on line {', '.join(map(str, lines)) or 'none'}")
        problems += [f"{rel}: in ALLOWED but not a tracked file" for rel in ALLOWED if rel not in seen]
        self.assertEqual(problems, [], "\nLaunch sys.executable from Python; take the interpreter from tools/Resolve-RepoPython.ps1 in "
                                       "PowerShell. A site that must stay needs a row with a reason in ALLOWED:\n" + "\n".join(problems))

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
                       'subprocess.run(["\\x70y", "-3", "x"])', 'subprocess.run(r\'"C:\\Program Files\\V\\{p}.exe" -3 x\')'):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertTrue(launch_lines("x." + self.P, code.encode("utf-8")))

    def test_python_text_that_launches_nothing_is_not_flagged(self) -> None:
        for sample in ('"""Run: {p} -3 x\n{p} -3 y\n"""', '# {p} -3 x', 'print("run {p} -3 x")', 'KNOWN = {{"python", "{p}"}}',
                       'subprocess.run([sys.executable, "x.{p}"])', 'EXT = ("sh", "{p}")', 'parts.append("{p} -3 x")', 'x = "happy"'):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertEqual(python_launch_lines(code), [])

    def test_script_launches_are_found(self) -> None:
        for sample in ("& {p} -3 x", "{p} -3 x", "$x = {p} -3.13", "$x = (& {p} -3 -c 'x')", "& '{p}' x", "Get-Command {p}.exe -EA 0",
                       "Get-Command -Name '{p}'", "Start-Process {p} -Arg x", "Start-Process -FilePath {p}.exe", "[string]$Python = '{p}',",
                       "@{p} -3 %*", "call {p}.exe x", 'start "" /min {p} -3 x', "if ($a) {{ {p} $s }}", "& C:\\Windows\\{p}.exe x", "& {P} -3 x",
                       "& {p}.exe `\n  -3 x", "{p}.exe", "& {p}", "{p}.exe | more", "$x = ({p}.exe)", "Start-Process -FilePath:{p}.exe -ArgumentList '-3'", "command {p} -3 x"):
            code = sample.format(p=self.P, P=self.P.upper())
            with self.subTest(code=code):
                self.assertEqual(launch_lines("x.ps1", ("\n" + code).encode("utf-8")), [2])

    def test_script_text_that_launches_nothing_is_not_flagged(self) -> None:
        for sample in ("# {p} -3 x", "<#\n{p} -3 x\n#>", "rem {p} -3 x", ":: {p} -3 x", "Join-Path $r 'x.{p}'", "$px -gt 1 -or ${p} -gt 2",
                       "& ${p} $script", "Write-Host 'run {p} -3 x'", "echo {p} -3 x",
                       "'(?i)^(python|{p})$'", "'ps1|{p}|cmd'", "'install manager ({p})'"):
            code = sample.format(p=self.P)
            with self.subTest(code=code):
                self.assertEqual(script_launch_lines(code), [])

    def test_two_launches_on_one_line_count_twice(self) -> None:
        one = f"$launcher = Get-Command -Name '{self.P}.exe' -CommandType Application"
        self.assertEqual(launch_lines("x.ps1", one.encode()), [1])
        self.assertEqual(launch_lines("x.ps1", f"{self.P} -3 -c 'print(1)' | Out-Null; {one}".encode()), [1, 1])
        self.assertEqual(launch_lines("x.ps1", f"{self.P}; {self.P};".encode()), [1, 1])
        two = f'run(["{self.P}", "a"]); run(["{self.P}", "b"])'
        self.assertEqual(launch_lines("x." + self.P, two.encode()), [1, 1])

    def test_a_json_argv_is_found(self) -> None:
        self.assertEqual(json_launches({"commands": [{"argv": [self.P, "-3", "x"]}, {"argv": ["python", self.P]}]}), 1)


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
        (python / "pythoncore-3.18-64").mkdir()  # no python.exe in it
        (python / "pythoncore-3.99-64").mkdir()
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

    def test_a_file_that_is_not_that_python_is_not_a_runtime(self) -> None:
        self.fake_runtime(14)  # two bytes, as a cut-off install leaves
        self.assertTrue(self.resolve(str(self.tmp), fake=False)["Fallback"])
        done = self.pwsh(f". '{HELPER}'; Get-RepoPythonMinor $env:RP_EXE", RP_EXE=sys.executable)
        self.assertEqual(done.stdout.strip(), str(sys.version_info[1]), done.stderr)

    def test_startup_output_is_not_taken_for_the_interpreter_path(self) -> None:
        banner = self.tmp / "banner"
        banner.mkdir()
        (banner / "sitecustomize.py").write_text(
            "import atexit, sys\nprint(sys.prefix + '\\\\LICENSE.txt')\nprint('Python startup complete', end='')\natexit.register(print, __file__)\n", encoding="ascii")
        relay = self.tmp / "relay.py"
        relay.write_text("import subprocess, sys\nsys.exit(subprocess.run([sys.executable, *sys.argv[2:]]).returncode)\n", encoding="ascii")
        shim = self.tmp / "shim.cmd"
        shim.write_text(f'@echo off\nset "PYTHONPATH={banner}"\n"{sys.executable}" -I -S "{relay}" %*\n', encoding="ascii")
        done = self.pwsh(f". '{HELPER}'; $env:LOCALAPPDATA = ''; "
                         "function Get-Command { [pscustomobject]@{ Source = $env:RP_SHIM } }; Get-RepoPythonPath", RP_SHIM=str(shim))
        self.assertEqual(done.stdout.strip().lower(), sys.executable.lower(), done.stderr)

    def test_path_is_empty_when_the_launcher_is_missing_too(self) -> None:
        self.assertEqual(self.resolve("", "$env:PATH = ''; ")["Path"], "")

    def test_the_interpreter_path_is_a_real_python_3(self) -> None:
        done = self.pwsh(f". '{HELPER}'; $p = Get-RepoPythonPath; & $p -c 'import sys; print(sys.version_info[0])'")
        self.assertEqual((done.returncode, done.stdout.strip()), (0, "3"), done.stderr)


# Where the runtime is installed, the rows run without py on PATH: only a direct launch can pass there.
RUNTIMES = [p for p in Path(os.environ.get("LOCALAPPDATA") or ".").glob("Python/pythoncore-3.1?-64/python.exe") if p.stat().st_size]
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
        if RUNTIMES:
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


if __name__ == "__main__":
    sys.exit(unittest.main())
