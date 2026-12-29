"""Tests for DVE-PRESENTMON-EVIDENCE-1 (round 1): a PresentMon failure never hides why, and never discards contact-sheet frames the app already wrote.

CLASS: a PresentMon failure never hides why, and never discards contact-sheet frames the app already wrote under counters that agree with the leg.
Source: the Ultra-Magnus owner CUDA leg of VENUE-OWNER-LEGS-UM-2 r1 (clip M16-1243, by id only): PRESENTMON_UNAVAILABLE "PresentMon output does not exist", a stop
that was clean and immediate (session_terminate, no kill) yet NO CSV written, six contact-sheet frames written by the app on the venue and published by nothing
(the display-report parse-failure branch never did), PresentMon's own output never captured (it ran hidden with no streams), and fable's PR #231 r1 hardening
DVE-CPU-PRESENTMON-WAIT-GATES-1. The summary shapes below are copied from that evidence (keys and shapes only: no footage path, name or frame is read or written here).

  1. PresentMon's stdout and stderr are redirected to files beside its CSV (bounded at publish) and published with the artifacts; presentmon-capture.json records
     csvEverExisted and the CSV's size at stop, so "the stop was clean but the CSV never appeared" is a fact in the evidence, not a guess;
  2. the PRESENTMON_UNAVAILABLE display-report (parse / output-missing) branch publishes the frames the app already captured, and the compose marker, under the SAME
     counter gate the wait-failure branch uses (cuda: gpu > 0 and cpu == 0; the cpu variant the inverse) -- never under counters that contradict the leg;
  3. a CPU leg's PresentMon is informational: a PresentMon WAIT failure no longer ends the leg as FAIL PRESENTMON_UNAVAILABLE (the cpu variant records
     presentMonStatus unavailable, with the reason, and the leg's outcome comes from its own gates). A CUDA leg is unchanged.

The job's branches are EXECUTED (the real text, sliced out of the generator's template, run in pwsh against stubs; the module's own functions are called directly).
Every rule has a mutation test.
"""

from __future__ import annotations

import ast
import datetime
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import test_dual_venue_evidence as dve
from tools.repo_hygiene.test_dual_venue_evidence import GENERATOR, OWNER_CLIP, lf, requires_windows_pwsh, run_pwsh
from tools.repo_hygiene.test_dve_leg_terminals import (
    FRAMES,
    MODULE,
    PM_TIMEOUT_REASON,
    TEMPLATE,
    UM_CPU_GPU_SUMMARY_LINE,
    UM_GPU_SUMMARY_LINE,
    UM_PARTIAL_GPU_SUMMARY_LINE,
    PRELOAD_CLOSE,
    PRELOAD_OPEN,
    CpuGeneratedJobs,
    SliceHarness,
    _slice,
    assert_preload_record,
    gpu_summary_fn,
    preload_prelude,
    presentmon_functions,
    um_run_log,
    wait_block,
)

PARSE_START = "if ($displayReport.status -ne 'OK' -and -not $displayAsleepOverridden) {"
PARSE_END = "\n$pmRows = @($displayReport.selectedChainRows)"
OVERRIDE_START = "$displayAsleepForegroundVerification = Get-AttrCudaForegroundVerification -LogText $rawLog"
STATUS_OVERRIDE_START = "if ($displayAsleepOverridden) {\n    $presentMonStatus = 'unavailable'"
OVERRIDE_END = "\n$dllSha256Lower = "
CAPTURE_JSON_START = "Save-Json ([ordered]@{\n    schema='playback-attr-3-cuda-presentmon-capture.v2'"
CAPTURE_JSON_END = "\n# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-3 (sol+fable HARDENING, direction-corrected anchor"
SPAWN_START = "if ($null -ne $presentMonSpawnError) {"
SPAWN_END = "\n$presentMonPostSpawnUtc = (Get-Date).ToUniversalTime()"

# The UM-2 evidence, shape only (VENUE-OWNER-LEGS-UM-2 r1: summary.json of job ...-M16-1243-...).
UM2_REASON = "PresentMon output does not exist: X:\\stub\\out\\diagnostic\\presentmon.csv"
UM2_GPU_SUMMARY = ("[2026-10-03T01:57:21.100Z] [INFO] [0xec40] playback_smoke.gpu_summary session=1 cpu_frames=0 gpu_preview_frames=0 "
                   "gpu_recon_readback_frames=0 gpu_texture_readback_frames=0 gpu_texture_no_readback_frames=474")
SIX_FRAMES = {}
for _i in range(6):
    SIX_FRAMES[f"frame-{_i:02d}.png"] = b"\x89PNG\r\n\x1a\nraw" + bytes([_i])
    SIX_FRAMES[f"frame-{_i:02d}.json"] = json.dumps({"index": _i, "saved": True, "path": f"frame-{_i:02d}.png"}).encode("utf-8")

STUB_EXE = "PresentMon-stub.cmd"

# DVE-PRESENTMON-STUB-FIXED-LIFETIME-LOAD-1: a stand-in PresentMon that lives a fixed time races the readiness loop's first probe (`while (-not $proc.HasExited)`): under a saturated CPU
# the stub is already gone when the loop starts, the probe never runs and the csv the probe stub creates is never seen (the same class as the doctrine bus TRAPS entry
# "a test stand-in that fakes slowness with a fixed delay races the production timeout it is called under", dng-auto-processor 2026-12-06). The double therefore stays alive until the test
# RELEASES it (a release file the script writes the moment Start-PresentMonCapture returns), with a bounded upper wait so a broken test can never hang CI.
# r3: that upper wait is read off a REAL CLOCK, not counted: every poll of `if exist` re-reads %time% (centiseconds, midnight-safe) and the stub leaves once STUB_BUDGET_SECONDS have been added
# up (a poll COUNT is a different number of seconds on every machine and moves with load: a count was 14 s, then 100-300 s). One poll counts at most STUB_POLL_STEP_CAP_CS, so the lifetime is the
# budget plus one poll while a poll takes no longer than that, and longer in proportion on a host whose polls take longer (30 s polls: 12 polls, 360 s for the 120 s budget).
# r4/r6: one forward clock step (DST, a resync) adds at most STUB_POLL_STEP_CAP_CS (10 s) instead of ending a 120 s stub at once, and a step BACK (a difference of over half a day) counts
# nothing (short calibration runs compare monotonic and local wall clock so a forward adjustment cannot fail a healthy stub); an inherited TIME variable is cleared, because
# it hides the live %time%; the flag path is read with delayed expansion off, so a `!name!` in TEMP is kept even where the registry turns delayed expansion on.
# The stub text holds no path (the release flag is beside the stub, `%~dp0`), so a TEMP with a non-ASCII, `&` or delay-word component cannot break the write, the launch or the delay scan;
# every stub is written through write_stub(), which refuses a delay command in the ASSEMBLED text; and every live test asserts the probe RAN (probe_calls).
STUB_RELEASE_NAME = "stub-release.flag"
STUB_BUDGET_SECONDS = 120
STUB_RELEASE_WAIT_MS = 90000  # how long a released stub may take to be gone: a slow cmd.exe start fits, and it stays under the budget, so a stub that ignored its release still fails
STUB_LOOP_CAP = 20000000  # a safety cap on the iteration count only (below 2**31, where cmd's 32-bit counter wraps); the clock is what bounds the lifetime.
# The poll is a `goto` loop, not `for /l`: an `exit /b` inside a FOR /L does NOT stop the loop (cmd still counts out the remaining iterations, about 0.5 us each: 10M of them kept a released stub alive 5 s).
# a delay program, a way to launch one, or a name that hides one. A stub is a few `echo` / `exit` / `if exist` lines and a `goto` poll.
STUB_DELAY_COMMAND = re.compile(r"(?i)\b(ping|timeout|sleep|waitfor|choice|pathping|call|start|powershell|pwsh|cscript|wscript|cmd|rundll32|mshta)\b")
STUB_ENV_EXPANSION = re.compile(r"%(?!%|~dp0)[^%\s]*%")  # %name% can spell any command; %%i (the loop variable) and %~dp0 (the stub's own folder) are the only expansions a stub needs
# !name! can spell any command too: only the poll's own variables are allowed, whole or as the clock's two forms (`:~a,b` and `: =0`); any other `!...!` pair is refused
STUB_ALLOWED_DELAYED = re.compile(r"(?i)!(?:flag|time|t|now|last|el|n|d|k)(?::~\d+,\d+|: =0)?!")
STUB_DELAYED_EXPANSION = re.compile(r"![^!]*!")
STUB_POLL_STEP_CAP_CS = 1000  # the most one poll adds to the stub's lifetime (10 s): a larger difference between two reads is a clock step or a long stall
_CLOCK_CS = '(1!t:~0,2!-100)*360000+(1!t:~3,2!-100)*6000+(1!t:~6,2!-100)*100+(1!t:~9,2!-100)'  # centiseconds since midnight from the %time% text (leading blank -> 0; 1xx-100 avoids octal 08/09)


def clock_cs_lines(variable: str, source: str = "time") -> str:
    """cmd lines that put the centiseconds since midnight of the text in `source` (the %time% clock, or a fake for the sweep) into `variable`. Needs delayed expansion."""
    return f'set "t=!{source}: =0!"\r\nset /a "{variable}={_CLOCK_CS}"\r\n'


def local_now() -> datetime.datetime:
    """Naive local wall clock matching cmd.exe's %time% (including DST transitions)."""
    return datetime.datetime.now()


def live_stub_body(budget_seconds: float = STUB_BUDGET_SECONDS) -> str:
    """A stub that exits the moment the release flag beside it exists (printing `released`), or when budget_seconds of wall clock have passed. No path and no delay command in the text."""
    limit_cs = max(1, round(budget_seconds * 100))
    return ("@echo off\r\n"
            "setlocal DisableDelayedExpansion\r\n"
            f'set "flag=%~dp0{STUB_RELEASE_NAME}"\r\n'
            "setlocal EnableDelayedExpansion\r\n"
            'set "time="\r\n'
            + clock_cs_lines("last")
            + 'set /a "el=0"\r\n'
            'set /a "n=0"\r\n'
            ":poll\r\n"
            'if exist "!flag!" goto released\r\n'
            + clock_cs_lines("now")
            + 'set /a "d=now-last"\r\n'
            'set /a "last=now"\r\n'
            'if !d! lss 0 set /a "d+=8640000"\r\n'
            'if !d! gtr 4320000 set "d=0"\r\n'
            f'if !d! gtr {STUB_POLL_STEP_CAP_CS} set /a "d={STUB_POLL_STEP_CAP_CS}"\r\n'
            'set /a "el+=d"\r\n'
            f"if !el! geq {limit_cs} exit /b 0\r\n"
            'set /a "n+=1"\r\n'
            f"if !n! lss {STUB_LOOP_CAP} goto poll\r\n"
            "exit /b 0\r\n"
            ":released\r\n"
            "echo released\r\n"
            "exit /b 0\r\n")


def stub_delay_lines(body: str) -> list[str]:
    """The lines of a .cmd stub that run a delay (or hide one): a line that ends in a caret is joined to the next and carets are stripped (`pi^ng` is ping), comment lines (`rem`, `::`)
    are not code, `%name%` expansions and any `!...!` that is not one of the poll's own are refused."""
    bad: list[str] = []
    pending = ""
    for raw in [*body.splitlines(), ""]:
        joined = pending + raw
        line = joined.replace("^", "")
        code = line.lstrip().lstrip("@(").lstrip().lower()
        comment = code.startswith("rem ") or code == "rem" or code.startswith("::")
        if not comment and raw and (len(joined) - len(joined.rstrip("^"))) % 2:
            pending = joined[:-1]
            continue
        pending = ""
        if comment:
            continue
        if STUB_DELAY_COMMAND.search(line) or STUB_ENV_EXPANSION.search(line) or STUB_DELAYED_EXPANSION.search(STUB_ALLOWED_DELAYED.sub("", line)):
            bad.append(joined)
    return bad


def assert_stub_has_no_delay(body: str) -> None:
    lines = stub_delay_lines(body)
    if lines:
        raise AssertionError(f"a stub with a fixed delay (or a name that can hide one) is the shape that raced: {lines!r}")


def write_stub(path: Path, body: str) -> None:
    """The ONE way this file puts a stub on disk: the ASSEMBLED body is checked, then written (ASCII: the body holds no path)."""
    assert_stub_has_no_delay(body)
    path.write_text(body, encoding="ascii")


def run_stub_unreleased(budget_seconds: float) -> float:
    """Seconds a live stub of that budget takes to leave with no release flag (the real cmd.exe loop): the larger of monotonic and local wall-clock elapsed so neither a backward nor a forward
    clock step (including DST) fails a healthy stub. cwd is the stub's folder and the command is the bare name, so no path reaches cmd's parser."""
    with tempfile.TemporaryDirectory(prefix="dve-pm-cal-") as tmp:
        write_stub(Path(tmp) / "cal.cmd", live_stub_body(budget_seconds))
        started = time.perf_counter()
        wall_started = local_now()
        subprocess.run(["cmd", "/d", "/c", ".\\cal.cmd"], cwd=tmp, check=True, capture_output=True, timeout=600)
        return max(time.perf_counter() - started, (local_now() - wall_started).total_seconds())


def _flatten_text(node: ast.AST) -> str | None:
    """The text a string expression builds, or None when it is not a plain string expression: literals (adjacent ones are already one node), f-strings (a formatted literal is inlined,
    anything else is a placeholder), `+` chains and `"sep".join([...])` of those."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    if isinstance(node, ast.JoinedStr):
        parts: list[str] = []
        for v in node.values:
            if isinstance(v, ast.Constant):
                parts.append(str(v.value))
            elif isinstance(v, ast.FormattedValue):
                inner = _flatten_text(v.value)
                parts.append(inner if inner is not None else "{}")
        return "".join(parts)
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        left, right = _flatten_text(node.left), _flatten_text(node.right)
        return None if left is None or right is None else left + right
    if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == "join" and len(node.args) == 1
            and isinstance(node.args[0], (ast.List, ast.Tuple))):
        sep = _flatten_text(node.func.value)
        items = [_flatten_text(e) for e in node.args[0].elts]
        return None if sep is None or any(i is None for i in items) else sep.join(items)  # type: ignore[arg-type]
    return None


def stub_expression_texts(source: str) -> list[str]:
    """The assembled text of every string expression in `source` that builds a .cmd stub (it starts with `@echo off`)."""
    texts: list[str] = []
    for node in ast.walk(ast.parse(source)):
        text = _flatten_text(node)
        if text is not None and text.lstrip().lower().startswith("@echo off"):
            texts.append(text)
    return texts


def stub_delay_findings(source: str) -> list[str]:
    """Every stub text in `source` that holds a delay command, read from the ASSEMBLED text, not from the source lines. (A headerless body or one built at run time is caught by write_stub.)"""
    return [text for text in stub_expression_texts(source) if stub_delay_lines(text)]


def ps(path: Path) -> str:
    return str(path).replace("'", "''")


def region_text(text: str, sentinel: str) -> str:
    """The lines a sentinel pair brackets (exclusive), joined: the only text the card adds to the default job."""
    out: list[str] = []
    inside = False
    for line in lf(text).split("\n"):
        if f"{sentinel} >>>" in line:
            inside = True
            continue
        if f"{sentinel} <<<" in line:
            inside = False
            continue
        if inside:
            out.append(line)
    return "\n".join(out)


@requires_windows_pwsh
class ModuleEvidenceFunctionTests(unittest.TestCase):
    """Item 1, the module's own functions: the bounded stream publish and the CSV existence record are called directly."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="dve-pm-mod-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)
        (self.tmp / "pub").mkdir()

    def call(self, body: str) -> dict:
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'\nImport-Module '{ps(MODULE)}' -Force\n{body}"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        line = next(l for l in proc.stdout.splitlines() if l.startswith("JSON="))
        return json.loads(line[len("JSON="):])

    def test_a_small_stream_is_published_whole_and_reported(self) -> None:
        src = self.tmp / "so.txt"
        src.write_bytes(b"line one\nline two\n")
        got = self.call(f"$r = Publish-AttrCudaBoundedTextCopy -Source '{ps(src)}' -Destination '{ps(self.tmp / 'pub' / 'so.txt')}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertEqual((got["exists"], got["published"], got["truncated"], got["bytes"], got["error"]), (True, True, False, 18, None))
        self.assertIn("line one\nline two", (self.tmp / "pub" / "so.txt").read_text(encoding="utf-8").replace("\r\n", "\n"))

    def test_a_stream_over_the_bound_publishes_only_its_tail_and_says_so(self) -> None:
        src = self.tmp / "big.txt"
        src.write_bytes((b"HEAD-" + b"x" * 5000 + b"-TAIL-LINE"))
        got = self.call(f"$r = Publish-AttrCudaBoundedTextCopy -Source '{ps(src)}' -Destination '{ps(self.tmp / 'pub' / 'big.txt')}' -MaxBytes 100\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertTrue(got["truncated"])
        self.assertEqual(got["bytes"], 5015)
        published = (self.tmp / "pub" / "big.txt").read_text(encoding="utf-8")
        self.assertIn("truncated", published.splitlines()[0])
        self.assertTrue(published.rstrip().endswith("-TAIL-LINE"))
        self.assertNotIn("HEAD-", published)
        self.assertLess(len(published), 300, "the published stream is bounded")

    def test_an_empty_stream_is_published_as_an_empty_fact_not_omitted(self) -> None:
        src = self.tmp / "empty.txt"
        src.write_bytes(b"")
        got = self.call(f"$r = Publish-AttrCudaBoundedTextCopy -Source '{ps(src)}' -Destination '{ps(self.tmp / 'pub' / 'empty.txt')}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertEqual((got["exists"], got["published"], got["bytes"]), (True, True, 0))
        self.assertTrue((self.tmp / "pub" / "empty.txt").exists())

    def test_a_missing_stream_is_reported_missing_and_never_throws(self) -> None:
        got = self.call(f"$r = Publish-AttrCudaBoundedTextCopy -Source '{ps(self.tmp / 'nope.txt')}' -Destination '{ps(self.tmp / 'pub' / 'nope.txt')}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertEqual((got["exists"], got["published"], got["error"]), (False, False, None))
        self.assertFalse((self.tmp / "pub" / "nope.txt").exists())

    def evidence(self, csv: bytes | None, seen: bool, so: bytes | None = b"out\n", se: bytes | None = b"err\n") -> dict:
        csv_path, so_path, se_path = self.tmp / "presentmon.csv", self.tmp / "so.txt", self.tmp / "se.txt"
        for p, data in ((csv_path, csv), (so_path, so), (se_path, se)):
            if data is not None:
                p.write_bytes(data)
        return self.call(
            f"$r = Publish-AttrCudaPresentMonCaptureEvidence -CsvPath '{ps(csv_path)}' -CsvSeenDuringReadiness ${'true' if seen else 'false'} "
            f"-StdoutPath '{ps(so_path)}' -StderrPath '{ps(se_path)}' -PubRoot '{ps(self.tmp / 'pub')}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Depth 6 -Compress))")

    def test_a_csv_that_exists_at_stop_is_recorded_with_its_size(self) -> None:
        got = self.evidence(b"a,b\n1,2\n", seen=False)
        self.assertEqual((got["csvEverExisted"], got["csvSizeAtStop"]), (True, 8))
        self.assertEqual((self.tmp / "pub" / "presentmon-stdout.txt").read_text(encoding="utf-8").strip(), "out")
        self.assertEqual((self.tmp / "pub" / "presentmon-stderr.txt").read_text(encoding="utf-8").strip(), "err")

    def test_the_um2_shape_a_clean_stop_and_no_csv_ever_is_a_recorded_fact(self) -> None:
        got = self.evidence(None, seen=False, so=b"", se=b"")
        self.assertEqual((got["csvEverExisted"], got["csvSizeAtStop"]), (False, None))
        self.assertTrue(got["streams"]["stdout"]["published"] and got["streams"]["stderr"]["published"])
        self.assertEqual(got["streams"]["stdout"]["bytes"], 0)

    def test_a_csv_seen_during_readiness_and_gone_at_stop_is_ever_existed_with_no_size(self) -> None:
        got = self.evidence(None, seen=True)
        self.assertEqual((got["csvEverExisted"], got["csvSizeAtStop"]), (True, None))

    def test_streams_that_were_never_created_are_reported_missing(self) -> None:
        got = self.evidence(None, seen=False, so=None, se=None)
        self.assertFalse(got["streams"]["stdout"]["exists"])
        self.assertFalse(got["streams"]["stderr"]["published"])


@requires_windows_pwsh
class PresentMonStreamsAreCapturedAtLaunchTests(SliceHarness, unittest.TestCase):
    """Item 1: the REAL Start-PresentMonCapture is run against a stub exe (a .cmd that prints a line to each stream), with the job's own redirect variables."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def release_stub(self, d: Path) -> None:
        """Teardown: let a live stub exit (the script does this itself the moment Start-PresentMonCapture returns; this is the backstop if pwsh never got that far)."""
        try:
            (d / "cache" / STUB_RELEASE_NAME).write_text("1", encoding="ascii")
        except OSError:
            pass

    def probe_calls(self, d: Path) -> int:
        """How many times the readiness probe stub was called (it appends one character per call): a live stub must reach the loop's first probe."""
        f = d / "probe-calls.txt"
        return len(f.read_text(encoding="ascii")) if f.exists() else 0

    def run_start(self, name: str, stub_body: str | None, text: str | None = None, create_csv_in_probe: bool = False,
                  exited_before_probe: bool = False, csv_written_by_process: bool = False, gone_after_release_ms: int = 0) -> tuple[int, dict, Path, str]:
        """stub_body None = the live stub (alive until released, no fixed delay). exited_before_probe replaces Start-Process with a process object
        that has already exited (the deterministic form of a stub that wins the race against the readiness loop's first probe); its WaitForExit
        answers True only for a wait of at least gone_after_release_ms (a fake of how late the stub is gone after its release)."""
        d = self.stmp / name
        (d / "cache").mkdir(parents=True)
        (d / "legOut").mkdir()
        self.addCleanup(self.release_stub, d)
        if stub_body is None:
            stub_body = live_stub_body()
        # the guard reads the ASSEMBLED body of every stub this harness launches, however its text was put together
        write_stub(d / "cache" / STUB_EXE, stub_body)
        body = text if text is not None else TEMPLATE
        early_exit = ""
        if exited_before_probe:
            early_exit = ("function Start-Process {\n"
                          "    param($FilePath, $ArgumentList, $RedirectStandardOutput, $RedirectStandardError, [switch]$PassThru, $WindowStyle)\n"
                          + (f"    [IO.File]::WriteAllText('{ps(d / 'legOut' / 'presentmon.csv')}', 'h')\n" if csv_written_by_process else "")
                          + "    $p = [pscustomobject]@{ Id = 4242; HasExited = $true; ExitCode = 0 }\n"
                          f"    $p | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {{ param($ms) $ms -ge {gone_after_release_ms} }}\n"
                          "    $p\n"
                          "}\n")
        probe = ("function Test-AttrCudaPresentMonTraceReady($Proc) { "
                 + f"[IO.File]::AppendAllText('{ps(d / 'probe-calls.txt')}', 'x'); "
                 + (f"[IO.File]::WriteAllText('{ps(d / 'legOut' / 'presentmon.csv')}', 'h'); " if create_csv_in_probe else "")
                 + "[pscustomobject]@{ ready = $true; detail = 'stub' } }\n")
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            + probe
            + f"$Cache = '{ps(d / 'cache')}'\n$PresentMonName = '{STUB_EXE}'\n$ExeName = 'MLVApp.exe'\n$PresentMonTimedSeconds = 60\n"
            "$PresentMonSessionName = 'MLVAttr3-stub'\n$PresentMonTerminateOnProcExit = $true\n"
            f"$legOut = '{ps(d / 'legOut')}'\n"
            "$presentMonPath = Join-Path $legOut 'presentmon.csv'\n"
            "$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'\n$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'\n"
            "$presentMonTraceReadiness = [ordered]@{}\n$presentMonStreams = [ordered]@{ csvSeenDuringReadiness = $false }\n"
            "function Write-JobTrace([string]$Message) { }\n"
            + presentmon_functions(body) + "\n"
            + early_exit
            + "try { $proc = Start-PresentMonCapture $presentMonPath } finally {\n"
            f"    [IO.File]::WriteAllText('{ps(d / 'cache' / STUB_RELEASE_NAME)}', '1')\n"
            "}\n"
            f"if (-not $proc.WaitForExit({STUB_RELEASE_WAIT_MS})) {{ throw 'the stub was still alive {STUB_RELEASE_WAIT_MS // 1000} s after its release' }}\n"
            "Write-Output ('SEEN=' + $presentMonStreams['csvSeenDuringReadiness'])\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        return proc.returncode, {}, d, proc.stdout + proc.stderr

    def test_the_streams_land_in_files_beside_the_csv(self) -> None:
        code, _s, d, out = self.run_start("streams", "@echo off\r\necho stub-stdout-line\r\necho stub-stderr-line 1>&2\r\nexit /b 0\r\n")
        self.assertEqual(code, 0, out)
        self.assertIn("stub-stdout-line", (d / "legOut" / "presentmon-stdout.txt").read_text(encoding="utf-8"))
        self.assertIn("stub-stderr-line", (d / "legOut" / "presentmon-stderr.txt").read_text(encoding="utf-8"))

    def seen(self, out: str) -> list[str]:
        """The value(s) the script PRINTED as its SEEN answer: one per line that begins with SEEN= (the same text inside a warning or a trace is not the answer)."""
        return re.findall(r"(?m)^SEEN=(\w+)\s*$", out)

    def test_a_csv_that_appears_while_readiness_is_awaited_is_noted(self) -> None:
        # a live stub (alive until the script releases it, never a fixed lifetime), so the readiness loop always runs; the probe stub creates the csv on its first answer
        code, _s, d, out = self.run_start("seen", None, create_csv_in_probe=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["True"], out)
        self.assertEqual(self.probe_calls(d), 1, "the probe must have run: SEEN=True only means something when the stub was alive at the loop's first check")
        self.assertEqual(stub_delay_lines((d / "cache" / STUB_EXE).read_text(encoding="ascii")), [])

    def test_a_csv_that_never_appears_is_not_noted(self) -> None:
        code, _s, d, out = self.run_start("unseen", None)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["False"], out)
        self.assertEqual(self.probe_calls(d), 1, "the probe must have run: SEEN=False from a stub that exited first is the same text as a probe that found no csv")
        self.assertEqual(stub_delay_lines((d / "cache" / STUB_EXE).read_text(encoding="ascii")), [])

    def test_a_process_that_exited_before_the_first_probe_skips_the_probe_so_a_probe_made_csv_is_not_seen(self) -> None:
        # the characterization of the race: why the stub of the two tests above must still be ALIVE at the loop's first check (no fixed lifetime can promise that under load)
        code, _s, d, out = self.run_start("exited-probe-csv", None, create_csv_in_probe=True, exited_before_probe=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["False"], out)
        self.assertEqual(self.probe_calls(d), 0, "the characterization: the loop never probed")

    def test_a_csv_the_process_wrote_before_it_exited_is_seen_even_when_the_loop_never_probes(self) -> None:
        # the product's own ordering (a real PresentMon that writes its csv and exits at once) is classified right by the check after the loop
        code, _s, _d, out = self.run_start("exited-own-csv", None, exited_before_probe=True, csv_written_by_process=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["True"], out)

    def test_the_release_wait_allows_a_late_stub_and_still_fails_one_that_ignored_the_release(self) -> None:
        # a slow cmd.exe start can leave the released stub some way from its first poll; one that ignored the flag is only gone at its budget
        for gone_ms, passes in ((25000, True), (60000, True), (STUB_BUDGET_SECONDS * 1000, False)):
            with self.subTest(gone_ms=gone_ms):
                code, _s, _d, out = self.run_start(f"late-{gone_ms}", None, exited_before_probe=True, gone_after_release_ms=gone_ms)
                self.assertEqual(code == 0, passes, out)
                if not passes:
                    self.assertIn("still alive", out)

    def test_the_live_stub_is_alive_at_the_first_probe_so_the_probe_runs_exactly_once(self) -> None:
        # r3 (sol A1/A2): a positive or a negative outcome only means something when the probe ran; a stub that exited first made the negative test green for the wrong reason
        for name, create in (("probe-seen", True), ("probe-unseen", False)):
            code, _s, d, out = self.run_start(name, None, create_csv_in_probe=create)
            self.assertEqual(code, 0, out)
            self.assertEqual(self.probe_calls(d), 1, out)
            self.assertEqual(self.seen(out), [str(create)], out)

    def test_a_temp_path_with_a_non_ascii_character_does_not_break_the_live_fixture(self) -> None:
        # r3 (sol A3): C:\Users\Jos<e acute>\AppData\Local\Temp is a valid TEMP; the stub text carries no path, so no encoding can fail
        code, _s, d, out = self.run_start("Jos\u00e9", None, create_csv_in_probe=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["True"], out)
        self.assertEqual(self.probe_calls(d), 1, out)

    def test_a_temp_path_with_a_delay_word_is_not_read_as_a_delay_command(self) -> None:
        # r3 (sol A3): C:\Temp\Sleep is a valid TEMP; the delay scan reads the stub text, which must not contain the path. The probe must have run here too (sol A3 on ace6f3dd).
        code, _s, d, out = self.run_start("Sleep", None)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["False"], out)
        self.assertEqual(self.probe_calls(d), 1, out)
        self.assertEqual(stub_delay_lines((d / "cache" / STUB_EXE).read_text(encoding="ascii")), [])

    def test_a_temp_path_with_an_ampersand_and_a_space_does_not_break_the_live_fixture(self) -> None:
        # the stub is a file in a folder named like this and the release flag is found beside it by %~dp0 inside quotes
        code, _s, d, out = self.run_start("R & D Sleep", None, create_csv_in_probe=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.seen(out), ["True"], out)
        self.assertEqual(self.probe_calls(d), 1, out)

    def test_a_stub_with_a_delay_is_refused_whatever_way_its_text_was_assembled(self) -> None:
        # r3 (sol A4): the guard reads the ASSEMBLED body, so a delay built from adjacent literals, a join, an f-string, a caret spelling, a %variable% or a call cannot slip past it
        # (the header is built from two pieces so the static scan below does not read these deliberate delays as stubs of this file)
        header = "@echo" + " off\r\n"
        delay_line = " ".join(["ping", "-n", "4", "127.0.0.1", ">nul"])
        bodies = {
            "joined": header + delay_line + "\r\nexit /b 0\r\n",
            "caret": header + "pi^ng -n 4 127.0.0.1 >nul\r\nexit /b 0\r\n",
            "variable": header + "%comspec% /c exit /b 0\r\nexit /b 0\r\n",
            "call": header + "call other.cmd\r\nexit /b 0\r\n",
            "headerless": delay_line + "\r\n",
        }
        for label, body in bodies.items():
            with self.subTest(label):
                with self.assertRaises(AssertionError):
                    self.run_start("delayed-" + label, body)

    def test_a_comment_that_names_a_delay_word_is_not_a_delay(self) -> None:
        # the reciprocal (sol A4): `rem sleep is disabled` runs nothing
        code, _s, _d, out = self.run_start("rem-comment", "@echo off\r\nrem sleep is disabled\r\nexit /b 0\r\n")
        self.assertEqual(code, 0, out)

    def test_the_live_stub_holds_no_fixed_delay_no_path_and_is_bounded_by_the_clock(self) -> None:
        body = live_stub_body()
        self.assertEqual(stub_delay_lines(body), [], body)
        self.assertIn("if exist", body, "the stub waits for the release file")
        self.assertIn("%~dp0" + STUB_RELEASE_NAME, body, "the release flag is found beside the stub, never by a path baked into the text")
        self.assertIsNone(re.search(r"[A-Za-z]:[\\/]", body), "no drive path in the stub text")
        self.assertIn("!time:", body, "the bound is read off the real clock")
        self.assertIn(f"geq {STUB_BUDGET_SECONDS * 100} exit /b 0", body, "the stub leaves when the budget has passed")
        self.assertLess(STUB_LOOP_CAP, 2 ** 31, "the iteration cap is only a safety: cmd's 32-bit counter wraps past 2**31")
        self.assertNotIn("for /l", body.lower(), "an exit inside FOR /L does not stop the loop: the released stub would linger")
        body.encode("ascii")

    def test_sweep_the_clock_arithmetic_over_every_hour_and_the_octal_digits(self) -> None:
        # TIMING_SWEEP (real cmd.exe code, no sleep): the stub's own centisecond expression, fed fake %time% texts instead of the clock: 24 hours (the blank-padded 0..9 as cmd prints them and the
        # two-digit ones) x minutes/seconds/centiseconds that include 08 and 09 (octal traps) = 24 * 7 * 2 points, compared with exact arithmetic; then the midnight wrap of the elapsed time
        cases: list[tuple[str, int]] = []
        for hour in range(24):
            for minute, second, centi in ((0, 0, 0), (8, 9, 8), (9, 8, 9), (30, 45, 67), (59, 59, 99), (1, 2, 3), (10, 20, 30)):
                for fmt in ("{h:2d}:{m:02d}:{s:02d}.{c:02d}", "{h:02d}:{m:02d}:{s:02d},{c:02d}"):
                    cases.append((fmt.format(h=hour, m=minute, s=second, c=centi), hour * 360000 + minute * 6000 + second * 100 + centi))
        lines = ["@echo off", "setlocal EnableDelayedExpansion"]
        for text, _expected in cases:
            lines.append(f'set "fake={text}"')
            lines.append(clock_cs_lines("now", "fake").replace("\r\n", "\n").rstrip("\n"))
            lines.append("echo !now!")
        with tempfile.TemporaryDirectory(prefix="dve-pm-clk-") as tmp:
            script = Path(tmp) / "clock.cmd"
            script.write_text("\r\n".join(lines) + "\r\n", encoding="ascii")
            done = subprocess.run(["cmd", "/d", "/c", ".\\clock.cmd"], cwd=tmp, capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        values = [int(v) for v in done.stdout.split()]
        self.assertEqual(len(cases), 24 * 7 * 2)
        self.assertEqual(values, [expected for _text, expected in cases])

    def test_the_real_stub_leaves_when_its_wall_clock_budget_has_passed(self) -> None:
        # The real clock: budgets of 1, 2 and 4 s with no release flag. Each run leaves no earlier than its budget (to the clock's centisecond); run_stub_unreleased takes the larger of monotonic
        # and local wall-clock elapsed so a forward clock adjustment (which can exhaust a short budget under STUB_POLL_STEP_CAP_CS) or a backward step does not fail a healthy stub. No upper
        # bound and no ratio of the three: each measured time includes a cmd.exe launch whose cost moves with load (the 600 s timeout of the run is the hang guard). That the lifetime follows
        # the budget exactly is swept on a fake clock (LiveStubClockTests).
        for budget in (1, 2, 4):
            took = run_stub_unreleased(budget)
            self.assertGreaterEqual(took, budget - 0.05, (budget, took))

    def test_the_real_stub_exits_at_once_when_released(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dve-pm-rel-") as tmp:
            write_stub(Path(tmp) / "rel.cmd", live_stub_body())
            (Path(tmp) / STUB_RELEASE_NAME).write_text("1", encoding="ascii")
            done = subprocess.run(["cmd", "/d", "/c", ".\\rel.cmd"], cwd=tmp, check=True, capture_output=True, text=True, timeout=600)
            # check the stub's own release signal, not wall clock (which includes launch cost and post-return parent descheduling)
            self.assertEqual(done.stdout.split(), ["released"], "a released stub leaves by the flag, not at its budget")

    def test_no_stub_in_this_file_is_written_with_a_fixed_delay(self) -> None:
        # every string expression in this file that builds a stub (adjacent literals, an f-string, a `+` chain, a join), read as the ASSEMBLED text: the guard sol A4 saw pass on
        # `"@echo off\r\n" "ping -n 4 127.0.0.1 >nul\r\n"` (a regex over the source lines) is now an AST walk, so the shape cannot hide in how the text was written. Every stub is also
        # written through write_stub(), which checks the assembled body at run time (headerless and computed bodies included).
        source = Path(__file__).read_text(encoding="utf-8")
        self.assertEqual(stub_delay_findings(source), [], "a stub with a fixed delay is the shape that raced")
        self.assertGreaterEqual(len(stub_expression_texts(source)), 3, "the pin must see the stub expressions it guards")
        self.assertEqual(len(re.findall(r"\)\.write_text\(\s*stub", source)) + len(re.findall(r"stub\.write_text\(", source)), 0, "stubs go through write_stub()")

    def test_the_delay_guard_catches_a_delay_however_the_stub_text_is_written(self) -> None:
        # mutation tests of the guard itself: each source below builds a delayed stub a different way, and each must be reported
        mutations = {
            "adjacent literals": 'body = ("@echo off\\r\\n" "ping -n 4 127.0.0.1 >nul\\r\\n" "exit /b 0\\r\\n")\n',
            "one literal": 'body = "@echo off\\r\\nping -n 4 127.0.0.1 >nul\\r\\nexit /b 0\\r\\n"\n',
            "plus chain": 'body = "@echo off\\r\\n" + "timeout /t 4 >nul\\r\\n" + "exit /b 0\\r\\n"\n',
            "f-string": 'n = 4\nbody = f"@echo off\\r\\nping -n {n} 127.0.0.1 >nul\\r\\n"\n',
            "f-string literal field": "body = f\"@echo off\\r\\n{'ping'} -n 4 127.0.0.1 >nul\\r\\n\"\n",
            "join call": 'body = "".join(["@echo off\\r\\n", "ping -n 4 127.0.0.1 >nul\\r\\n", "exit /b 0\\r\\n"])\n',
            "caret": 'body = "@echo off\\r\\npi^^ng -n 4 127.0.0.1 >nul\\r\\n"\n',
            "leading blank": 'body = "  @echo off\\r\\nwaitfor never /t 4\\r\\n"\n',
        }
        for label, source in mutations.items():
            with self.subTest(label):
                self.assertGreaterEqual(len(stub_delay_findings(source)), 1, label)
        clean = 'body = ("@echo off\\r\\n" "echo hi\\r\\n" "rem sleep is disabled\\r\\n" "exit /b 0\\r\\n")\n'
        self.assertEqual(stub_delay_findings(clean), [])
        # the run-time form: a headerless body, a comment and the real live body
        self.assertEqual(len(stub_delay_lines("ping -n 4 127.0.0.1 >nul\r\n")), 1)
        self.assertEqual(stub_delay_lines("@echo off\r\nrem timeout is not used\r\n:: ping neither\r\n"), [])
        self.assertEqual(stub_delay_lines(live_stub_body()), [])

    def test_mutation_without_the_redirect_nothing_is_captured_again(self) -> None:
        mutated = TEMPLATE.replace(" -RedirectStandardOutput $presentMonStdoutPath -RedirectStandardError $presentMonStderrPath", "", 1)
        self.assertNotEqual(mutated, TEMPLATE, "the mutation anchor must exist")
        code, _s, d, out = self.run_start("mut-redirect", "@echo off\r\necho stub-stdout-line\r\nexit /b 0\r\n", text=mutated)
        self.assertEqual(code, 0, out)
        self.assertFalse((d / "legOut" / "presentmon-stdout.txt").exists(), "the UM state of 2026-10-03: PresentMon ran hidden with no streams")

    def test_the_job_places_the_stream_files_under_its_own_diagnostic_dir(self) -> None:
        self.assertIn("$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'", TEMPLATE)
        self.assertIn("$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'", TEMPLATE)


def fake_clock(start_cs: int, step_cs: int, jump_cs: int = 0, jump_at: int = 0):
    """A stand-in for clock_cs_lines: read k gives start + k*step (mod one day), plus jump from read jump_at on (a clock step). Every read prints one `read` line."""
    def lines(variable: str, source: str = "time") -> str:
        return ('echo read\r\n'
                'set /a "k+=0"\r\n'
                f'set /a "{variable}={start_cs}+k*{step_cs}"\r\n'
                f'if !k! geq {jump_at} set /a "{variable}+={jump_cs}"\r\n'
                f'set /a "{variable}=({variable}+8640000) %% 8640000"\r\n'
                'set /a "k+=1"\r\n')
    return lines


def write_fake_clock_stub(path: Path, clock, limit_cs: int) -> None:
    """Writes the REAL live stub body, with `clock` in the place of clock_cs_lines, to path."""
    with mock.patch.object(sys.modules[__name__], "clock_cs_lines", clock):
        body = live_stub_body(limit_cs / 100)
    write_stub(path, body)


@requires_windows_pwsh
class LiveStubClockTests(unittest.TestCase):
    """r4 (opus r3 A1-A5): the live stand-in's time limit is driven through a fake clock, and every real-cmd.exe bound is swept over what a cmd.exe launch costs (r6)."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="dve-pm-fake-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def real_launch_problems(self, test: str, launch_s: float, short_s: float = 0.0, ignores_flag: bool = False,
                             post_return_delay_s: float = 0.0, clock_jump_s: float = 0.0, poll_s: float = 0.01) -> list[str]:
        """Runs one of the real-cmd.exe tests with a fake cmd.exe and fake monotonic + local wall clocks (no process, no sleep): a launch takes launch_s, then the stub runs as its own text
        says (none of its budget when the release flag is beside it, else advancing by poll_s plus any clock_jump_s, credited up to STUB_POLL_STEP_CAP_CS, or 0 for a backward step), and the
        parent may be descheduled for post_return_delay_s after subprocess.run returns; past the caller's timeout it raises TimeoutExpired, as subprocess.run does. Returns the failure and error texts."""
        now = [0.0]
        wall = [datetime.datetime(2026, 12, 24, 12, 0, 0)]

        def run(args, *, cwd, timeout, **_kwargs):
            budget_s = int(re.search(r"!el! geq (\d+) ", next(Path(cwd).glob("*.cmd")).read_text(encoding="ascii")).group(1)) / 100
            released = (Path(cwd) / STUB_RELEASE_NAME).exists() and not ignores_flag
            if released:
                work_s = 0.0
                wall_step_s = clock_jump_s
            elif not clock_jump_s:
                work_s = budget_s - short_s
                wall_step_s = 0.0
            else:
                raw_s = (poll_s + clock_jump_s) % 86400
                credit_s = 0.0 if raw_s > 43200 else min(raw_s, STUB_POLL_STEP_CAP_CS / 100)
                work_s = poll_s if credit_s >= budget_s else poll_s + max(0.0, budget_s - short_s - credit_s)
                wall_step_s = clock_jump_s
            took = launch_s + work_s
            if took > timeout:
                raise subprocess.TimeoutExpired(args, timeout)
            now[0] += took + post_return_delay_s
            wall[0] += datetime.timedelta(seconds=took + wall_step_s + post_return_delay_s)
            return subprocess.CompletedProcess(args, 0, "released\n" if released else "", "")

        case = LiveStubClockTests if test == self.INHERITED_TIME_TEST else PresentMonStreamsAreCapturedAtLaunchTests
        result = unittest.TestResult()
        with (mock.patch.object(subprocess, "run", run),
              mock.patch.object(time, "perf_counter", lambda: now[0]),
              mock.patch.object(sys.modules[__name__], "local_now", lambda: wall[0])):
            case(test).run(result)
        self.assertEqual((result.testsRun, result.skipped), (1, []))
        return [text for _case, text in result.failures + result.errors]

    BUDGET_TEST = "test_the_real_stub_leaves_when_its_wall_clock_budget_has_passed"
    RELEASE_TEST = "test_the_real_stub_exits_at_once_when_released"
    INHERITED_TIME_TEST = "test_an_inherited_time_variable_does_not_stop_the_time_limit"

    def test_the_real_launch_tests_pass_whatever_a_cmd_launch_costs(self) -> None:
        # TIMING_SWEEP: every bound a real-cmd.exe test puts on a time that includes the launch, swept from no cost to 115 s, on both sides of each margin these tests once had (10, 29, 30, 60 s)
        for launch_s in (0.0, 0.05, 1.0, 4.0, 9.99, 10.0, 10.01, 29.0, 29.01, 30.0, 30.01, 60.0, 60.01, 90.0, 115.0):
            for test in (self.BUDGET_TEST, self.RELEASE_TEST, self.INHERITED_TIME_TEST):
                with self.subTest(launch_s=launch_s, test=test):
                    self.assertEqual(self.real_launch_problems(test, launch_s), [])

    def test_the_real_launch_tests_pass_under_post_return_delay_and_clock_steps(self) -> None:
        # sol r6, TIMING_SWEEP: a released stub across launch cost x parent descheduling (both sides of the old 119 s bound: 115 s + 4 s), and the short budget runs across one clock step, forward
        # and backward, every 50 ms from -5 to +5 s (both sides of each of the 1, 2 and 4 s budgets and their 50 ms margin) plus DST- and day-sized steps
        for launch_s in (0.0, 0.05, 10.0, 60.0, 114.99, 115.0):
            for delay_s in (0.0, 3.99, 4.0, 4.01, 60.0, 600.0):
                with self.subTest(launch_s=launch_s, post_return_delay_s=delay_s):
                    self.assertEqual(self.real_launch_problems(self.RELEASE_TEST, launch_s, post_return_delay_s=delay_s), [])
        for jump_s in [step / 20 for step in range(-100, 101)] + [-43200.0, -3600.0, -10.0, 9.99, 10.0, 10.01, 3600.0, 43200.0]:
            with self.subTest(clock_jump_s=jump_s):
                self.assertEqual(self.real_launch_problems(self.BUDGET_TEST, 0.05, clock_jump_s=jump_s), [])

    def test_the_real_launch_tests_still_fail_a_broken_stub(self) -> None:
        # the reciprocal: a stub that leaves before its budget (both sides of the centisecond margin), and one that ignores its release flag, fail at every launch cost
        for launch_s in (0.0, 0.05, 10.0, 60.0, 115.0):
            with self.subTest(launch_s=launch_s):
                self.assertNotEqual(self.real_launch_problems(self.RELEASE_TEST, launch_s, ignores_flag=True), [], "the flag was ignored")
        for short_s, passes in ((0.04, True), (0.06, False), (0.5, False), (1.0, False)):
            with self.subTest(short_s=short_s):
                self.assertEqual(self.real_launch_problems(self.BUDGET_TEST, 0.0, short_s=short_s) == [], passes)
        # a BACKWARD step does not hide an early exit (the monotonic time is the larger one). A forward step can, in that one live run: the limit is then held by the fake-clock sweep below
        for short_s in (0.5, 1.0):
            for jump_s in (-3600.0, -1.0, -0.05):
                with self.subTest(short_s=short_s, clock_jump_s=jump_s):
                    self.assertNotEqual(self.real_launch_problems(self.BUDGET_TEST, 0.0, short_s=short_s, clock_jump_s=jump_s), [])

    def test_sweep_the_stub_loop_against_a_fake_clock(self) -> None:
        # TIMING_SWEEP (the real loop in cmd.exe, no sleep): budget x time per poll (fastest to past the per-poll cap) x start (midnight wrap), then clock steps both ways. Oracle: exact polls
        def polls(limit: int, step: int, jump: int = 0, at: int = 0) -> int:
            each = min(step, 1000)
            plain = -(-limit // each)
            if not jump or at > plain:
                return plain
            wrapped = (step + jump) % 8640000
            spent = (at - 1) * each + (0 if wrapped > 4320000 else min(wrapped, 1000))  # over half a day forward is a step BACK: it counts nothing
            return at if spent >= limit else at + -(-(limit - spent) // each)

        # (12000 is the real budget; the rows that would poll more than 500 times are left out, the smaller budgets cover those steps)
        rows = [(limit, step, start, 0, 0) for limit in (1, 99, 100, 101, 400, 12000) for step in (1, 7, 100, 999, 1000, 1001, 5000) for start in (0, 8639900) if limit // step <= 500]
        rows += [(limit, 100, start, jump, at) for limit in (400, 12000) for start in (100, 8639900) for jump in (-360000, -200, -101, -1, 360000) for at in (1, 3)]  # -101 and -200 turn the 100 cs step into a small step BACK
        # one cmd.exe runs every row's stub in turn (a driver that `call`s them), so the sweep costs one launch, not one per row
        for index, (limit, step, start, jump, at) in enumerate(rows):
            write_fake_clock_stub(self.tmp / f"row{index}.cmd", fake_clock(start, step, jump, at), limit)
        driver = self.tmp / "driver.cmd"
        driver.write_text("@echo off\r\n" + "".join(f"echo row\r\ncall .\\row{index}.cmd\r\n" for index in range(len(rows))), encoding="ascii")
        done = subprocess.run(["cmd", "/d", "/c", ".\\driver.cmd"], cwd=self.tmp, check=True, capture_output=True, text=True, timeout=600)
        self.assertNotIn("released", done.stdout.split(), "no row has a release flag: the word comes only from the release path, never from the time limit")
        reads = [chunk.split().count("read") for chunk in done.stdout.split("row")[1:]]
        self.assertEqual(len(reads), len(rows))
        for (limit, step, start, jump, at), got in zip(rows, reads):
            with self.subTest(limit=limit, step=step, start=start, jump=jump, at=at):
                self.assertEqual(got, 1 + polls(limit, step, jump, at))

    def test_an_inherited_time_variable_does_not_stop_the_time_limit(self) -> None:
        # A1: a TIME variable in the environment hides cmd's live %time%
        write_stub(self.tmp / "env.cmd", live_stub_body(1))
        subprocess.run(["cmd", "/d", "/c", ".\\env.cmd"], cwd=self.tmp, check=True, capture_output=True, timeout=120,
                       env={**os.environ, "TIME": "00:00:00.00"})

    def test_the_flag_is_found_when_delayed_expansion_is_on_and_the_folder_looks_like_a_variable(self) -> None:
        # A5: /v:on stands for the registry default; the folder name must not be expanded
        folder = self.tmp / "Build!DVE_INFIX!2026"
        folder.mkdir()
        (folder / STUB_RELEASE_NAME).write_text("1", encoding="ascii")
        write_fake_clock_stub(folder / "rel.cmd", fake_clock(0, 100), 300)
        done = subprocess.run(["cmd", "/d", "/v:on", "/c", ".\\rel.cmd"], cwd=folder, check=True, capture_output=True, text=True, timeout=120,
                              env={**os.environ, "DVE_INFIX": "Other"})
        self.assertEqual(done.stdout.split(), ["read", "released"], "the stub must leave by the flag, before it reads the clock a second time")

    def test_a_delay_split_by_a_caret_or_spelled_by_delayed_expansion_is_refused(self) -> None:
        # A4
        for label, body in {"continuation": "pi^\r\nng -n 4 127.0.0.1 >nul\r\n",
                            "two variables": 'set "a=pi"\r\nset "b=ng"\r\n!a!!b! -n 4 127.0.0.1 >nul\r\n',
                            "substitution": 'set "el=x"\r\n!el:x=ping! -n 4 127.0.0.1 >nul\r\n'}.items():
            with self.subTest(label):
                self.assertNotEqual(stub_delay_lines(body), [])


class _StopHarness(SliceHarness):
    """Runs the real stop block (and the capture-json statement) against stubs."""

    def run_stop(self, name: str, wait: str, csv: bytes | None, run_log: str | None = None, backend: str | None = None, text: str | None = None,
                 contact_frames: dict[str, bytes] | None = None, streams: tuple[bytes, bytes] | None = (b"", b"")) -> tuple[int, dict, Path, str]:
        d = self.stmp / name
        pub = d / "pub"
        pub.mkdir(parents=True)
        cs = d / "contact-sheet"
        cs.mkdir()
        for fname, data in (contact_frames or {}).items():
            (cs / fname).write_bytes(data)
        (d / "legOut").mkdir()
        if csv is not None:
            (d / "legOut" / "presentmon.csv").write_bytes(csv)
        if streams is not None:
            (d / "legOut" / "presentmon-stdout.txt").write_bytes(streams[0])
            (d / "legOut" / "presentmon-stderr.txt").write_bytes(streams[1])
        log_file = d / "run.log"
        log_file.write_text(run_log if run_log is not None else um_run_log(UM2_GPU_SUMMARY), encoding="utf-8")
        body = text if text is not None else TEMPLATE
        wait_stub = ("function Wait-PresentMonCapture($Proc) { throw '" + PM_TIMEOUT_REASON + "' }\n" if wait == "throw" else
                     "function Wait-PresentMonCapture($Proc) { [pscustomobject]@{ status = 'done'; exitCode = 0; stopMethod = 'session_terminate'; exitedBeforeStop = $false; "
                     "terminateExitCode = 0; killUsed = $false; terminateSucceeded = $true; stopCausedByJob = $true } }\n")
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            + gpu_summary_fn(body) + "\n"
            f"$Pub = '{ps(pub)}'\n$FixtureRehearsal = $false\n$SourceCommit = ('1' * 40)\n$ClipId = '{OWNER_CLIP}'\n"
            + (f"$Backend = '{backend}'\n" if backend else "")
            + "function Save-Json($Object, [string]$Path) { [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30)) }\n"
            "function Write-JobTrace([string]$Message) { }\n"
            "function Get-AttrCudaDisplayResultTail([object]$DisplayBlock) { '' }\n"
            + wait_stub
            + "$presentMonProc = $null\n$PresentMonSessionName = 'MLVAttr3-stub'\n"
            f"$legOut = '{ps(d / 'legOut')}'\n"
            "$presentMonPath = Join-Path $legOut 'presentmon.csv'\n"
            "$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'\n$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'\n"
            "$presentMonStreams = [ordered]@{ csvSeenDuringReadiness = $false }\n"
            "$presentMonCaptureStartUtc = [datetime]::UtcNow; $presentMonPreSpawnUtc = $presentMonCaptureStartUtc; $presentMonPostSpawnUtc = $presentMonCaptureStartUtc\n"
            "$presentMonProcessStartUtc = $presentMonCaptureStartUtc; $presentMonCaptureStartUncertaintyMs = 1.0\n"
            "$presentMonTraceReadyVerified = $true; $presentMonTraceReadiness = [ordered]@{ verified = $true }\n"
            "function Repair-PresentMonCsvTail([string]$Path) { [pscustomobject]@{ trimmed = $false; unterminatedTail = 'none'; repairedPath = $null } }\n"
            "$displayWake = [ordered]@{}\n$displayBlock = [ordered]@{ venue = 'ultra-magnus' }\n$rows = @()\n"
            f"$rawLog = [IO.File]::ReadAllText('{ps(log_file)}')\n$measuredSmokeSessionId = '1'\n"
            f"$ContactSheetEnabled = $true\n$contactSheetDir = '{ps(cs)}'\n"
            + wait_block(body) + "\nWrite-Output 'RESULT=NO_FAILURE_BRANCH_TAKEN'\n"
            "if ($null -ne $presentMonCaptureEvidence) { Write-Output ('EVIDENCE=' + ($presentMonCaptureEvidence | ConvertTo-Json -Depth 6 -Compress)) }\n",
            encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        summary_path = pub / "summary.json"
        summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
        return proc.returncode, summary, pub, proc.stdout + proc.stderr


@requires_windows_pwsh
class PresentMonStopEvidenceTests(_StopHarness, unittest.TestCase):
    """Item 1, in the job: whatever way the PresentMon stop ends, its streams are published and presentmon-capture.json says whether the CSV ever existed."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def test_a_clean_stop_with_no_csv_the_um2_shape_publishes_the_streams_and_records_no_csv(self) -> None:
        code, _summary, pub, out = self.run_stop("um2", "done", csv=None, streams=(b"", b"ETW session started\n"))
        self.assertEqual(code, 0, out)
        self.assertIn("NO_FAILURE_BRANCH_TAKEN", out)
        evidence = json.loads(next(l for l in out.splitlines() if l.startswith("EVIDENCE="))[len("EVIDENCE="):])
        self.assertEqual((evidence["csvEverExisted"], evidence["csvSizeAtStop"]), (False, None))
        self.assertIn("ETW session started", (pub / "presentmon-stderr.txt").read_text(encoding="utf-8"))
        self.assertTrue((pub / "presentmon-stdout.txt").exists())

    def test_a_wait_failure_publishes_the_streams_and_its_capture_json_carries_the_existence_record(self) -> None:
        code, _summary, pub, out = self.run_stop("waitfail", "throw", csv=b"h,x\n1,2\n", streams=(b"out\n", b"access denied\n"))
        self.assertEqual(code, 23, out)
        capture = json.loads((pub / "presentmon-capture.json").read_text(encoding="utf-8"))
        self.assertEqual((capture["csvEverExisted"], capture["csvSizeAtStop"]), (True, 8))
        self.assertTrue(capture["streams"]["stderr"]["published"])
        self.assertIn("access denied", (pub / "presentmon-stderr.txt").read_text(encoding="utf-8"))

    def test_the_streams_are_published_after_the_stop_and_before_the_terminal(self) -> None:
        block = wait_block()
        self.assertLess(block.index("Wait-PresentMonCapture $presentMonProc"), block.index("Publish-AttrCudaPresentMonCaptureEvidence"))
        self.assertLess(block.index("Publish-AttrCudaPresentMonCaptureEvidence"), block.rindex("exit 23"))

    def test_the_second_capture_json_statement_carries_the_record_too(self) -> None:
        stmt = _slice(TEMPLATE, CAPTURE_JSON_START, CAPTURE_JSON_END)
        for key in ("csvEverExisted=$presentMonCaptureEvidence.csvEverExisted", "csvSizeAtStop=$presentMonCaptureEvidence.csvSizeAtStop", "streams=$presentMonCaptureEvidence.streams"):
            self.assertIn(key, stmt)
        self.assertIn("csvEverExisted=$presentMonCaptureEvidence.csvEverExisted", wait_block())

    def test_mutation_without_the_evidence_call_the_streams_are_lost_again(self) -> None:
        call = re.search(r"\$presentMonCaptureEvidence = Publish-AttrCudaPresentMonCaptureEvidence [^\n]*", TEMPLATE)
        self.assertIsNotNone(call, "the job calls the evidence function exactly once, after the stop")
        mutated = TEMPLATE.replace(call.group(0), "$presentMonCaptureEvidence = $null", 1)
        code, _summary, pub, out = self.run_stop("mut-evidence", "done", csv=None, streams=(b"", b"why"), text=mutated)
        self.assertEqual(code, 0, out)
        self.assertFalse((pub / "presentmon-stderr.txt").exists(), "the UM state of 2026-10-03: nothing says why")

    def test_the_spawn_failure_publishes_the_streams_too(self) -> None:
        # PresentMon exiting rc=6 at startup (ETW access denied) is the commonest "why": its message is on a stream
        d = self.stmp / "spawn"
        pub = d / "pub"
        pub.mkdir(parents=True)
        (d / "legOut").mkdir()
        (d / "legOut" / "presentmon-stdout.txt").write_bytes(b"")
        (d / "legOut" / "presentmon-stderr.txt").write_bytes(b"error: failed to start trace session (rc=6)\n")
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Pub = '{ps(pub)}'\n$FixtureRehearsal = $false\n$SourceCommit = ('1' * 40)\n$ClipId = '{OWNER_CLIP}'\n"
            "function Save-Json($Object, [string]$Path) { [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30)) }\n"
            "function Write-JobTrace([string]$Message) { }\nfunction Get-AttrCudaDisplayResultTail([object]$DisplayBlock) { '' }\n"
            f"$legOut = '{ps(d / 'legOut')}'\n$presentMonPath = Join-Path $legOut 'presentmon.csv'\n"
            "$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'\n$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'\n"
            "$presentMonStreams = [ordered]@{ csvSeenDuringReadiness = $false }\n"
            "$presentMonSpawnError = 'PRESENTMON_FAILED rc=6'\n$displayWake = [ordered]@{}\n$displayBlock = [ordered]@{ venue = 'ultra-magnus' }\n"
            + _slice(TEMPLATE, SPAWN_START, SPAWN_END) + "\nWrite-Output 'RESULT=NO_FAILURE_BRANCH_TAKEN'\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        self.assertEqual(proc.returncode, 23, proc.stdout + proc.stderr)
        self.assertIn("rc=6", (pub / "presentmon-stderr.txt").read_text(encoding="utf-8"))
        summary = json.loads((pub / "summary.json").read_text(encoding="utf-8"))
        self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE")
        self.assertTrue(summary["presentMonStreams"]["stderr"]["published"])


class _ParseFailureHarness(SliceHarness):
    """Runs the real display-report failure branch against the UM-2 shape."""

    def run_parse_failure(self, name: str, status: str = "PRESENTMON_UNAVAILABLE", gpu_line: str = UM2_GPU_SUMMARY, backend: str | None = None, text: str | None = None,
                          contact_frames: dict[str, bytes] | None = None, enabled: bool = True, prelude: str = "") -> tuple[int, dict, Path, str]:
        d = self.stmp / name
        pub = d / "pub"
        pub.mkdir(parents=True)
        cs = d / "contact-sheet"
        cs.mkdir()
        for fname, data in (contact_frames if contact_frames is not None else SIX_FRAMES).items():
            (cs / fname).write_bytes(data)
        log_file = d / "run.log"
        log_file.write_text(um_run_log(gpu_line), encoding="utf-8")
        body = text if text is not None else TEMPLATE
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            + gpu_summary_fn(body) + "\n"
            f"$Pub = '{ps(pub)}'\n$FixtureRehearsal = $false\n$SourceCommit = ('1' * 40)\n$ClipId = '{OWNER_CLIP}'\n"
            + (f"$Backend = '{backend}'\n" if backend else "")
            + "function Save-Json($Object, [string]$Path) { [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30)) }\n"
            "function Write-JobTrace([string]$Message) { }\nfunction Get-AttrCudaDisplayResultTail([object]$DisplayBlock) { '' }\n"
            f"$rawLog = [IO.File]::ReadAllText('{ps(log_file)}')\n$measuredSmokeSessionId = '1'\n"
            "$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId\n"
            "$gpuFramesTotal = $gpuSummary.gpuReconReadbackFrames + $gpuSummary.gpuTextureReadbackFrames + $gpuSummary.gpuTextureNoReadbackFrames\n"
            f"$displayReport = [pscustomobject]@{{ status = '{status}'; reason = '{UM2_REASON.replace(chr(39), chr(39) * 2)}'; chains = @(); clockBracket = $null }}\n"
            "$displayAsleepOverridden = $false\n$presentMonCaptureStartUtc = [datetime]::UtcNow\n$displayWake = [ordered]@{}\n$displayBlock = [ordered]@{ venue = 'ultra-magnus' }\n"
            "$diagnostics = [ordered]@{}\n$rows = @(1..3)\n$stats = [ordered]@{}\n"
            f"$ContactSheetEnabled = ${'true' if enabled else 'false'}\n$contactSheetDir = '{ps(cs)}'\n"
            + prelude + _slice(body, PARSE_START, PARSE_END) + "\nWrite-Output 'RESULT=NO_FAILURE_BRANCH_TAKEN'\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        summary_path = pub / "summary.json"
        summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
        return proc.returncode, summary, pub, proc.stdout + proc.stderr


@requires_windows_pwsh
class ParseFailureKeepsTheFramesTests(_ParseFailureHarness, unittest.TestCase):
    """Item 2: the UM-2 owner CUDA leg wrote six frames on the venue and the display-report failure branch published none."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def test_the_um2_shape_publishes_the_six_frames_and_the_compose_marker(self) -> None:
        code, summary, pub, out = self.run_parse_failure("um2", gpu_line=UM2_GPU_SUMMARY)
        self.assertEqual(code, 23, out)
        self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE")
        self.assertEqual(summary["gpuFramesTotal"], 474)
        raw = pub / "contact-sheet" / "raw"
        self.assertEqual(sorted(p.name for p in raw.iterdir()), sorted(SIX_FRAMES))
        for name, data in SIX_FRAMES.items():
            self.assertEqual((raw / name).read_bytes(), data)
        marker = (pub / "contact-sheet" / "compose-status.txt").read_text(encoding="utf-8")
        self.assertTrue(marker.startswith("CONTACT_SHEET_COMPOSE_UNAVAILABLE"), marker)
        self.assertFalse((pub / "contact-sheet" / "sheet.png").exists())

    def test_publishing_the_frames_changes_no_number_in_the_summary(self) -> None:
        _c1, off, _p1, _o1 = self.run_parse_failure("neq-off", enabled=False)
        _c2, on, _p2, _o2 = self.run_parse_failure("neq-on", enabled=True)
        strip = lambda s: {k: v for k, v in s.items() if k not in ("presentMonCaptureStartUtc", "artifactRoot")}
        self.assertEqual(strip(off), strip(on))

    def test_no_contact_sheet_run_publishes_no_contact_sheet_directory(self) -> None:
        code, _s, pub, out = self.run_parse_failure("off", enabled=False)
        self.assertEqual(code, 23, out)
        self.assertFalse((pub / "contact-sheet").exists())

    def test_a_run_that_captured_no_frame_writes_no_marker(self) -> None:
        code, _s, pub, out = self.run_parse_failure("empty", contact_frames={})
        self.assertEqual(code, 23, out)
        self.assertFalse((pub / "contact-sheet" / "compose-status.txt").exists())

    def test_a_cuda_leg_that_partly_fell_back_publishes_no_frame(self) -> None:
        # gpu > 0 AND cpu > 0: the frames were not all drawn by the cuda path -- the label would lie (master keeps none for CPU_FALLBACK_DETECTED)
        code, summary, pub, out = self.run_parse_failure("partial", gpu_line=UM_PARTIAL_GPU_SUMMARY_LINE)
        self.assertEqual(code, 23, out)
        self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE", "the typed terminal is unchanged")
        self.assertFalse((pub / "contact-sheet").exists())

    def test_a_cuda_leg_that_fell_back_wholly_publishes_no_frame(self) -> None:
        code, _s, pub, out = self.run_parse_failure("allcpu", gpu_line=UM_CPU_GPU_SUMMARY_LINE)
        self.assertEqual(code, 23, out)
        self.assertFalse((pub / "contact-sheet").exists())

    def test_display_asleep_is_a_different_terminal_and_keeps_its_receipt_shape(self) -> None:
        code, summary, pub, out = self.run_parse_failure("asleep", status="DISPLAY_ASLEEP")
        self.assertEqual(code, 24, out)
        self.assertEqual(summary["result"], "DISPLAY_ASLEEP")
        self.assertFalse((pub / "contact-sheet").exists(), "a verified-zero display result is not a PresentMon failure; its frames stay unlisted")

    def test_the_publish_is_inside_the_branch_before_its_exit_and_after_the_counters_are_read(self) -> None:
        branch = _slice(TEMPLATE, PARSE_START, PARSE_END)
        self.assertLess(branch.index("Publish-AttrCudaContactSheetRawCaptures"), branch.index("exit $displayExitCode"))
        self.assertLess(TEMPLATE.index("$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId"), TEMPLATE.index(PARSE_START))

    def test_the_branch_uses_the_same_counter_gate_as_the_wait_failure_branch(self) -> None:
        wait_gate = re.search(r"\$waitFailureCountersContradictLeg = (-not \(.*\))\n", TEMPLATE)
        parse_gate = re.search(r"\$parseFailureCountersContradictLeg = (-not \(.*\))\n", TEMPLATE)
        self.assertIsNotNone(wait_gate)
        self.assertIsNotNone(parse_gate, "the parse-failure branch states its gate")
        norm = lambda s: s.replace("$waitFailureGpuFramesTotal", "$T").replace("$gpuFramesTotal", "$T").replace("$waitFailureGpuSummary", "$S").replace("$gpuSummary", "$S")
        self.assertEqual(norm(wait_gate.group(1)), norm(parse_gate.group(1)), "one rule, two sites: they must not drift apart")

    def test_the_cpu_variant_swaps_in_the_inverse_gate(self) -> None:
        text = CpuGeneratedJobs.text("cpu")
        self.assertIn("$parseFailureCountersContradictLeg = -not ($gpuFramesTotal -le 0 -and [int64]$gpuSummary.cpuFrames -gt 0)", text)
        self.assertNotIn("$parseFailureCountersContradictLeg = -not ($gpuFramesTotal -gt 0", text)
        # a cpu job's branch (cpu-run counters) lists the frames; a cpu-labelled job over cuda counters does not
        code, _s, pub, out = self.run_parse_failure("cpu-ok", gpu_line=UM_CPU_GPU_SUMMARY_LINE, backend="cpu", text=text)
        self.assertEqual(code, 23, out)
        self.assertTrue((pub / "contact-sheet" / "raw").exists())
        code, _s, pub, out = self.run_parse_failure("cpu-bad", gpu_line=UM2_GPU_SUMMARY, backend="cpu", text=text)
        self.assertEqual(code, 23, out)
        self.assertFalse((pub / "contact-sheet").exists())

    def test_mutation_without_the_publish_call_the_leg_has_no_frame_again(self) -> None:
        call = "$parseFailureRawFrames = Publish-AttrCudaContactSheetRawCaptures -Enabled $ContactSheetEnabled -SourceDir $contactSheetDir -PubRoot $Pub"
        self.assertEqual(TEMPLATE.count(call), 1)
        mutated = TEMPLATE.replace(call, "$parseFailureRawFrames = $null", 1)
        code, _s, pub, out = self.run_parse_failure("mut-pub", text=mutated)
        self.assertEqual(code, 23, out)
        self.assertFalse((pub / "contact-sheet" / "raw").exists(), "the UM state of 2026-10-03: six frames on the venue, none on the leg")

    def test_mutation_without_the_gate_a_partly_fallen_back_leg_lists_frames_again(self) -> None:
        gate = re.search(r"\$parseFailureCountersContradictLeg = -not \(.*\)\n", TEMPLATE).group(0)
        mutated = TEMPLATE.replace(gate, "$parseFailureCountersContradictLeg = $false\n", 1)
        code, _s, pub, out = self.run_parse_failure("mut-gate", gpu_line=UM_PARTIAL_GPU_SUMMARY_LINE, text=mutated)
        self.assertEqual(code, 23, out)
        self.assertTrue((pub / "contact-sheet" / "raw").exists(), "without the gate the frames of a leg that partly fell back are listed (and would be labelled cuda)")

    def test_mutation_without_the_status_restriction_display_asleep_lists_frames(self) -> None:
        self.assertIn("$displayReport.status -eq 'PRESENTMON_UNAVAILABLE'", region_text(TEMPLATE, "DVE-PRESENTMON-EVIDENCE-1"))
        mutated = TEMPLATE.replace("-not $parseFailureCountersContradictLeg -and $displayReport.status -eq 'PRESENTMON_UNAVAILABLE'", "-not $parseFailureCountersContradictLeg", 1)
        self.assertNotEqual(mutated, TEMPLATE)
        _c, _s, pub, _o = self.run_parse_failure("mut-status", status="DISPLAY_ASLEEP", text=mutated)
        self.assertTrue((pub / "contact-sheet" / "raw").exists())


@requires_windows_pwsh
class ParseFailureCarriesThePreloadSampleTests(_ParseFailureHarness, unittest.TestCase):
    """BACHELOR-QUIET-PRELOAD-UNKNOWN-1 R3: the display-report terminal (PRESENTMON_UNAVAILABLE "output does not exist") runs after the smoke run, long after the
    pre-load sample passed the job's gate, and dropped it: the all-CUDA-DUALISO no-CSV legs read UNKNOWN for exactly that reason. DISPLAY_ASLEEP shares the terminal
    but is a venue condition (VENUE_UNHEALTHY), so it keeps today's shape (adversary A1 on c42da8ac)."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def test_r3_a_presentmon_unavailable_display_failure_carries_the_measured_preload_sample(self) -> None:
        code, summary, _pub, out = self.run_parse_failure("preload-pmu", prelude=preload_prelude())
        self.assertEqual(code, 23, out)
        self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE")
        assert_preload_record(self, summary)

    PARSE_RECORD_LINE = "    if ($displayReport.status -eq 'PRESENTMON_UNAVAILABLE') { $displayFailure['cpuQuiescence'] = $cpuQuiescenceRecord }\n"

    def test_r3_a1_display_asleep_is_a_venue_condition_and_carries_no_record(self) -> None:
        # adversary A1 on c42da8ac (display-report sibling): DISPLAY_ASLEEP maps to VENUE_UNHEALTHY (DualVenueRunner VenueConditionResults), never a product
        # receipt, so a quiet sample must not make it a counted class. It shares the terminal and keeps today's shape.
        code, summary, _pub, out = self.run_parse_failure("preload-asleep", status="DISPLAY_ASLEEP", prelude=preload_prelude())
        self.assertEqual(code, 24, out)
        self.assertEqual(summary["result"], "DISPLAY_ASLEEP")
        self.assertNotIn("cpuQuiescence", summary)

    def test_r3_the_assignment_is_its_own_region_after_the_override_record_and_before_the_save(self) -> None:
        branch = _slice(TEMPLATE, PARSE_START, PARSE_END)
        self.assertEqual(branch.count(f"    {PRELOAD_OPEN}\n"), 1)
        self.assertEqual(branch.count(self.PARSE_RECORD_LINE + f"    {PRELOAD_CLOSE}\n"), 1)
        self.assertLess(branch.index("$displayFailure['displayAsleepOverride'] = $displayAsleepOverride"), branch.index(self.PARSE_RECORD_LINE))
        self.assertLess(branch.index(self.PARSE_RECORD_LINE), branch.index("    Save-Json $displayFailure (Join-Path $Pub 'summary.json')"))

    def test_r3_mutation_without_the_assignment_the_sample_is_dropped_again(self) -> None:
        self.assertEqual(TEMPLATE.count(self.PARSE_RECORD_LINE), 1)
        _code, summary, _pub, _out = self.run_parse_failure("preload-mut", prelude=preload_prelude(), text=TEMPLATE.replace(self.PARSE_RECORD_LINE, "", 1))
        self.assertNotIn("cpuQuiescence", summary)

    def test_r3_mutation_without_the_status_gate_display_asleep_is_classed_again(self) -> None:
        mutated = TEMPLATE.replace(self.PARSE_RECORD_LINE, "    $displayFailure['cpuQuiescence'] = $cpuQuiescenceRecord\n", 1)
        self.assertNotEqual(mutated, TEMPLATE)
        _code, summary, _pub, _out = self.run_parse_failure("preload-mut-status", status="DISPLAY_ASLEEP", prelude=preload_prelude(), text=mutated)
        self.assertIn("cpuQuiescence", summary, "the A1 shape: a VENUE_UNHEALTHY terminal carrying a countable sample")


@requires_windows_pwsh
class CpuLegPresentMonWaitFailureIsInformationalTests(_StopHarness, unittest.TestCase):
    """Item 3 (hardening DVE-CPU-PRESENTMON-WAIT-GATES-1): the docs say PresentMon is informational on cpu, yet a cpu leg whose PresentMon hung ended FAIL
    PRESENTMON_UNAVAILABLE exit 23 although its playback passed."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def test_a_cpu_leg_whose_wait_failed_takes_no_terminal(self) -> None:
        text = CpuGeneratedJobs.text("cpu")
        code, summary, _pub, out = self.run_stop("cpu-wait", "throw", csv=None, run_log=um_run_log(UM_CPU_GPU_SUMMARY_LINE), backend="cpu", text=text)
        self.assertEqual(code, 0, out)
        self.assertIn("NO_FAILURE_BRANCH_TAKEN", out)
        self.assertEqual(summary, {}, "no PRESENTMON_UNAVAILABLE summary is written: the leg's own gates write the verdict")

    def test_the_um_cpu_look_job_is_the_same(self) -> None:
        text = CpuGeneratedJobs.text("um-cpu-look")
        code, _summary, _pub, out = self.run_stop("umcpu-wait", "throw", csv=None, run_log=um_run_log(UM_CPU_GPU_SUMMARY_LINE), backend="cpu", text=text)
        self.assertEqual(code, 0, out)
        self.assertIn("NO_FAILURE_BRANCH_TAKEN", out)

    def test_a_cuda_leg_whose_wait_failed_still_ends_in_the_typed_terminal(self) -> None:
        for kind in ("default", "um-cuda"):
            code, summary, _pub, out = self.run_stop(f"cuda-{kind}", "throw", csv=None, text=CpuGeneratedJobs.text(kind))
            self.assertEqual(code, 23, out)
            self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE")

    def test_the_cpu_wait_failure_is_recorded_as_status_unavailable_with_its_reason(self) -> None:
        text = CpuGeneratedJobs.text("cpu")
        d = self.stmp / "override"
        d.mkdir()
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            "function Get-AttrCudaForegroundVerification([string]$LogText) { [pscustomobject]@{ verified = $false; reason = 'stub' } }\n"
            # ATTR3-PRESENTMON-BLIND-OVERRIDE-2: the slice now re-reads the override's inputs through the measured-session functions, so those are stubbed too
            "function Get-AttrCudaMeasuredSessionForegroundVerification([string]$LogText, [string]$MeasuredSessionId) { [pscustomobject]@{ verified = $false; reason = 'stub'; sessionLinePresent = $false } }\n"
            "function Get-AttrCudaMeasuredSessionSwapTelemetry([string]$LogText, [string]$MeasuredSessionId) { [pscustomobject]@{ newFrameSwapCount = 0; sessionLinePresent = $false; appCadence = $null } }\n"
            "$Backend = 'cpu'\n$rawLog = ''\n$measuredSmokeSessionId = '1'\n$earlyAppSwapTelemetry = [pscustomobject]@{ newFrameSwapCount = 0 }\n$appSwapTelemetry = $earlyAppSwapTelemetry\n"
            f"$presentMonWaitError = '{PM_TIMEOUT_REASON}'\n"
            "$displayReport = [pscustomobject]@{ status = 'OK'; reason = $null }\n"
            "$presentMonStatus = 'degraded'; $presentMonStatusReason = $null\n"
            + _slice(text, OVERRIDE_START, PARSE_START) + "\n"
            + _slice(text, STATUS_OVERRIDE_START, OVERRIDE_END) + "\n"
            "Write-Output ('OVERRIDDEN=' + $displayAsleepOverridden)\nWrite-Output ('STATUS=' + $presentMonStatus)\nWrite-Output ('REASON=' + $presentMonStatusReason)\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("OVERRIDDEN=True", out)
        self.assertIn("STATUS=unavailable", out)
        self.assertIn("PRESENTMON_TIMEOUT", out, "the wait failure's own reason is in the status reason")

    def test_mutation_without_the_cpu_edit_a_cpu_leg_fails_on_presentmon_again(self) -> None:
        edit = "if ($null -ne $presentMonWaitError -and $Backend -ne 'cpu') {"
        text = CpuGeneratedJobs.text("cpu")
        self.assertIn(edit, text)
        mutated = text.replace(edit, "if ($null -ne $presentMonWaitError) {", 1)
        code, summary, _pub, out = self.run_stop("mut-cpu", "throw", csv=None, run_log=um_run_log(UM_CPU_GPU_SUMMARY_LINE), backend="cpu", text=mutated)
        self.assertEqual(code, 23, out)
        self.assertEqual(summary["result"], "PRESENTMON_UNAVAILABLE", "the DVE-CPU-PRESENTMON-WAIT-GATES-1 state: a played cpu leg ends FAIL on an informational tool")

    def test_the_default_job_text_is_not_touched_by_the_cpu_edit(self) -> None:
        self.assertIn("if ($null -ne $presentMonWaitError) {", TEMPLATE)
        self.assertNotIn("-and $Backend -ne 'cpu') {\n    # CUDA-PERF-DISPLAY-IDENTITY-HARNESS-3", TEMPLATE)


@requires_windows_pwsh
class ByteIdentityPinIsHonestTests(unittest.TestCase):
    """The default job's byte-identity pin: every line this card adds to the default job is bracketed by its own sentinel pair, the count is pinned, and the pin
    moved to the commit that carries the card's in-place item-1 edits (see test_dual_venue_evidence.BASELINE_COMMIT)."""

    def test_the_default_job_carries_exactly_the_pinned_number_of_bracketed_regions(self) -> None:
        emitted = CpuGeneratedJobs.text("default")
        self.assertEqual(emitted.count("DVE-PRESENTMON-EVIDENCE-1 >>>"), emitted.count("DVE-PRESENTMON-EVIDENCE-1 <<<"))
        self.assertEqual(emitted.count("DVE-PRESENTMON-EVIDENCE-1 >>>"), dve.GeneratorByteIdentityAndVariantTests.PRESENTMON_EVIDENCE_REGIONS)

    def test_the_regions_hold_the_item_2_publish_and_nothing_measured(self) -> None:
        text = region_text(TEMPLATE, "DVE-PRESENTMON-EVIDENCE-1")
        self.assertIn("Publish-AttrCudaContactSheetRawCaptures", text)
        for forbidden in ("Get-AttrCudaPresentMonDisplayReport", "Get-Stats", "Wait-PresentMonCapture", "Start-PresentMonCapture", "$presentMonStatus ="):
            self.assertNotIn(forbidden, text)


if __name__ == "__main__":
    unittest.main()
