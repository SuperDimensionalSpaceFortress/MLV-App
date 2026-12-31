"""PLAYBACK-CLIP-LENGTH-ENFORCE-1 -- the CLASS test for the owner rule of 2026-09-30.

OWNER (repeat violation): "it did not use a long 20-30 second clip. it looped a super short clip. I
have brought this to your attention before and it keeps happening again. DURABLY FIX!"

RULE: any leg that PLAYS the app on a venue uses >= 20 s of real footage, over a window that never
exceeds the clip, and never loops. The 2026-09-22 edition of the rule lived only in prose (its
enforcement card was never built), so every new lane re-broke it. This file is the enforcement:

  1. the gate itself (tools/profiling/gui-smoke-length-gate.ps1) refuses a short / empty / unreadable
     clip, typed and fail-closed, and accepts a ~30 s one -- header check only, no app launch;
  2. the runner (the one choke point every venue playback leg goes through) applies it, never passes
     --loop by default, and refuses -AllowLoop for anything that could be playback evidence;
  3. the runtime backstop: the app prints wrapped/total_frames/clip_seconds and the runner turns a
     wrap into INVALID_LOOPED;
  4. the job generator passes the play window through (no hard-coded -Seconds 40) and refuses a
     fixture at GENERATION time;
  5. a scan of tools/** fails if ANY script launches MLVApp playback without the gate or an explicit,
     commented allowlist entry -- so a NEW launcher cannot silently re-open the hole.
"""

from __future__ import annotations

import ast
import base64
import bdb
import contextlib
import ctypes
import itertools
import json
import math
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor, wait as wait_all
from types import SimpleNamespace
from unittest import mock
from pathlib import Path

from tools.coordination import doctrine_outbox   # its bounded process-tree stop: a Job Object, or a process group
from tools.repo_hygiene.synthetic_mlv import (
    FRAMES_30S_AT_23976,
    FRAMES_SHORT_FIXTURE,
    MLV_EXTENSION,
    block,
    mlv_bytes_with_random_vidf_payload,
    mlvi_header,
    write_header_only_mlv,
    write_synthetic_mlv,
    write_synthetic_mlv_with_blocks,
)

ROOT = Path(__file__).resolve().parents[2]
PROFILING = ROOT / "tools" / "profiling"
GATE = PROFILING / "gui-smoke-length-gate.ps1"
RUNNER = PROFILING / "run-release-gui-smoke.ps1"
JOB_GENERATOR = PROFILING / "bachelor" / "playback-attr-3-cuda-job.ps1"
MAIN_WINDOW = ROOT / "platform" / "qt" / "MainWindow.cpp"
FIXTURES = ROOT / "tests" / "fixtures" / "clips"
TRACKED_LARGE_FIXTURE = FIXTURES / ("large_dual_iso" + MLV_EXTENSION)

PWSH = shutil.which("pwsh")
requires_pwsh = unittest.skipIf(PWSH is None, "pwsh is not on PATH")
requires_windows = unittest.skipUnless(
    os.name == "nt", "the runner's dry run resolves a Windows exe and its build stamp")

EXIT_TOO_SHORT = 41
EXIT_UNKNOWN = 42
EXIT_PASS_THROUGH = 44


_QUOTES = "['\u2018\u2019\u201a\u201b]"   # PowerShell ends a single-quoted string at any of these; a doubled one is itself


def _q(value: object) -> str:
    return "'" + re.sub(f"({_QUOTES})", r"\1\1", str(value)) + "'"


_ROW_CLEANUP_S = 10   # one limit for the whole clean-up of a timed-out row: the tree stop, the reap and the drain together
_TASKKILL_S = 30      # the tree stop's own limit for taskkill, its way without a job; it cannot be shortened from here
_OWN_END_S = 300      # how long a live row's blocker lasts by itself: far past any start of a process. A cut is judged by it
_DRAIN_GAVE_UP = "the drain gave up on the row's pipes"   # the report did not wait for whatever still holds them


def _not_confirmed(unended: str) -> str:
    """What every failed row says of its clean-up, with whatever was seen to fail."""
    seen = f"its process tree was NOT ended: {unended}" if unended else "a child it started may still run"
    return f"clean-up not confirmed: {seen}"


class _RowTimeout(subprocess.TimeoutExpired):
    """A row's time-out. No clean-up here can prove that everything the row started has ended: the row runs before it joins
    its job, a child can leave its process group, and the tree stop drops a killpg error. So the text always says that,
    with whatever was seen to fail. A hung row settles by its own limit plus the clean-up's, and the text names both, and
    what they leave out: the OS calls that start a process, put it in its job or end it have no limit here (the limit's
    clock runs while a row starts, but cannot cut the start), and without a job subprocess.run limits taskkill only
    between its start and its overrun."""

    def __init__(self, cmd, timeout: float, clean_up_s: float, unended: str, job_refused: bool = False) -> None:
        super().__init__(cmd, timeout)
        self.clean_up_s, self.unended, self.job_refused = clean_up_s, unended, job_refused

    def __str__(self) -> str:
        if not self.clean_up_s:   # no process was started, so there is nothing to clean up
            return f"{super().__str__()}, before its process was started"
        outside = ("the OS calls that start a process, put it in its job or end it, decoding what it wrote, "
                   "the time this thread is not run")
        if self.clean_up_s != _ROW_CLEANUP_S:
            outside += ", starting taskkill, or ending one that overruns"
        return (f"{super().__str__()}, then at most {self.clean_up_s} s of clean-up (not counting {outside}); "
                f"{_not_confirmed(self.unended)}")

    def __repr__(self) -> str:
        return f"TimeoutExpired({str(self)!r})"


def _row_job(proc: subprocess.Popen):
    """A Windows Job Object over the row's process: it still reaches the children after the process itself has exited."""
    if os.name != "nt":
        return None
    try:
        return doctrine_outbox._WinJob(proc.pid)
    except OSError:
        proc.job_refused = True   # this row's own refusal, for its time-out to carry
        return None   # the tree stop falls back to taskkill /T


def _clean_up_limit(job) -> float:
    return _ROW_CLEANUP_S + (_TASKKILL_S if os.name == "nt" and job is None else 0)


def _shorten(owner, name: str, left) -> None:
    """From now on owner.<name>(timeout) waits no longer than left(), whatever limit its caller asks for."""
    wait = getattr(owner, name)
    setattr(owner, name, lambda timeout: wait(min(timeout, left())))


# The two modules that start a process, and what in each starts one (or hands the module's names out as data).
_LAUNCHERS = {"subprocess": r"Popen|run|call|check_call|check_output|getoutput|getstatusoutput|__dict__|__getattribute__",
              "os": r"system|popen|startfile|fork|forkpty|spawn\w*|exec\w*|posix_spawnp?|__dict__|__getattribute__"}
_STARTERS = ("asyncio", "multiprocessing", "pty")   # these start processes under names of their own


def _launches_outside_run(source: str) -> list[int]:
    """The lines of `source` that could start a child past _run: a launcher of subprocess or os named (called or not), a
    second name for either module, or a module looked up by its name. The one launch of _run is excused; mock.patch.object
    and a type annotation name a launcher and start nothing. It is a guard against an accident, not a sandbox: a launch
    built from text (eval, exec) is not looked for."""
    tree = ast.parse(source)
    own = [node.func for top in tree.body if isinstance(top, ast.FunctionDef) and top.name == "_run"
           for node in ast.walk(top)
           if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == "Popen"]
    allowed = set(own) if len(own) == 1 else set()
    for node in ast.walk(tree):
        for hint in (getattr(node, "annotation", None), getattr(node, "returns", None)):
            if hint is not None:
                allowed.update(ast.walk(hint))
        # A stand-in that borrows a launcher's methods: it has its own __init__ and calls no other, so it starts nothing.
        if (isinstance(node, ast.ClassDef)
                and any(isinstance(part, ast.FunctionDef) and part.name == "__init__" for part in node.body)
                and not any(isinstance(part, ast.Name) and part.id == "super"
                            or isinstance(part, ast.Attribute) and part.attr == "__init__" for part in ast.walk(node))):
            # Only a base written as the launcher's name: any other expression there runs, and is read like the rest.
            allowed.update(base for base in node.bases if isinstance(base, ast.Attribute))
        if isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name):
            allowed.add(node.value)   # a module named to reach one of its attributes is not a second name for it
        elif isinstance(node, ast.Call) and ast.unparse(node.func) == "mock.patch.object" and node.args:
            allowed.add(node.args[0])
    found = []
    for node in ast.walk(tree):
        if isinstance(node, (ast.Import, ast.ImportFrom)):   # a module of _STARTERS is not imported here at all
            modules = [name.name for name in node.names] if isinstance(node, ast.Import) else [node.module or ""]
            if (any(module.split(".")[0] in _STARTERS for module in modules)
                    or any(name.name == "ProcessPoolExecutor" for name in node.names)):
                found.append(node.lineno)
        if isinstance(node, ast.Attribute) and node.attr == "ProcessPoolExecutor":
            found.append(node.lineno)
        if (isinstance(node, ast.ImportFrom) and any(name.name in ("subprocess", "os", "_os") for name in node.names)
                or isinstance(node, ast.Attribute) and node.attr in ("subprocess", "os", "_os")):
            found.append(node.lineno)   # one of the two under another module's name for it
        elif isinstance(node, ast.ImportFrom) and node.module in _LAUNCHERS:
            found += [node.lineno for name in node.names if re.fullmatch(_LAUNCHERS[node.module] + r"|\*", name.name)]
        elif isinstance(node, ast.Import):
            found += [node.lineno for name in node.names if name.name in _LAUNCHERS and name.asname]
        elif isinstance(node, ast.Name) and node.id in _LAUNCHERS and node not in allowed:
            found.append(node.lineno)   # handed on, bound to another name, or given to getattr or vars
        elif (isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name) and node.value.id in _LAUNCHERS
                and node not in allowed and re.fullmatch(_LAUNCHERS[node.value.id], node.attr)):
            found.append(node.lineno)
        elif (isinstance(node, ast.Call) and ast.unparse(node.func) in ("__import__", "importlib.import_module")
                or isinstance(node, ast.Subscript) and isinstance(node.slice, ast.Constant)
                and node.slice.value in ("subprocess", "os", *_STARTERS)):
            found.append(node.lineno)
    return found


def _reaped(proc) -> bool:
    """POSIX: the row's process has been waited for, so its number may be another's. returncode cannot say alone: a wait
    reaps before it stores the status, and an exception can leave between. A Ctrl+C is held there (_interrupts_held);
    for any other, the kernel still holds a child that has not been waited for, and a look with WNOWAIT does not wait."""
    if proc.returncode is not None:
        return True
    if not getattr(proc, "_child_created", False):   # a stand-in has no process to ask about
        return False
    try:
        os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
    except ChildProcessError:
        return True
    except AttributeError:   # a host without it has only returncode to go by
        return False
    return False


def _end_row_tree(proc: subprocess.Popen, job) -> str:
    """End a row's process and all it started, every step under the one clean-up limit. What was seen to fail, or ''."""
    limit, begun = _clean_up_limit(job), time.monotonic()

    def left() -> float:
        return max(0, limit - (time.monotonic() - begun))

    problems = []
    _shorten(proc, "wait", left)
    if job is not None:
        _shorten(job, "kill_and_wait", left)
    try:
        # A group is signalled by its number, which is the row's only until the row is reaped: after that it may be an
        # unrelated group's. The time-out already says a child may still run.
        if os.name == "nt" or not _reaped(proc):
            doctrine_outbox._kill_route_tree(proc, job)
    except Exception as error:
        problems.append(repr(error))
    try:
        proc.communicate(timeout=min(_ROW_CLEANUP_S, left()))   # the pipes close only once every process holding them is gone
    except subprocess.TimeoutExpired as error:
        problems.append(f"{_DRAIN_GAVE_UP}: {error!r}")
    except Exception as error:
        problems.append(repr(error))
    finally:
        if job is not None:
            job.close()
    return "; ".join(problems)


class _Interrupted(BaseException):
    """A Ctrl+C on its way out of a row's wait; its cause is the KeyboardInterrupt. communicate() reaps an ended leader as
    a KeyboardInterrupt leaves it, and a reaped row's group is never signalled; this passes it by."""


@contextlib.contextmanager
def _interrupts_held():
    """Holds a Ctrl+C for the whole of a row, so it cannot land between making a process or a job and keeping it, before a
    handler has started to hold it, or part way through a clean-up. It gets through only while the row waits for its output
    (_await_output), where everything is kept and a handler is behind it; else it is delivered on the way out. Not while
    the leader is waited for: a wait reaps before it stores the status. There only Python's own handler cuts, at once;
    another may return, late, so it runs where _await_output delivers it, before the time left is read, or on the way
    out. Yields the interrupts still held. Python delivers signals to the main thread only."""
    held = []
    if threading.current_thread() is not threading.main_thread() or signal.getsignal(signal.SIGINT) is None:
        yield held
        return
    before = signal.getsignal(signal.SIGINT)

    def hold(number, frame) -> None:
        waiting, reaping = frame, False
        while waiting is not None and waiting.f_code is not _await_output.__code__:
            reaping = reaping or (waiting.f_code.co_name in ("wait", "_wait")
                                  and waiting.f_code.co_filename == subprocess.__file__)
            waiting = waiting.f_back
        if (waiting is not None and not reaping and callable(before)
                and (before is signal.default_int_handler or waiting.f_locals.get("delivering"))):
            try:
                before(number, frame)
            except KeyboardInterrupt as interrupt:
                raise _Interrupted() from interrupt
        else:
            held.append(number)

    signal.signal(signal.SIGINT, hold)
    try:
        yield held
    finally:
        signal.signal(signal.SIGINT, before)
        if held:
            signal.raise_signal(signal.SIGINT)


def _await_output(proc: subprocess.Popen, left, held: list) -> tuple:
    """The one part of a row that a Ctrl+C may cut. One that arrived before is delivered here, not after the wait, and
    the wait is what left() gives once its handler is back."""
    if held:
        held.clear()
        delivering = True   # read by the hold handler from this frame
        signal.raise_signal(signal.SIGINT)
        delivering = False
    return proc.communicate(timeout=left())


def _run(argv: list[str], *, timeout: float, **options) -> subprocess.CompletedProcess:
    # One limit covers the run AND its output, which ends only when every process holding the pipes (the child and any
    # process it started) has let go. Not subprocess.run or `with`: after a timeout run() on Windows reads the pipes to their
    # end with no limit, and closing a pipe there waits for the thread still reading it.
    if os.name != "nt":
        options["start_new_session"] = True   # its own process group, so the tree can be signalled as one
    begun = time.monotonic()
    proc = job = None
    with _interrupts_held() as held:
        try:
            try:   # from the start: a failure once the process exists, or while it joins its job, still ends it
                if time.monotonic() - begun >= timeout:   # held up before the launch: there is no time left to give it
                    raise _RowTimeout(argv, timeout, 0, "")
                proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **options)
                job = _row_job(proc)
                out, err = _await_output(proc, lambda: max(0, timeout - (time.monotonic() - begun)), held)
                took = time.monotonic() - begun
                if took > timeout:   # the wait can hand over a result that it saw only after the limit
                    raise subprocess.TimeoutExpired(proc.args, timeout)   # then it is a time-out like any other
                if job is not None:
                    job.close()
                done = subprocess.CompletedProcess(proc.args, proc.returncode, out, err)
                done.took_s, done.limit_s = took, timeout   # for the report of a check that fails (_row_report)
                return done
            except subprocess.TimeoutExpired as expired:
                if proc is None:
                    raise
                raise _RowTimeout(proc.args, timeout, _clean_up_limit(job), _end_row_tree(proc, job),
                                  getattr(proc, "job_refused", False)) from expired
            except BaseException as error:   # any other failure, decoding the output too: by then a POSIX row is reaped
                # a Ctrl+C from the wait, which communicate() has now been left by without reaping the row
                failure = error.__cause__ if isinstance(error, _Interrupted) else error
                if proc is not None:
                    failure.add_note(_not_confirmed(_end_row_tree(proc, job)))
                raise failure
        finally:
            # A failure inside a handler above, or in the clean-up it called: closing the job still ends what is in it.
            # Closing it twice does nothing.
            if job is not None:
                job.close()


_REPORT_LINES, _REPORT_LINE_CHARS = 20, 500   # what a failed check shows of each output, from its end


def _how_it_ended(code: int) -> str:
    if code < 0:
        name = next((known.name for known in signal.Signals if known == -code), "no name here")
        return f"exit code {code}: ended by signal {-code} ({name})"
    hexed = f" (0x{code:08X})" if code > 255 else ""
    caught = f"; a process that catches signal {code - 128} can exit with this too" if 128 < code < 192 else ""
    return f"exit code {code}{hexed}: no signal ended it{caught}"


def _last_lines(text: str | None) -> str:
    lines = (text or "").splitlines()[-_REPORT_LINES:]
    return "".join(f"\n    {line[-_REPORT_LINE_CHARS:]}" for line in lines) or "\n    (nothing)"


def _row_report(proc: subprocess.CompletedProcess, why: str) -> str:
    """What a failed check of a child says. The child's outputs can both be empty, as on hosted Ubuntu (r17), so they are
    never all of it. A _run that ran out of time gives no result to report: it raises _RowTimeout instead."""
    took = getattr(proc, "took_s", None)   # _run keeps it and the limit; a stand-in's result has neither
    spent = ("how long it took was not measured" if took is None
             else f"took {took:.3f} s; its time limit of {proc.limit_s} s did not run out")
    return (f"{why}: {_how_it_ended(proc.returncode)}; {spent}\n"
            f"  last lines of stdout:{_last_lines(proc.stdout)}\n  last lines of stderr:{_last_lines(proc.stderr)}")


def _decoded(proc: subprocess.CompletedProcess, decode=json.loads):
    """What a child printed, decoded. A child that did not exit 0, or whose output does not decode, is reported by
    _row_report, which shows only the last lines: a decoder's own text is cut at its first colon, past which it quotes."""
    if proc.returncode != 0:
        raise AssertionError(_row_report(proc, "the row's process failed"))
    try:
        return decode(proc.stdout)
    except Exception as error:   # a value nested too deep raises RecursionError, which is no ValueError
        why = f"{type(error).__name__}: {str(error).split(': ', 1)[0]}"
        raise AssertionError(_row_report(proc, f"the row's output is not a verdict ({why})")) from None


def _pwsh(script: str, *, timeout: int = 120) -> subprocess.CompletedProcess:
    return _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script],
                timeout=timeout)


def _json_once(text: str):
    """json.loads for a verdict: a field written twice is refused, where json.loads keeps the last one."""
    def fields(pairs: list[tuple]) -> dict:
        if len(dict(pairs)) != len(pairs):   # no `assert` in a verdict check: python -O drops it
            raise AssertionError(f"a field is doubled: {text!r}")
        return dict(pairs)
    def constant(name: str):
        raise AssertionError(f"{name} is not JSON: {text!r}")

    return json.loads(text, object_pairs_hook=fields, parse_constant=constant)


def src_slice(src: str, start: str, end: str, skip: int = 0) -> str:
    """The text of src from the first `start` up to (not including) the first `end` found after it (skip characters past start)."""
    a = src.index(start)
    return src[a:src.index(end, a + skip)]


def _gate(path: Path, window: float, start_frame: int = 0) -> dict:
    """Runs Test-GuiSmokeClipLength on one clip and returns its verdict object."""
    proc = _pwsh(
        f". {_q(GATE)}; "
        f"Test-GuiSmokeClipLength -Path {_q(path)} -WindowSeconds {window} -StartFrame {start_frame} "
        "| ConvertTo-Json -Compress"
    )
    return _decoded(proc)


class _RowCase(unittest.TestCase):
    """Every test class of this file. An exception that a row leaves active in the thread stays there: each later test of
    the same process then runs inside it, and every traceback it makes gets a chained part (19 failures in another file of
    the same CI shard). So the row that leaves one is failed, by its name."""

    _entered_with = None   # debug() does not go through run()

    def run(self, result=None):
        self._entered_with = sys.exc_info()[1]   # what a caller inside an `except` is handling is not the test's
        return super().run(result)

    def tearDown(self) -> None:
        left = sys.exc_info()[1]
        if left is not self._entered_with:
            self.assertIsNone(left, f"{self.id()} left an exception active in the thread: {type(left).__name__}")


class _TmpCase(_RowCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="clip-length-gate-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(os.path.realpath(self._tmp.name))

    def clip(self, name: str, frames: int, **kwargs) -> Path:
        return write_synthetic_mlv(self.tmp / (name + MLV_EXTENSION), frames, **kwargs)


@requires_pwsh
class ClipLengthGateTests(_TmpCase):
    """1. The gate: header only, typed, fail closed."""

    def test_a_16_frame_clip_is_refused_too_short(self) -> None:
        verdict = _gate(self.clip("sixteen", FRAMES_SHORT_FIXTURE), 24)
        self.assertEqual(verdict["verdict"], "CLIP_TOO_SHORT", verdict)
        self.assertRegex(verdict["message"], r"^CLIP_TOO_SHORT \(clip=0\.667 window=24\)$")

    def test_a_zero_frame_clip_is_length_unknown_not_a_pass(self) -> None:
        verdict = _gate(self.clip("zero", 0), 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=zero_frames)")

    def test_a_720_frame_clip_at_23976_is_accepted(self) -> None:
        verdict = _gate(self.clip("thirty", FRAMES_30S_AT_23976), 24)
        self.assertEqual(verdict["verdict"], "OK", verdict)
        self.assertAlmostEqual(verdict["clipSeconds"], 30.03, places=2)

    def test_the_20_second_floor_is_exact(self) -> None:
        # 479 frames / 23.976 = 19.98 s (refused); 480 frames = 20.02 s (accepted).
        self.assertEqual(_gate(self.clip("f479", 479), 20)["verdict"], "CLIP_TOO_SHORT")
        self.assertEqual(_gate(self.clip("f480", 480), 20)["verdict"], "OK")

    def test_the_window_may_not_exceed_the_clip(self) -> None:
        # 600 frames = 25.03 s: fine for a 24 s window, refused for the old hard-coded 40 s window.
        clip = self.clip("twentyfive", 600)
        self.assertEqual(_gate(clip, 24)["verdict"], "OK")
        refused = _gate(clip, 40)
        self.assertEqual(refused["verdict"], "CLIP_TOO_SHORT", refused)
        self.assertRegex(refused["message"], r"^CLIP_TOO_SHORT \(clip=25.025 window=40\)$")

    def test_the_window_is_measured_from_the_start_frame(self) -> None:
        # 25.03 s clip, start at frame 240 (10.01 s in): 15.02 s remain, a 24 s window overruns.
        clip = self.clip("startframe", 600)
        self.assertEqual(_gate(clip, 24, start_frame=0)["verdict"], "OK")
        self.assertEqual(_gate(clip, 24, start_frame=240)["verdict"], "CLIP_TOO_SHORT")

    def test_an_unreadable_header_fails_closed(self) -> None:
        cases = {
            "badmagic": (mlvi_header(720, magic=b"NOPE"), "bad_magic"),
            "truncated": (mlvi_header(720)[:40], "header_truncated"),
            "empty": (b"", "header_truncated"),
            # header validity precedes the block walk: a zero-fps header alone reports bad_fps, not header_vidf_count_mismatch
            "zero_fps": (mlvi_header(720, fps_denom=0), "bad_fps"),
            "zero_fps_with_blocks": (mlvi_header(720, fps_denom=0) + b"".join(block(b"VIDF") for _ in range(720)), "bad_fps"),
        }
        for name, (payload, reason) in cases.items():
            with self.subTest(name):
                path = self.tmp / (name + MLV_EXTENSION)
                path.write_bytes(payload)
                verdict = _gate(path, 24)
                self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
                self.assertEqual(verdict["message"], f"CLIP_LENGTH_UNKNOWN (reason={reason})")

    def test_a_missing_file_fails_closed(self) -> None:
        verdict = _gate(self.tmp / ("absent" + MLV_EXTENSION), 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)

    def test_a_spanned_set_is_summed_and_must_be_complete(self) -> None:
        guid = 0xABCDEF0123456789
        first = write_synthetic_mlv(self.tmp / ("span" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=guid)
        # Only one of two parts on disk: the length is UNKNOWN, never "400 frames = too short".
        incomplete = _gate(first, 24)
        self.assertEqual(incomplete["verdict"], "CLIP_LENGTH_UNKNOWN", incomplete)
        self.assertEqual(incomplete["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_incomplete)")
        # Both parts: 400 + 400 = 800 frames = 33.37 s. (The part is named exactly as the app probes it, the first part's own
        # case, so this holds on the case-sensitive ubuntu shard too: GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1, adversary A1.)
        write_synthetic_mlv(self.tmp / ("span" + self._probed(0)), 400, file_num=1, file_count=2, guid=guid)
        complete = _gate(first, 24)
        self.assertEqual(complete["verdict"], "OK", complete)
        self.assertAlmostEqual(complete["clipSeconds"], 33.37, places=2)

    def test_a_spanned_set_from_two_recordings_is_unknown(self) -> None:
        first = write_synthetic_mlv(self.tmp / ("mix" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=1)
        write_synthetic_mlv(self.tmp / ("mix" + self._probed(0)), 400, file_num=1, file_count=2, guid=2)
        verdict = _gate(first, 24)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_mismatch)")

    # GUI-SMOKE-LENGTH-GATE-VIDF-COUNT-1: the app plays the VIDF blocks it indexes (src/mlv/video_mlv.c, the
    # `video_frames++` of the block walk, assigned to video->frames and read back by getMlvFrames), not the MLVI
    # header's videoFrameCount. M16-1243's headers declared 612 frames while 937 VIDF blocks were indexed.
    def test_the_vidf_block_count_outranks_an_understating_header(self) -> None:
        # Header says 400 (16.7 s: too short); the file really holds 720 VIDF blocks (30.03 s, what the app plays).
        path = write_synthetic_mlv_with_blocks(self.tmp / ("understated" + MLV_EXTENSION), 400, FRAMES_30S_AT_23976)
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "OK", verdict)
        self.assertEqual(verdict["frames"], FRAMES_30S_AT_23976, verdict)
        self.assertAlmostEqual(verdict["clipSeconds"], 30.03, places=2)

    def test_the_start_frame_cap_follows_the_vidf_count_not_the_header(self) -> None:
        path = write_synthetic_mlv_with_blocks(self.tmp / ("startcap" + MLV_EXTENSION), 400, FRAMES_30S_AT_23976)
        # 600 frames in leaves 120 frames = 5.0 s, under the 24 s window; 120 frames in leaves 25.0 s.
        self.assertEqual(_gate(path, 24, start_frame=600)["verdict"], "CLIP_TOO_SHORT")
        self.assertEqual(_gate(path, 24, start_frame=120)["verdict"], "OK")

    def test_a_header_that_overstates_is_corrected_down_to_the_vidf_count(self) -> None:
        path = write_synthetic_mlv_with_blocks(self.tmp / ("overstated" + MLV_EXTENSION), 720, 100)
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_TOO_SHORT", verdict)
        self.assertEqual(verdict["frames"], 100, verdict)

    def test_a_spanned_set_sums_the_vidf_blocks_of_every_part(self) -> None:
        guid = 0x1122334455667788
        first = write_synthetic_mlv_with_blocks(self.tmp / ("vspan" + MLV_EXTENSION), 200, 400,
                                                file_num=0, file_count=3, guid=guid)
        write_synthetic_mlv_with_blocks(self.tmp / ("vspan" + self._probed(0)), 200, 300, file_num=1, file_count=3, guid=guid)
        write_synthetic_mlv_with_blocks(self.tmp / ("vspan" + self._probed(1)), 212, 237, file_num=2, file_count=3, guid=guid)
        verdict = _gate(first, 24)
        self.assertEqual(verdict["frames"], 937, verdict)
        self.assertAlmostEqual(verdict["clipSeconds"], 39.08, places=2)

    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 (d2): the app opens the first part, then probes <base>.M00, .M01 ... by NAME
    # until one is missing (src/mlv/video_mlv.c load_all_chunks); it reads no fileNum / fileCount. Bachelor M16-1457's first
    # part declares fileCount <= 1, so the header-led gate counted 1671 frames where the app plays 2859.
    def _span(self, name: str, first_count: int, parts: dict, guid: int = 0x5A5A0001) -> Path:
        """The first part (400 VIDF, file_count=first_count) plus each `parts` suffix -> (file_num, file_count, guid)."""
        first = write_synthetic_mlv(self.tmp / (name + MLV_EXTENSION), 400, file_num=0, file_count=first_count, guid=guid)
        for suffix, (num, count, part_guid) in parts.items():
            write_synthetic_mlv(self.tmp / (name + suffix), 400, file_num=num, file_count=count, guid=part_guid)
        return first

    # The name the app probes for part n: the first part's path with its LAST TWO characters replaced by the two-digit
    # number (load_all_chunks: strcpy(&filename[strlen(filename) - 2], seq_name)), so it keeps the first part's own case.
    # MLV_EXTENSION is lower case, so the probed names here end ".m00", ".m01" ... and hold on a case-sensitive file system.
    @staticmethod
    def _probed(n: int) -> str:
        return MLV_EXTENSION[:-2] + f"{n:02d}"

    def _case_insensitive_tmp(self) -> bool:
        probe = self.tmp / "case-probe-lower"
        probe.write_bytes(b"")
        try:
            return (self.tmp / "CASE-PROBE-LOWER").exists()
        finally:
            probe.unlink()

    def test_g1_an_under_declaring_first_part_still_counts_the_probed_m00(self) -> None:
        verdict = _gate(self._span("g1", 1, {self._probed(0): (1, 1, 0x5A5A0001)}), 24)
        self.assertEqual(verdict["verdict"], "OK", verdict)
        self.assertEqual(verdict["frames"], 800, verdict)

    def test_g2_a_zero_file_count_header_still_counts_the_probed_m00(self) -> None:
        verdict = _gate(self._span("g2", 0, {self._probed(0): (1, 0, 0x5A5A0001)}), 24)
        self.assertEqual(verdict["frames"], 800, verdict)

    def test_g3_a_probed_part_from_another_recording_fails_closed(self) -> None:
        verdict = _gate(self._span("g3", 1, {self._probed(0): (1, 1, 0x5A5A0002)}), 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_mismatch)")

    def test_g4_a_gap_ends_the_probed_set_as_it_does_in_the_app(self) -> None:
        verdict = _gate(self._span("g4", 1, {self._probed(0): (1, 1, 0x5A5A0001), self._probed(2): (3, 1, 0x5A5A0001)}), 24)
        self.assertEqual(verdict["frames"], 800, verdict)

    def test_g5_a_sibling_in_the_other_case_counts_only_where_the_app_can_open_it(self) -> None:
        # adversary e8eeaee1 A1: the app opens the probed NAME, so a sibling whose extension differs in case from the first
        # part's is a part only on a case-insensitive volume (the venues' NTFS). On a case-sensitive one (the ubuntu CI shard)
        # fopen misses it and the app plays the first part alone.
        other_case = self._probed(0).swapcase()
        verdict = _gate(self._span("g5", 1, {other_case: (1, 1, 0x5A5A0001)}), 24)
        self.assertEqual(verdict["frames"], 800 if self._case_insensitive_tmp() else 400, verdict)

    def test_g7_a_sibling_whose_base_differs_in_case_counts_only_where_the_app_can_open_it(self) -> None:
        # The same rule from the base-name side: on a case-insensitive volume fopen("g7" + probed) opens "G7" + probed, so the
        # app plays it and the count must include it; on a case-sensitive volume it does not exist for the app.
        first = write_synthetic_mlv(self.tmp / ("g7" + MLV_EXTENSION), 400, file_num=0, file_count=1, guid=0x5A5A0001)
        write_synthetic_mlv(self.tmp / ("G7" + self._probed(0)), 400, file_num=1, file_count=1, guid=0x5A5A0001)
        verdict = _gate(first, 24)
        self.assertEqual(verdict["frames"], 800 if self._case_insensitive_tmp() else 400, verdict)

    def test_g6_a_declared_three_part_set_with_a_gap_is_incomplete(self) -> None:
        verdict = _gate(self._span("g6", 3, {self._probed(0): (1, 3, 0x5A5A0001), self._probed(2): (2, 3, 0x5A5A0001)}), 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_incomplete)")

    # adversary f408901c A1: a header that DECLARES the set is followed by the same probed names (the app reads no fileCount),
    # so its parts are found exactly as the app finds them: by the probed name, as the file system resolves it.
    def test_g8_a_declared_part_whose_base_differs_in_case_counts_only_where_the_app_can_open_it(self) -> None:
        first = write_synthetic_mlv(self.tmp / ("g8" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=0x5A5A0001)
        write_synthetic_mlv(self.tmp / ("G8" + self._probed(0)), 400, file_num=1, file_count=2, guid=0x5A5A0001)
        verdict = _gate(first, 24)
        if self._case_insensitive_tmp():
            self.assertEqual(verdict["frames"], 800, verdict)
        else:
            self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_incomplete)")

    def test_g9_a_declared_part_in_the_other_case_counts_only_where_the_app_can_open_it(self) -> None:
        verdict = _gate(self._span("g9", 2, {self._probed(0).swapcase(): (1, 2, 0x5A5A0001)}), 24)
        if self._case_insensitive_tmp():
            self.assertEqual(verdict["frames"], 800, verdict)
        else:
            self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=spanned_set_incomplete)")

    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r4 (adversary ff851a0b A1/A2). A case-sensitive directory cannot be made without
    # elevation, so the parity decision is a pure function over the directory's entry names and is driven with the listings
    # such a directory would give.
    def _binding_matches(self, gate_parts: list, bound_parts: list, entries: list) -> bool:
        def arr(items: list) -> str:
            return "@(" + ",".join(_q(item) for item in items) + ")" if items else "@()"
        proc = _pwsh(f". {_q(GATE)}; Test-GuiSmokeBindingMatchesGateParts -GateParts {arr(gate_parts)} "
                     f"-BoundParts {arr(bound_parts)} -DirectoryEntries {arr(entries)}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return proc.stdout.strip() == "True"

    def test_r4_a1_the_binding_must_be_the_files_the_gate_counted_not_a_case_variant_of_them(self) -> None:
        d = str(self.tmp) + os.sep
        mlv, hidden_m00, other_m00 = d + "clip.MLV", d + "clip.M00", d + "clip.m00"
        # A case-sensitive directory holding the counted (hidden) clip.M00 AND a visible, different clip.m00: the binding
        # lists the visible one. Equal counts and equal case-folded paths, yet not the file the gate counted.
        self.assertFalse(self._binding_matches([mlv, hidden_m00], [mlv, other_m00], ["clip.MLV", "clip.M00", "clip.m00"]))
        # The binding that lists the counted file passes, even though a case variant sits beside it.
        self.assertTrue(self._binding_matches([mlv, hidden_m00], [mlv, hidden_m00], ["clip.MLV", "clip.M00", "clip.m00"]))
        # A case-insensitive volume: one entry, resolved from another spelling of its name, is that file.
        self.assertTrue(self._binding_matches([mlv, d + "clip.m00"], [mlv, hidden_m00], ["clip.MLV", "clip.M00"]))
        # Two case variants and neither is the spelling the gate used: ambiguous, so refused.
        self.assertFalse(self._binding_matches([d + "clip.mlv"], [d + "clip.MLV"], ["clip.MLV", "clip.Mlv"]))
        # Counts differ (the G8 case: the gate counts a part the binding never lists), and an empty binding.
        self.assertFalse(self._binding_matches([mlv, hidden_m00], [mlv], ["clip.MLV", "clip.M00"]))
        self.assertFalse(self._binding_matches([mlv], [], ["clip.MLV"]))
        # A name the directory does not hold is not a counted file.
        self.assertFalse(self._binding_matches([mlv], [mlv], []))

    def test_r4_a2_the_gates_parts_are_full_paths_even_for_a_relative_input(self) -> None:
        clip = write_synthetic_mlv(self.tmp / ("rel" + MLV_EXTENSION), 400, file_num=0, file_count=1, guid=0x5A5A0001)
        proc = _run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
             f". {_q(GATE)}; (Get-GuiSmokeClipLength -Path ('.' + [IO.Path]::DirectorySeparatorChar + {_q(clip.name)})).parts "
             "| ConvertTo-Json -Compress"],
            timeout=120, cwd=str(self.tmp))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        parts = json.loads(proc.stdout)
        parts = parts if isinstance(parts, list) else [parts]
        self.assertEqual([p.lower() for p in parts], [str(clip).lower()])

    def test_other_blocks_are_skipped_and_only_vidf_is_counted(self) -> None:
        path = self.tmp / ("mixed" + MLV_EXTENSION)
        body = b"".join(block(b"VIDF") + block(b"AUDF") + block(b"NULL", 40) for _ in range(30))
        write_synthetic_mlv_with_blocks(path, 5, 0, extra=body)
        verdict = _gate(path, 1, start_frame=0)
        self.assertEqual(verdict["frames"], 30, verdict)

    def test_a_clip_with_blocks_but_no_vidf_is_a_typed_mismatch_not_the_header_count(self) -> None:
        path = write_synthetic_mlv_with_blocks(self.tmp / ("novidf" + MLV_EXTENSION), 720, 0, extra=block(b"AUDF"))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=header_vidf_count_mismatch)")

    # r4 (sol r3 BLOCKER): the count-or-fail-closed rule has no header-only exception. A file cut off right after its
    # MLVI header holds zero playable VIDF blocks (src/mlv/video_mlv.c rejects zero indexed frames), so the declared
    # count is never admitted in its place.
    def test_a_header_only_clip_declaring_720_frames_is_length_unknown_never_ok(self) -> None:
        path = write_header_only_mlv(self.tmp / ("headeronly" + MLV_EXTENSION), FRAMES_30S_AT_23976)
        self.assertEqual(path.stat().st_size, 52)
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=header_vidf_count_mismatch)")

    def test_an_mlvi_block_that_skips_beyond_eof_is_length_unknown_never_ok(self) -> None:
        # The MLVI block declares 1 MB in a 52-byte file: the walk skips past EOF having seen no VIDF at all.
        path = self.tmp / ("oversizedmlvi" + MLV_EXTENSION)
        path.write_bytes(mlvi_header(FRAMES_30S_AT_23976, block_size=1_000_000))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=header_vidf_count_mismatch)")
        # ... and with 720 real VIDF blocks behind it: an MLVI block that swallows them is still not a clip.
        path.write_bytes(mlvi_header(FRAMES_30S_AT_23976, block_size=1_000_000) + b"".join(
            block(b"VIDF") for _ in range(FRAMES_30S_AT_23976)))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)

    def test_a_trailing_vidf_block_that_runs_past_eof_fails_closed(self) -> None:
        # 720 whole VIDF blocks, then one whose declared size reaches past the end of the file.
        path = write_synthetic_mlv_with_blocks(self.tmp / ("overrun" + MLV_EXTENSION), FRAMES_30S_AT_23976,
                                               FRAMES_30S_AT_23976, extra=block(b"VIDF", size=1_000_000))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=vidf_count_unverified)")

    def test_a_zero_frame_header_with_no_blocks_is_still_zero_frames(self) -> None:
        verdict = _gate(write_header_only_mlv(self.tmp / ("emptyheader" + MLV_EXTENSION), 0), 24)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=zero_frames)")

    def test_a_block_walk_that_cannot_finish_fails_closed_and_typed(self) -> None:
        # blockSize 8 is below the 16-byte block header: the app refuses such a file (MLV_ERR_INVALID).
        path = write_synthetic_mlv_with_blocks(self.tmp / ("badsize" + MLV_EXTENSION), 720, 10,
                                               extra=block(b"VIDF", size=8))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=vidf_count_unverified)")

    def test_a_header_in_front_of_a_random_body_is_refused_as_a_vidf_mismatch(self) -> None:
        # The shape test_attr3_owner_clip_stage_stall used before this card: a genuine header, then random bytes.
        path = self.tmp / ("randombody" + MLV_EXTENSION)
        path.write_bytes(mlvi_header(FRAMES_30S_AT_23976) + os.urandom(700_000 - 52))
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "CLIP_LENGTH_UNKNOWN", verdict)
        self.assertEqual(verdict["message"], "CLIP_LENGTH_UNKNOWN (reason=header_vidf_count_mismatch)")

    def test_a_random_payload_clip_of_a_fixed_size_still_counts_its_frames(self) -> None:
        path = self.tmp / ("randompayload" + MLV_EXTENSION)
        data = mlv_bytes_with_random_vidf_payload(FRAMES_30S_AT_23976, 700_000)
        path.write_bytes(data)
        self.assertEqual(len(data), 700_000)
        verdict = _gate(path, 24)
        self.assertEqual(verdict["verdict"], "OK", verdict)
        self.assertEqual(verdict["frames"], FRAMES_30S_AT_23976, verdict)

    def test_the_block_walk_is_bounded(self) -> None:
        path = write_synthetic_mlv_with_blocks(self.tmp / ("bounded" + MLV_EXTENSION), 720, 50)
        proc = _pwsh(
            f". {_q(GATE)}; $script:GuiSmokeVidfWalkMaxBlocks = 10; "
            f"Get-GuiSmokeClipLength -Path {_q(path)} | ConvertTo-Json -Compress"
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        result = json.loads(proc.stdout)
        self.assertFalse(result["known"], result)
        self.assertEqual(result["reason"], "vidf_count_unverified", result)

    def test_messages_never_name_the_clip_path(self) -> None:
        verdict = _gate(self.clip("distinctive_name_xyz", 16), 24)
        self.assertNotIn("distinctive_name_xyz", json.dumps(verdict["message"]))
        self.assertNotIn(str(self.tmp), json.dumps(verdict["message"]))

    def test_both_tracked_fixtures_are_refused(self) -> None:
        for stem in ("tiny_dual_iso", "large_dual_iso"):
            with self.subTest(stem):
                fixture = FIXTURES / (stem + MLV_EXTENSION)
                self.assertTrue(fixture.is_file(), "tracked fixture missing")
                self.assertEqual(_gate(fixture, 24)["verdict"], "CLIP_TOO_SHORT")


    # ---- ENFORCE-2: the PLAY WINDOW of an evidence run is >= 20 s too -------------------------------------

    def test_a_play_window_under_20_seconds_is_refused_even_on_a_long_clip(self) -> None:
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        verdict = _gate(thirty, 10)
        self.assertEqual(verdict["verdict"], "PLAY_WINDOW_TOO_SHORT", verdict)
        self.assertEqual(verdict["message"], "PLAY_WINDOW_TOO_SHORT (window=10 required=20)")
        self.assertEqual(_gate(thirty, 19.5)["verdict"], "PLAY_WINDOW_TOO_SHORT")
        self.assertEqual(_gate(thirty, 20)["verdict"], "OK")
        self.assertEqual(_gate(thirty, 24)["verdict"], "OK")

    # ---- PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): HFR (>= 50 fps native) clips need 10 s ------------
    # "Amend rule so that hfr 60fps clips are allowed to be 10 seconds". The floor is Get-GuiSmokeMinPlaySeconds of the
    # clip's HEADER fps; every other clip, and an unknown fps, keeps 20 s.

    def test_hfr_pins_from_the_clip_header(self) -> None:
        hfr_5994 = self.clip("hfr5994", 720, fps_nom=60000, fps_denom=1001)     # 12.01 s
        self.assertEqual(_gate(hfr_5994, 10)["verdict"], "OK")                      # 59.94 fps 10 s ACCEPTED
        refused = _gate(hfr_5994, 9.9)                                              # 59.94 fps 9.9 s REFUSED
        self.assertEqual(refused["verdict"], "PLAY_WINDOW_TOO_SHORT", refused)
        self.assertEqual(refused["message"], "PLAY_WINDOW_TOO_SHORT (window=9.9 required=10)")
        # a 59.94 clip under 10 s of footage cannot be played (or looped) to 10 s
        self.assertEqual(_gate(self.clip("hfr599", 599, fps_nom=60000, fps_denom=1001), 10)["verdict"], "CLIP_TOO_SHORT")
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        refused = _gate(thirty, 10)                                                 # 23.976 fps 10 s REFUSED
        self.assertEqual(refused["message"], "PLAY_WINDOW_TOO_SHORT (window=10 required=20)")
        self.assertEqual(_gate(thirty, 20)["verdict"], "OK")                        # 23.976 fps 20 s ACCEPTED
        self.assertEqual(_gate(self.clip("fifty", 600, fps_nom=50, fps_denom=1), 10)["verdict"], "OK")   # 50 fps 10 s ACCEPTED
        # a 12 s 29.97 clip stays under its 20 s floor however short the window
        self.assertEqual(_gate(self.clip("ntsc", 360, fps_nom=30000, fps_denom=1001), 20)["verdict"], "CLIP_TOO_SHORT")
        # unknown fps: the length cannot be read, fail closed (never the 10 s floor)
        self.assertEqual(_gate(self.clip("nofps", 720, fps_nom=60000, fps_denom=0), 10)["verdict"], "CLIP_LENGTH_UNKNOWN")

    def test_the_floor_derivation_table(self) -> None:
        proc = _pwsh(
            f". {_q(GATE)}; "
            "@(59.94, 60, 50, 120, 49.999, 29.97, 23.976, 0, -60, 'NaN', 'Infinity', 'abc', $null, $true) | "
            "ForEach-Object { Get-GuiSmokeMinPlaySeconds -NativeFps $_ }; "
            "Get-GuiSmokeMinPlaySeconds; Get-GuiSmokeMinPlayWindowMs -NativeFps 59.94; Get-GuiSmokeMinPlayWindowMs -NativeFps 23.976; "
            "Get-GuiSmokeMinPresentedFrames -Fps 59.94; Get-GuiSmokeMinPresentedFrames -Fps 23.976")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(proc.stdout.split(),
                         ["10", "10", "10", "10", "20", "20", "20", "20", "20", "20", "20", "20", "20", "20", "20",
                          "10000", "20000", "600", "480"])

    def test_clip_only_is_the_explicit_opt_out_for_callers_that_play_nothing(self) -> None:
        def gate(path: Path, extra: str) -> dict:
            proc = _pwsh(f". {_q(GATE)}; Test-GuiSmokeClipLength -Path {_q(path)} -WindowSeconds 0 {extra} | ConvertTo-Json -Compress")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        self.assertEqual(gate(thirty, "")["verdict"], "PLAY_WINDOW_TOO_SHORT")     # window 0 is a window under the floor
        self.assertEqual(gate(thirty, "-ClipOnly")["verdict"], "OK")
        self.assertEqual(gate(self.clip("sixteen", FRAMES_SHORT_FIXTURE), "-ClipOnly")["verdict"], "CLIP_TOO_SHORT")

    def test_a_conformed_high_frame_rate_clip_is_gated_in_source_seconds_at_its_native_fps(self) -> None:
        """HUB RULING 2026-10-30T22:17:51Z (HFR-10S-1's unit, docs/playback-clip-length-rule.md): a play window is SOURCE seconds at the clip's NATIVE
        fps, conformed or not -- a 24 fps conform changes the pace, never the footage the window must cover. 969 frames at 59.94 fps (M16-1456's
        shape) are 16.17 s, so a 25 s window is refused pre-launch; 1667 frames (M16-1457's) are 27.8 s and pass it."""
        hfr = {"fps_nom": 59940, "fps_denom": 1000}
        short, long_ = self.clip("hfr969", 969, **hfr), self.clip("hfr1667", 1667, **hfr)
        refused = _gate(short, 25)
        self.assertEqual(refused["verdict"], "CLIP_TOO_SHORT", refused)
        self.assertAlmostEqual(refused["clipSeconds"], 969 / 59.94, places=2)
        self.assertAlmostEqual(refused["fps"], 59.94, places=3)
        self.assertEqual(_gate(short, 16)["verdict"], "OK")                          # 16 s of the 16.17 s
        self.assertEqual(_gate(short, 17)["verdict"], "CLIP_TOO_SHORT")
        self.assertEqual(_gate(long_, 25)["verdict"], "OK")
        self.assertEqual(_gate(long_, 25, start_frame=168)["verdict"], "OK")         # (1667 - 168) / 59.94 = 25.008 s remain
        self.assertEqual(_gate(long_, 25, start_frame=169)["verdict"], "CLIP_TOO_SHORT")   # 24.99 s remain
        # the HFR floor is 10 s of SOURCE: 599 frames = 9.99 s, 600 frames = 10.01 s
        self.assertEqual(_gate(self.clip("hfr599", 599, **hfr), 10)["verdict"], "CLIP_TOO_SHORT")
        self.assertEqual(_gate(self.clip("hfr600", 600, **hfr), 10)["verdict"], "OK")

    def test_the_length_gate_takes_no_conform_input(self) -> None:
        """Source seconds do not depend on the playback rate, so conform never reaches the pre-launch gate: Test-GuiSmokeClipLength has no
        -ConformEnvOverride, there is no playback-rate mirror, and the runner passes none (adversary A3's MLVAPP_PLAYBACK_CONFORM parse went with it)."""
        proc = _pwsh(f". {_q(GATE)}; (Get-Command Test-GuiSmokeClipLength).Parameters.ContainsKey('ConformEnvOverride'); "
                     "[bool](Get-Command Get-GuiSmokePlaybackFps -ErrorAction SilentlyContinue); "
                     "[bool](Get-Command Get-GuiSmokeConformEnvOverride -ErrorAction SilentlyContinue)")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(proc.stdout.split(), ["False", "False", "False"])
        runner = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertNotIn("ConformEnvOverride", runner)

    def test_a_presented_frames_target_on_a_high_frame_rate_clip_counts_source_frames_at_its_native_fps(self) -> None:
        clip = self.clip("hfr1667", 1667, fps_nom=59940, fps_denom=1000)
        def gate(frames: int) -> dict:
            proc = _pwsh(f". {_q(GATE)}; Test-GuiSmokeClipLength -Path {_q(clip)} -WindowSeconds 25 -TargetPresentedFrames {frames} | ConvertTo-Json -Compress")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)
        self.assertEqual(gate(599)["verdict"], "PLAY_WINDOW_TOO_SHORT")   # 599 / 59.94 = 9.99 s of source
        self.assertEqual(gate(600)["verdict"], "OK")                      # the HFR floor: ceil(10 x 59.94) = 600

    def test_a_presented_frames_target_is_a_play_window_and_must_reach_the_floor(self) -> None:
        def gate(frames: int) -> dict:
            proc = _pwsh(
                f". {_q(GATE)}; Test-GuiSmokeClipLength -Path {_q(self.clip('thirty', FRAMES_30S_AT_23976))} "
                f"-WindowSeconds 25 -TargetPresentedFrames {frames} | ConvertTo-Json -Compress")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)
        refused = gate(24)   # the old capture-reference-frame default: a ~1 s play
        self.assertEqual(refused["verdict"], "PLAY_WINDOW_TOO_SHORT", refused)
        self.assertIn("presented_frames=24", refused["message"])
        self.assertEqual(gate(479)["verdict"], "PLAY_WINDOW_TOO_SHORT")
        self.assertEqual(gate(480)["verdict"], "OK")       # 480 / 23.976 = 20.02 s
        self.assertEqual(gate(0)["verdict"], "OK")         # no early stop

    def test_the_exit_code_and_refusal_reason_maps(self) -> None:
        proc = _pwsh(
            f". {_q(GATE)}; "
            "@('CLIP_TOO_SHORT','PLAY_WINDOW_TOO_SHORT','CLIP_LENGTH_UNKNOWN' | ForEach-Object { Get-GuiSmokeGateExitCode -Verdict $_ }) -join ','; "
            "(Get-GuiSmokeRefusalReason -ExitCode 41 -Message 'PLAY_WINDOW_TOO_SHORT (window=10 required=20)'), "
            "(Get-GuiSmokeRefusalReason -ExitCode 14 -Message '[GUI-SMOKE] ERROR: REPLAY_REFUSED (site=x)'), "
            "(Get-GuiSmokeRefusalReason -ExitCode 43 -Message ''), (Get-GuiSmokeRefusalReason -ExitCode 0 -Message 'CLIP_TOO_SHORT') -join ','")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = proc.stdout.split()
        self.assertEqual(lines[0], "41,41,42")
        self.assertEqual(lines[1], "PLAY_WINDOW_TOO_SHORT,REPLAY_REFUSED,EXIT_43,NONE")

    def test_exit_43_types_a_play_that_overran_its_window(self) -> None:
        proc = _pwsh(f". {_q(GATE)}; Get-GuiSmokeRefusalReason -ExitCode 43 -Message 'PLAY_OVERRAN_WINDOW: x'")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(proc.stdout.strip(), "PLAY_OVERRAN_WINDOW")

    def test_an_autoplay_variable_inherited_from_the_parent_environment_is_refused(self) -> None:
        def check(extra_env: dict, call: str = "Test-GuiSmokeParentEnvironment") -> dict:
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith("MLVAPP_AUTOPLAY_")}
            env.update(extra_env)
            proc = _run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
                 f". {_q(GATE)}; {call} | ConvertTo-Json -Compress"],
                timeout=120, env=env)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)
        self.assertEqual(check({})["verdict"], "OK")
        refused = check({"MLVAPP_AUTOPLAY_SECONDS": "30"})
        self.assertEqual(refused["verdict"], "PASS_THROUGH_REFUSED")
        self.assertEqual(refused["message"], "PASS_THROUGH_REFUSED (env=MLVAPP_AUTOPLAY_SECONDS reason=inherited_autoplay_hook_has_no_length_gate)")
        self.assertEqual(check({"mlvapp_autoplay_loop": "1"})["verdict"], "PASS_THROUGH_REFUSED")
        # an explicit hashtable (capture-reference-frame's -ExtraEnv) is checked without touching the process env
        self.assertEqual(check({}, "Test-GuiSmokeParentEnvironment -Environment @{ MLVAPP_AUTOPLAY_LOOP = '1' }")["verdict"],
                         "PASS_THROUGH_REFUSED")
        self.assertEqual(check({}, "Test-GuiSmokeParentEnvironment -Environment @{ MLVAPP_SOMETHING_ELSE = '1' }")["verdict"], "OK")

    def test_enforce_2_r2_sol_b3_the_cut_range_repair_knob_is_refused_in_every_environment_surface(self) -> None:
        # The engine can switch the collapsed-range repair off (MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR); the app's gate
        # follows the knob, and the tools additionally refuse it so no evidence run depends on that agreement.
        def run(call: str, env_extra: dict | None = None) -> dict:
            env = {k: v for k, v in os.environ.items()
                   if not k.upper().startswith(("MLVAPP_AUTOPLAY_", "MLVAPP_F3_"))}
            env.update(env_extra or {})
            proc = _run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
                 f". {_q(GATE)}; {call} | ConvertTo-Json -Compress"],
                timeout=120, env=env)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)
        for entry in ("MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR=1", "mlvapp_f3_disable_cut_range_repair=0",
                      "A=1,MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR=true"):
            with self.subTest(entry):
                refused = run(f"Test-GuiSmokeEnvironmentEntries -Entries @({_q(entry)})")
                self.assertEqual(refused["verdict"], "PASS_THROUGH_REFUSED")
                self.assertEqual(refused["message"], "PASS_THROUGH_REFUSED (env=MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR "
                                                     "reason=changes_the_effective_play_range)")
        self.assertEqual(run("Test-GuiSmokeEnvironmentEntries -Entries @('MLVAPP_PLAYBACK_SCALE_FACTOR=4')")["verdict"], "OK")
        inherited = run("Test-GuiSmokeParentEnvironment", {"MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR": "1"})
        self.assertEqual(inherited["verdict"], "PASS_THROUGH_REFUSED")
        self.assertIn("inherited_variable_changes_the_effective_play_range", inherited["message"])
        self.assertEqual(run("Test-GuiSmokeParentEnvironment")["verdict"], "OK")


@requires_pwsh
@requires_windows
class RunnerChokePointTests(_TmpCase):
    """2. The runner: the choke point every venue playback leg goes through. -DryRun stops after the
    gate and the argument list, so no app is launched and no footage is needed."""

    def setUp(self) -> None:
        super().setUp()
        # The runner only resolves -ExePath and stamps it on a dry run; any existing file stands in.
        self.exe = self.tmp / "MLVApp.exe"
        self.exe.write_bytes(b"MZ stand-in, never launched")

    def run_runner(self, clip: Path, *extra: str) -> subprocess.CompletedProcess:
        out = self.tmp / "out.json"
        return _run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(RUNNER),
             "-RepoRoot", str(ROOT), "-ExePath", str(self.exe), "-Input", str(clip), "-Output", str(out),
             "-DryRun", *extra],
            timeout=180,
        )

    def dry_run_arguments(self, proc: subprocess.CompletedProcess) -> list[str]:
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)["arguments"]

    def test_the_default_argument_list_never_contains_loop(self) -> None:
        proc = self.run_runner(self.clip("thirty", FRAMES_30S_AT_23976))
        self.assertNotIn("--loop", self.dry_run_arguments(proc))
        self.assertEqual(json.loads(proc.stdout)["clipLengthGate"], "OK")

    def test_the_legacy_noloop_switch_still_binds_and_stays_loop_free(self) -> None:
        proc = self.run_runner(self.clip("thirty", FRAMES_30S_AT_23976), "-NoLoop")
        self.assertNotIn("--loop", self.dry_run_arguments(proc))

    def test_a_short_clip_is_refused_before_anything_launches(self) -> None:
        proc = self.run_runner(self.clip("sixteen", FRAMES_SHORT_FIXTURE))
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT (clip=0.667 window=24)", proc.stderr)

    def test_an_empty_clip_is_refused_length_unknown(self) -> None:
        proc = self.run_runner(self.clip("zero", 0))
        self.assertEqual(proc.returncode, EXIT_UNKNOWN, proc.stdout + proc.stderr)
        self.assertIn("CLIP_LENGTH_UNKNOWN (reason=zero_frames)", proc.stderr)

    def test_the_tracked_large_fixture_is_refused_against_seconds_40(self) -> None:
        self.assertTrue(TRACKED_LARGE_FIXTURE.is_file())
        proc = self.run_runner(TRACKED_LARGE_FIXTURE, "-Seconds", "40")
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT (clip=0.667 window=40)", proc.stderr)

    # GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1 r4 (Grok G1, adversary pass 4 A1): the gate's counted parts and the runner's
    # immutable binding must be the same set. The binding lists parts by an exact-case base name; the gate (like the app's
    # fopen) resolves the probed name through the file system, so on NTFS a continuation whose base differs in case is counted
    # by the gate and absent from the binding. That run is refused, typed, before anything is staged or launched.
    @staticmethod
    def _continuation_extension() -> str:
        return MLV_EXTENSION[:-2] + "00"

    def _case_insensitive_volume(self) -> bool:
        probe = self.tmp / "case-probe-lower"
        probe.write_bytes(b"")
        try:
            return (self.tmp / "CASE-PROBE-LOWER").exists()
        finally:
            probe.unlink()

    def test_r4_g1_a_continuation_whose_base_differs_in_case_is_refused_by_the_runner_not_bound_partially(self) -> None:
        first = write_synthetic_mlv(self.tmp / ("g8" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=0x5A5A0001)
        write_synthetic_mlv(self.tmp / ("G8" + self._continuation_extension()), 400, file_num=1, file_count=2, guid=0x5A5A0001)
        proc = self.run_runner(first)
        self.assertEqual(proc.returncode, EXIT_UNKNOWN, proc.stdout + proc.stderr)
        if self._case_insensitive_volume():
            # The gate counts both parts (800 frames, 33 s) and the binding holds one: the typed parity refusal.
            self.assertIn("CLIP_LENGTH_UNKNOWN (reason=binding_parts_mismatch", proc.stderr)
        else:
            # A case-sensitive volume: the app cannot open it either, so the gate itself refuses it as an incomplete set.
            self.assertIn("CLIP_LENGTH_UNKNOWN (reason=spanned_set_incomplete)", proc.stderr)
        self.assertNotIn(str(self.tmp), proc.stderr)

    def test_r4_g1_a_set_the_gate_and_the_binding_agree_on_proceeds(self) -> None:
        first = write_synthetic_mlv(self.tmp / ("agree" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=0x5A5A0001)
        write_synthetic_mlv(self.tmp / ("agree" + self._continuation_extension()), 400, file_num=1, file_count=2, guid=0x5A5A0001)
        proc = self.run_runner(first)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(json.loads(proc.stdout)["clipLengthGate"], "OK")

    def test_r4_g1_the_gate_returns_the_parts_it_counted_in_probe_order(self) -> None:
        first = write_synthetic_mlv(self.tmp / ("order" + MLV_EXTENSION), 400, file_num=0, file_count=2, guid=0x5A5A0001)
        second = write_synthetic_mlv(self.tmp / ("order" + self._continuation_extension()), 400, file_num=1, file_count=2,
                                     guid=0x5A5A0001)
        proc = _pwsh(f". {_q(GATE)}; (Get-GuiSmokeClipLength -Path {_q(first)}).parts | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual([p.lower() for p in json.loads(proc.stdout)], [str(first).lower(), str(second).lower()])

    def test_a_thirty_second_clip_is_refused_for_a_longer_window(self) -> None:
        proc = self.run_runner(self.clip("thirty", FRAMES_30S_AT_23976), "-Seconds", "45")
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)

    def test_enforce_2_a_play_window_under_20_seconds_is_refused_by_the_runner(self) -> None:
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        proc = self.run_runner(thirty, "-Seconds", "10")
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)
        self.assertIn("PLAY_WINDOW_TOO_SHORT (window=10 required=20)", proc.stderr)
        proc = self.run_runner(thirty, "-Seconds", "20")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_enforce_2_a_short_presented_frames_stop_is_refused_by_the_runner(self) -> None:
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        proc = self.run_runner(thirty, "-TargetPresentedFrames", "24")
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)
        self.assertIn("PLAY_WINDOW_TOO_SHORT (presented_frames=24", proc.stderr)

    def test_enforce_2_an_inherited_autoplay_variable_is_refused_by_the_runner(self) -> None:
        env = dict(os.environ, MLVAPP_AUTOPLAY_SECONDS="30")
        proc = _run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(RUNNER),
             "-RepoRoot", str(ROOT), "-ExePath", str(self.exe), "-Input", str(self.clip("thirty", FRAMES_30S_AT_23976)),
             "-Output", str(self.tmp / "out.json"), "-DryRun"],
            timeout=180, env=env)
        self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
        self.assertIn("inherited_autoplay_hook_has_no_length_gate", proc.stderr)

    # ---- round 2 (sol B1/B2): the -AllowLoop parameter is GONE, and nothing else can loop ------------
    # (r1 had -AllowLoop-only-with-LaunchOnlyProbe tests here; the owner/hub ruling of round 2 retires
    # the parameter outright -- no evidence run can ever loop -- so they became the tests below.)

    def run_runner_ps(self, clip: Path, tail_ps: str = "") -> subprocess.CompletedProcess:
        """Runs the runner through -Command so -AdditionalArgs / -ExtraEnvironment take real arrays."""
        out = self.tmp / "out.json"
        script = (
            f"& {_q(RUNNER)} -RepoRoot {_q(ROOT)} -ExePath {_q(self.exe)} -Input {_q(clip)} "
            f"-Output {_q(out)} -DryRun {tail_ps}; exit $LASTEXITCODE")
        return _run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script],
            timeout=180)

    def test_the_allowloop_parameter_no_longer_exists(self) -> None:
        clip = self.clip("thirty", FRAMES_30S_AT_23976)
        for extra in (("-AllowLoop",), ("-AllowLoop", "-LaunchOnlyProbe", "-AllowZeroPresentedFrames")):
            with self.subTest(extra):
                proc = self.run_runner(clip, *extra)
                self.assertNotEqual(proc.returncode, 0, proc.stdout)
                self.assertIn("AllowLoop", proc.stdout + proc.stderr)
        self.assertNotIn("AllowLoop", "\n".join(_code_lines(RUNNER)))

    def test_sol_b1_additionalargs_loop_is_refused_before_launch(self) -> None:
        # Sol's exact repro: a 720-frame 24-fps clip, -Seconds 30, -AdditionalArgs @('--loop').
        proc = self.run_runner_ps(
            self.clip("thirty", FRAMES_30S_AT_23976), "-Seconds 30 -DisableLookAssist -AdditionalArgs @('--loop')")
        self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
        self.assertIn("PASS_THROUGH_REFUSED (option=loop", proc.stderr)
        self.assertNotIn("--loop", proc.stdout)

    def test_every_spelling_of_loop_and_every_window_control_is_refused(self) -> None:
        clip = self.clip("thirty", FRAMES_30S_AT_23976)
        spellings = ["--loop", "-loop", "--LOOP", "/loop", "--loop=1", "--seconds 3 --loop", "--seconds", "--start-frame",
                     "--presented-frames", "--input", "-i", "--gui-smoke-playback", "--exercise-clip-lifecycle-stress",
                     "--stress-switch-input", "--launch-only", "--exercise-play-action", "--profile-playback"]
        for spelling in spellings:
            with self.subTest(spelling):
                proc = self.run_runner_ps(clip, f"-AdditionalArgs @({_q(spelling)})")
                self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
                self.assertIn("PASS_THROUGH_REFUSED", proc.stderr)

    def test_an_unclassified_option_is_refused_fail_closed(self) -> None:
        proc = self.run_runner_ps(self.clip("thirty", FRAMES_30S_AT_23976), "-AdditionalArgs @('--some-new-flag')")
        self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
        self.assertIn("reason=unclassified", proc.stderr)

    def test_harmless_additionalargs_still_ride_through(self) -> None:
        proc = self.run_runner_ps(
            self.clip("thirty", FRAMES_30S_AT_23976), "-AdditionalArgs @('--no-zebras','--scope','none')")
        arguments = self.dry_run_arguments(proc)
        self.assertIn("--no-zebras", arguments)
        self.assertNotIn("--loop", arguments)

    def test_the_autoplay_environment_hook_is_refused(self) -> None:
        clip = self.clip("thirty", FRAMES_30S_AT_23976)
        for entry in ("MLVAPP_AUTOPLAY_LOOP=1", "mlvapp_autoplay_seconds=5", "A=1,MLVAPP_AUTOPLAY_EXIT=1"):
            with self.subTest(entry):
                proc = self.run_runner_ps(clip, f"-ExtraEnvironment @({_q(entry)})")
                self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
                self.assertIn("PASS_THROUGH_REFUSED (env=MLVAPP_AUTOPLAY_", proc.stderr)

    def test_the_lifecycle_stress_switch_clip_is_length_gated_too(self) -> None:
        # The stress leg switches to ANOTHER clip mid-play; a short one is a short-clip playback.
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        short = self.clip("sixteen", FRAMES_SHORT_FIXTURE)
        refused = self.run_runner_ps(thirty, f"-ExerciseClipLifecycleStress -StressSwitchInput {_q(short)}")
        self.assertEqual(refused.returncode, EXIT_TOO_SHORT, refused.stdout + refused.stderr)
        accepted = self.run_runner_ps(thirty, f"-ExerciseClipLifecycleStress -StressSwitchInput {_q(thirty)}")
        self.assertEqual(accepted.returncode, 0, accepted.stdout + accepted.stderr)

    def test_enforce_2_r2_sol_b2_the_lifecycle_stress_switch_may_not_stop_play_before_the_floor(self) -> None:
        thirty = self.clip("thirty", FRAMES_30S_AT_23976)
        for at_ms in (0, 1000, 19999):
            with self.subTest(at_ms):
                refused = self.run_runner_ps(
                    thirty, f"-ExerciseClipLifecycleStress -StressSwitchInput {_q(thirty)} -StressSwitchAtMs {at_ms}")
                self.assertEqual(refused.returncode, EXIT_TOO_SHORT, refused.stdout + refused.stderr)
                self.assertIn("PLAY_WINDOW_TOO_SHORT (stress-switch-at-ms=", refused.stderr)
        for at_ms in (20000, 24000):
            with self.subTest(at_ms):
                accepted = self.run_runner_ps(
                    thirty, f"-Seconds 25 -ExerciseClipLifecycleStress -StressSwitchInput {_q(thirty)} -StressSwitchAtMs {at_ms}")
                self.assertEqual(accepted.returncode, 0, accepted.stdout + accepted.stderr)
        # the DEFAULT is the floor, so a bare -ExerciseClipLifecycleStress is admitted and passes 20000 on
        proc = self.run_runner(thirty, "-ExerciseClipLifecycleStress", "-StressSwitchInput", str(thirty))
        arguments = self.dry_run_arguments(proc)
        self.assertEqual(arguments[arguments.index("--stress-switch-at-ms") + 1], "20000")

    # ---- round 2 (sol B2): a launch-only probe must not play ---------------------------------------

    def test_a_launch_only_probe_launches_without_any_playback_option(self) -> None:
        proc = self.run_runner(
            self.clip("sixteen", FRAMES_SHORT_FIXTURE), "-LaunchOnlyProbe", "-AllowZeroPresentedFrames")
        arguments = self.dry_run_arguments(proc)
        self.assertIn("--launch-only", arguments)
        self.assertNotIn("--loop", arguments)
        self.assertEqual(json.loads(proc.stdout)["clipLengthGate"], "SKIPPED_LAUNCH_ONLY_PROBE")

    def test_a_playback_run_never_carries_the_launch_only_flag(self) -> None:
        proc = self.run_runner(self.clip("thirty", FRAMES_30S_AT_23976))
        self.assertNotIn("--launch-only", self.dry_run_arguments(proc))


def _literal_template(text: str, anchor: str) -> str:
    """The concatenated string literals of the app's real log format that starts with `anchor`."""
    start = text.index(anchor)
    literal_start = text.rindex('"', 0, start)
    end = text.index(".arg(", start)
    return "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', text[literal_start:end]))


# ENFORCE-4 r2 (sol BLOCKER): every receipt carries the launcher's per-run nonce. Tests that judge a summary line stand in
# for the launcher: the line they build carries RUN_NONCE (unless a case overrides run_nonce) and the verdict they run is
# handed the same RUN_NONCE as the nonce THIS run generated.
RUN_NONCE = "n0123456789abcdef0123456789abcdef"


def _summary_line(**values: object) -> str:
    """The app's REAL playback_smoke.summary format (read from MainWindow.cpp, not retyped here) with
    every placeholder filled: `values` by key name, everything else 0 (run_nonce: RUN_NONCE)."""
    template = _literal_template(MAIN_WINDOW.read_text(encoding="utf-8"), "playback_smoke.summary session=%1")
    keys = dict(re.findall(r"(\w+)=%(\d+)", template))
    by_index = {int(index): str(values.get(key, RUN_NONCE if key == "run_nonce" else 0)) for key, index in keys.items()}
    return re.sub(r"%(\d+)", lambda m: by_index.get(int(m.group(1)), "0"), template)


def _verdict_statement(line: str, window: float, launch_only: bool = False, clip_frames: int = 0, nonce: str = RUN_NONCE,
                       require_window_stop: bool = False) -> str:
    """The PowerShell that judges ONE summary line with the shared parser + Get-GuiSmokeLoopVerdict (the code the runner
    calls). -RequireWindowStop is passed only when the keyword is True, so every other row calls the base signature."""
    window_stop = " -RequireWindowStop $true" if require_window_stop else ""
    return (f"$s = Convert-PlaybackLogLineToObject {_q(line)}; "
            f"Get-GuiSmokeLoopVerdict -Summary $s -WindowSeconds {window} -ExpectedRunNonce {_q(nonce)} "
            f"-LaunchOnlyProbe ${'true' if launch_only else 'false'} -ClipFrames {clip_frames}{window_stop} "
            "| ConvertTo-Json -Compress -Depth 4")


def _loop_verdict(line: str, window: float, launch_only: bool = False, gate: Path = GATE, clip_frames: int = 0,
                  nonce: str = RUN_NONCE, require_window_stop: bool = False, timeout: int = 120) -> dict:
    """One summary line in its own pwsh process."""
    # r6 (sol r1 B3): the runner runs under $ErrorActionPreference = 'Stop' (run-release-gui-smoke.ps1:149), where a cast that
    # throws loses the verdict (no typed failure, no exit 43). Without it the exception is swallowed and the row looks fine.
    proc = _pwsh(f"$ErrorActionPreference = 'Stop'; . {_q(gate)}; "
                 + _verdict_statement(line, window, launch_only, clip_frames, nonce, require_window_stop), timeout=_row_limit(timeout))
    verdict = _decoded(proc, _json_once)
    # sol r3 B3: the fields every caller reads are checked here, so a row without them fails as that row.
    if not (isinstance(verdict, dict) and isinstance(verdict.get("invalid"), bool)
            and isinstance(verdict.get("failures"), list) and all(isinstance(f, str) for f in verdict["failures"])):
        raise AssertionError(_row_report(proc, "the row gave no verdict object (invalid: true/false, failures: a list of text)"))
    # The gate writes invalid = ($failures.Count -gt 0). Only a mutant gate may break that: its own row judges what it wrote.
    if gate == GATE and verdict["invalid"] != bool(verdict["failures"]):
        raise AssertionError(_row_report(proc, "the verdict's invalid is not what its failures say"))
    return verdict


# CI-UBUNTU-PLAY-GATE-CLASS-COST-1: what a table of rows costs is the pwsh starts, one after another. Every row still has a
# process of its own (nothing a row leaves in $script:, the environment or .NET statics can reach another row: adversary A1
# on b1ef6313 and on 66605579), its own time limit and its own exit code; the processes only run at the same time.
_ROW_WORKERS = min(8, os.cpu_count() or 1)
_ROW_LIMIT_S = 120   # the longest a row's process may run; a caller may ask for less, never for more or for none


def _row_limit(seconds):
    if isinstance(seconds, bool) or not isinstance(seconds, (int, float)) or not 0 < seconds <= _ROW_LIMIT_S:
        raise ValueError(f"a row limit is a number of seconds in (0, {_ROW_LIMIT_S}], not {seconds!r}")
    return seconds


def _settled(call) -> tuple:
    """(value, None), or (None, the exception): a row that fails is kept in its place, so it cannot hide the rows after it."""
    try:
        return call(), None
    except Exception as error:
        return None, error


def _row_value(settled: tuple):
    """The value of one settled row; raises that row's own failure. Call it inside the row's subTest."""
    value, error = settled
    if error is not None:
        raise error
    return value


def _row_values(rows: list[tuple], names: list[str] | None = None) -> list:
    """Every settled row's value. One failed row raises its own failure; several raise one that names each of them.
    With `names`, any failure, a single one too, is raised under its row's name."""
    if names is not None:
        names = list(names)
        if len(names) != len(rows):   # a short list would lose a failed row's diagnostic to an IndexError
            raise ValueError(f"{len(names)} names for {len(rows)} rows")
    failed = [(index, error) for index, (_value, error) in enumerate(rows) if error is not None]
    if len(failed) > 1 or (failed and names):
        raise AssertionError("\n".join(
            f"{names[index] if names else f'row {index}'}: " + "; ".join([repr(error), *getattr(error, "__notes__", [])])
            for index, error in failed))
    return [_row_value(row) for row in rows]


@contextlib.contextmanager
def _marked_by_ctrl_c(stopped: list):
    """Marks `stopped` inside the Ctrl+C handler itself, before anything unwinds, when that handler raises. The mark is a
    list: the handler can run inside itself, so it takes no lock, and threading.Event.set() takes one."""
    before = signal.getsignal(signal.SIGINT)
    if threading.current_thread() is not threading.main_thread() or not callable(before):
        yield
        return
    armed, late = [True], []

    def mark(number, frame) -> None:
        if not armed:   # the batch is ending: a raise from here would cut the restore and leave this handler installed
            late.append(number)
            return
        try:
            before(number, frame)
        except BaseException:
            stopped.append(True)
            raise

    try:   # from the install on: one that lands right after it still restores
        signal.signal(signal.SIGINT, mark)
        yield
    finally:
        armed.clear()
        signal.signal(signal.SIGINT, before)
        if late:
            signal.raise_signal(signal.SIGINT)


def _each_row(calls: list) -> list[tuple]:
    # Accepted limit: an interrupt reaches only this thread, and nothing here stops a row that another thread runs. So an
    # interrupted batch can leave a row's child running until the row's own limit, where its thread cleans it up. Once
    # this thread is handling the interrupt no queued row is started: a worker may take the next one at any moment, so
    # the mark it reads is set before anything is cancelled.
    # Not pool.map: on its way out it cancels futures before this thread can set the mark.
    stopped = []
    with _marked_by_ctrl_c(stopped), ThreadPoolExecutor(max_workers=_ROW_WORKERS) as pool:
        try:
            rows = [pool.submit(lambda call=call: None if stopped else _settled(call)) for call in calls]
            return [row.result() for row in rows]
        except BaseException:
            stopped.append(True)
            pool.shutdown(wait=False, cancel_futures=True)
            raise


def _pwsh_each(scripts: list[str], *, timeout: int = _ROW_LIMIT_S) -> list[tuple]:
    """_pwsh for every script, several processes at a time, settled rows in the scripts' order."""
    _row_limit(timeout)
    return _each_row([lambda script=script: _pwsh(script, timeout=timeout) for script in scripts])


def _loop_rows(requests: list[dict], gate: Path = GATE, *, row_timeout: int = _ROW_LIMIT_S) -> list[tuple]:
    """_loop_verdict for many lines: `requests` are _verdict_statement keyword sets, settled rows in their order."""
    _row_limit(row_timeout)
    return _each_row([lambda request=request: _loop_verdict(**request, gate=gate, timeout=row_timeout)
                      for request in requests])


def _loop_verdicts(requests: list[dict], gate: Path = GATE, *, row_timeout: int = _ROW_LIMIT_S,
                   names: list[str] | None = None) -> list[dict]:
    """The verdicts of _loop_rows. A row whose process fails or runs out of time raises, as _loop_verdict does."""
    return _row_values(_loop_rows(requests, gate, row_timeout=row_timeout), names)


# (summary fields, window, launch_only, expected invalid) -- the behaviour table the mutation test reuses.
LOOP_VERDICT_CASES = [
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500), 24, False, False),
    (dict(wrapped=1, wrap_count=1, total_frames=720, clip_seconds=30.03, presented_frames=500), 24, False, True),
    # sol B4: the engine's own wrap count outranks the presented-frame heuristic (wrapped stayed 0).
    (dict(wrapped=0, wrap_count=2, total_frames=720, clip_seconds=30.03, presented_frames=500), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=16, clip_seconds=0.667, presented_frames=500), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=480, clip_seconds=19.98, presented_frames=500), 10, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=600, clip_seconds=25.025, presented_frames=500), 40, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=0), 24, True, False),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=5), 24, True, True),
    (dict(wrapped=1, wrap_count=1, total_frames=16, clip_seconds=0.667, presented_frames=0), 24, True, True),
    # an older binary (the app's own wrap fields silent: 0) is still caught from the clip's header frame count
    (dict(total_frames=0, clip_seconds=0, presented_frames=900, first_presented_frame=0, last_presented_frame=719), 24, False, True, 720),
    (dict(total_frames=0, clip_seconds=0, presented_frames=500, first_presented_frame=300, last_presented_frame=100), 24, False, True, 720),
    (dict(total_frames=0, clip_seconds=0, presented_frames=500, first_presented_frame=0, last_presented_frame=499), 24, False, False, 720),
]


# PLAYBACK-CLIP-LENGTH-ENFORCE-3: a run that consumed its source frames at the clip's native pace. Every row that
# is not ABOUT the source-frame oracle carries it, so each row isolates one cause.
GOOD_SOURCE = dict(source_advanced=480, required_source_frames=480, native_fps=23.976, pace_fps=23.976, fps_override=0)

SOURCE_FRAME_CASES = [
    # sol r2's repro as the app would have reported it: fpsOverride=12 on a 24 fps clip, a 20 s wall-clock stop.
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=240,
          source_advanced=241, required_source_frames=480, native_fps=24.0, pace_fps=12.0, fps_override=1), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500,
          source_advanced=479, required_source_frames=480), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500,
          source_advanced=480, required_source_frames=480), 24, False, False),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500,
          source_advanced=900, required_source_frames=0), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500, fps_override=1), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500,
          native_fps=24.0, pace_fps=12.0), 24, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500,
          native_fps=24.0, pace_fps=24.05), 24, False, False),
    # wrapped stays invalid even with every source frame counted
    (dict(wrapped=1, wrap_count=1, total_frames=720, clip_seconds=30.03, presented_frames=500,
          source_advanced=480, required_source_frames=480), 24, False, True),
    # a launch-only probe never plays: no source frames is exactly right
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=0,
          source_advanced=0, required_source_frames=0), 24, True, False),
]
# PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): an HFR clip (>= 50 fps native) needs 10 s, ceil(10 x native fps)
# source frames; every other clip keeps 20 s. Both oracle carriers and the loop verdict execute these rows.
HFR_SOURCE_FRAME_CASES = [
    # 59.94 fps, a 12 s clip, 10 s window: 600 source frames consumed at native pace -- VALID
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=12.012, presented_frames=600,
          source_advanced=600, required_source_frames=600, native_fps=59.94, pace_fps=59.94), 10, False, False),
    # 59.94 fps admitted for 9.9 s (594 frames): under ceil(10 x 59.94) = 600 -- INVALID
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=12.012, presented_frames=594,
          source_advanced=594, required_source_frames=594, native_fps=59.94, pace_fps=59.94), 10, False, True),
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=12.012, presented_frames=599,
          source_advanced=599, required_source_frames=599, native_fps=59.94, pace_fps=59.94), 10, False, True),
    # 23.976 fps, 10 s of footage (240 frames): a non-HFR clip keeps the 20 s floor -- INVALID
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=240,
          source_advanced=240, required_source_frames=240, native_fps=23.976, pace_fps=23.976), 10, False, True),
    # 23.976 fps, 20 s -- VALID (the unchanged rule)
    (dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=480,
          source_advanced=480, required_source_frames=480, native_fps=23.976, pace_fps=23.976), 20, False, False),
    # 50 fps, a 12 s clip, 10 s: 500 source frames -- VALID
    (dict(wrapped=0, wrap_count=0, total_frames=600, clip_seconds=12.0, presented_frames=500,
          source_advanced=500, required_source_frames=500, native_fps=50.0, pace_fps=50.0), 10, False, False),
    # an HFR clip LOOPED to reach 10 s (a 5 s clip wrapped twice) -- INVALID_LOOPED, whatever the count says
    (dict(wrapped=1, wrap_count=2, total_frames=300, clip_seconds=5.005, presented_frames=600,
          source_advanced=600, required_source_frames=600, native_fps=59.94, pace_fps=59.94), 10, False, True),
]
SOURCE_FRAME_CASES.extend(HFR_SOURCE_FRAME_CASES)
LOOP_VERDICT_CASES.extend(SOURCE_FRAME_CASES)


def _case(row):
    fields, window, launch_only, expected, *rest = row
    return {**GOOD_SOURCE, **fields}, window, launch_only, expected, (rest[0] if rest else 0)


# GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: a measured Play that ran PAST its window. Bachelor M16-1457 fullscreen legs 8bcdb433
# (F1) and c7948b18 (F3) played the whole two-part clip once (source_advanced 2859 of required 1499, wrap_count 0, reason play-stop):
# no loop, but no measurement of the 25 s window either. NOT part of LOOP_VERDICT_CASES / SOURCE_FRAME_CASES (the parity test
# iterates those, and the overrun oracle is the loop verdict's alone, behind -RequireWindowStop).
_OVERRUN_BASE = dict(wrapped=0, wrap_count=0, total_frames=2859, clip_seconds=47.698, first_presented_frame=0,
                     required_source_frames=1499, native_fps=59.94, pace_fps=59.94, fps_override=0)
_OVERRUN_F1 = dict(_OVERRUN_BASE, presented_frames=1858, last_presented_frame=2856, source_advanced=2859,
                   elapsed_ms=47904, reason="play-stop")
_OVERRUN_VALID = dict(_OVERRUN_BASE, reason="visual-capture")
_OVERRUN_2397 = dict(_OVERRUN_BASE, total_frames=1200, clip_seconds=50.05, required_source_frames=600, native_fps=23.976,
                     pace_fps=23.976, presented_frames=600, last_presented_frame=640, reason="visual-capture")

# (name, summary fields, window, launch_only, require_window_stop, clip_frames, expect invalid, expect PLAY_OVERRAN_WINDOW,
#  expect INVALID_LOOPED)
_HUGE_WINDOW = 400000000000000000     # seconds; x 24 fps = 9.6e18 frames, past every exact count the exactness rows below use
_HUGE_CLIP = 1000000000000000000      # clip_seconds that keeps `clip under max(floor, window)` quiet for that window
OVERRUN_CASES = [
    ("O1 F1 8bcdb433, true count", _OVERRUN_F1, 25, False, True, 2859, True, True, False),
    ("O2 F1 with the recorded 1671 count", _OVERRUN_F1, 25, False, True, 1671, True, True, False),
    ("O3 F3 c7948b18", dict(_OVERRUN_F1, presented_frames=1862, last_presented_frame=2857, elapsed_ms=47880),
     25, False, True, 2859, True, True, False),
    ("O4 count fix without the oracle", _OVERRUN_F1, 25, False, False, 2859, False, False, False),
    ("O5 1a667e8d", dict(_OVERRUN_VALID, presented_frames=1044, last_presented_frame=1496, source_advanced=1499,
                         elapsed_ms=27556), 25, False, True, 2859, False, False, False),
    ("O5 d2378536", dict(_OVERRUN_VALID, presented_frames=1226, last_presented_frame=1523, source_advanced=1525,
                         elapsed_ms=25618), 25, False, True, 2859, False, False, False),
    ("O5 62c557ff", dict(_OVERRUN_VALID, presented_frames=980, last_presented_frame=1509, source_advanced=1510,
                         elapsed_ms=25363), 25, False, True, 2859, False, False, False),
    ("O6 59.94 at the tolerance", dict(_OVERRUN_VALID, presented_frames=1000, last_presented_frame=1617, source_advanced=1619),
     25, False, True, 2859, False, False, False),
    ("O6 59.94 one over", dict(_OVERRUN_VALID, presented_frames=1000, last_presented_frame=1618, source_advanced=1620),
     25, False, True, 2859, True, True, False),
    ("O7 23.976 at the tolerance", dict(_OVERRUN_2397, source_advanced=648), 25, False, True, 1200, False, False, False),
    ("O7 23.976 one over", dict(_OVERRUN_2397, source_advanced=649), 25, False, True, 1200, True, True, False),
    ("O8 a real wrap", dict(_OVERRUN_F1, wrapped=1, wrap_count=1), 25, False, True, 2859, True, True, True),
    ("O9 launch-only probe", dict(_OVERRUN_BASE, presented_frames=0, last_presented_frame=0, source_advanced=0,
                                  required_source_frames=0), 25, True, True, 2859, False, False, False),
    # adversary e8eeaee1 A2: a counter far outside any real Play (9e15) is still an overrun, never a silent pass.
    ("O10 a counter of 9e15", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=9000000000000000),
     25, False, True, 1200, True, True, False),
    # adversary f408901c A2: past 2^53 a double cannot hold the difference (49 frames read as 48); the overrun is exact.
    # r10: the rows whose REQUIREMENT is a huge exact count carry a window and a clip length that count is consistent with
    # (_HUGE_WINDOW x 24 fps covers it), because the loop verdict now refuses a requirement past ceil(window x native fps).
    ("O11 an exact overrun past 2^53", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=9007199254741041,
                                             required_source_frames=9007199254740992, clip_seconds=_HUGE_CLIP), _HUGE_WINDOW, False, True, 1200, True, True, False),
    ("O11 the same at the tolerance", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=9007199254741040,
                                            required_source_frames=9007199254740992, clip_seconds=_HUGE_CLIP), _HUGE_WINDOW, False, True, 1200, False, False, False),
    # r5 (sol r1 B1): the same exactness for a counter printed in DECIMAL form. The parser used to read "...1041.0" as a double
    # (9007199254741040), so a 49-frame overrun read as 48 and passed.
    ("O12 a decimal-form overrun past 2^53", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254741041.0",
                                                   required_source_frames=9007199254740992, clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, True, True, False),
    ("O12 the decimal form at the tolerance", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254741040.0",
                                                    required_source_frames="9007199254740992.0", clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, False, False, False),
    # r5 (sol r1 B3): a counter outside the signed 64-bit range is a typed verdict, never an exception that loses it (exit 43).
    ("O13 a counter past signed 64", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=9223372036854775808),
     25, False, True, 1200, True, True, False),
    ("O14 a requirement past signed 64 is an unknown window",
     dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=9223372036854775810, required_source_frames=9223372036854775808,
          clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, True, False, False),
    ("O15 a wrap count past signed 64 is a wrap", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
                                                       wrap_count=9223372036854775808), 25, False, True, 1200, True, False, True),
    ("O16 an fps override past signed 64 is an override", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
                                                              fps_override=9223372036854775808), 25, False, True, 1200, True, False, False),
    ("O16 an fps override past signed 32 is an override", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
                                                              fps_override=3000000000), 25, False, True, 1200, True, False, False),
    # r7 class sweep (sol r1 B3): the other counters the loop verdict narrows are bounds-checked too -- a presented count past signed
    # 64 is an unreadable (looped-class) receipt, and a native fps past the cast range is an unknown floor, never a throw.
    ("O17 a presented count past signed 64", dict(_OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
                                                  presented_frames=9223372036854775808), 25, False, True, 1200, True, False, True),
    ("O18 a native fps past the cast range", dict(_OVERRUN_2397, native_fps="1e300", pace_fps=24, source_advanced=648),
     25, False, True, 1200, True, False, False),
    ("O19 an exact decimal counter inside the tolerance is still clean", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="648.0", required_source_frames="600.0", presented_frames=600),
     25, False, True, 1200, False, False, False),
    # r8 (adversary 3701447f A1): a double the parser made from exponent notation is read EXACTLY below 2^53 (a [decimal] cast
    # rounds it to 15 digits) and refused at 2^53 (the parser rounded it, so its digits are unknown).
    ("O20 reversed endpoints printed as doubles are a wrap", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
        first_presented_frame="9.007199254740991e15", last_presented_frame="9.007199254740990e15"),
     25, False, True, 1200, True, False, True),
    ("O21 a counter read as 2^53 is refused, not rounded into a pass", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254740993e0", required_source_frames=9007199254740944,
        clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, True, False, False),
    ("O22 an exact double below 2^53 keeps its 49-frame overrun", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254740991e0", required_source_frames=9007199254740942,
        clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, True, True, False),
    ("O22 the same at the tolerance", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254740990e0", required_source_frames=9007199254740942,
        clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, False, False, False),
    # r8 (adversary 3701447f A1): the same endpoints spelled as whole-number doubles (the exponent form of an integer literal), where
    # only the exact read of the double (not the text check) tells 9007199254740991 from 9007199254740990.
    ("O25 reversed endpoints spelled as whole doubles are a wrap", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced=648,
        first_presented_frame="9007199254740991e0", last_presented_frame="9007199254740990e0"),
     25, False, True, 1200, True, False, True),
    ("O25 a counter one frame short of the requirement is short, not rounded up", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="9007199254740989e0", required_source_frames=9007199254740990,
        clip_seconds=_HUGE_CLIP),
     _HUGE_WINDOW, False, True, 1200, True, False, False),
    # r8b (adversary 820377cc A1): the exponent counts -- a fraction written with a negative exponent is not an integer.
    ("O26 a fractional counter in negative-exponent form is refused", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="59999999999999999999999999999999e-29"),
     25, False, True, 1200, True, False, False),
    ("O26 a whole counter in negative-exponent form is still clean", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="64800e-2", required_source_frames="6e2"),
     25, False, True, 1200, False, False, False),
    # r8 (adversary accac79e A1): a counter whose text is not an integer is refused even when rounding would make it one.
    ("O23 a 29-digit fractional counter below the requirement is refused", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="599.99999999999999999999999999999"),
     25, False, True, 1200, True, False, False),
    ("O24 an integral counter in exponent form is still clean", dict(
        _OVERRUN_2397, native_fps=24, pace_fps=24, source_advanced="648e0", required_source_frames="6e2"),
     25, False, True, 1200, False, False, False),
]


def _overrun_requests(rows) -> list[dict]:
    return [dict(line=_summary_line(**fields), window=window, launch_only=launch_only, clip_frames=clip_frames,
                 require_window_stop=require)
            for _name, fields, window, launch_only, require, clip_frames, *_expected in rows]


def _overrun_judged(verdict: dict) -> tuple:
    """(outcome, failures) of one verdict."""
    failures = verdict.get("failures") or []
    if isinstance(failures, str):
        failures = [failures]
    return ((verdict["invalid"], any(f.startswith("PLAY_OVERRAN_WINDOW: ") for f in failures),
             any(f.startswith("INVALID_LOOPED") for f in failures)), failures)


def _overrun_outcomes(rows, gate: Path = GATE) -> list[tuple]:
    """(outcome, failures) per OVERRUN_CASES row, one pwsh process per row."""
    verdicts = _loop_verdicts(_overrun_requests(rows), gate, names=[row[0] for row in rows])
    return [_overrun_judged(verdict) for verdict in verdicts]


def _overrun_outcome(row, gate: Path = GATE) -> tuple:
    return _overrun_outcomes([row], gate)[0]


def _table_rows(gate: Path = GATE) -> list[tuple]:
    """(fields, window, launch_only, expected invalid, settled verdict) per LOOP_VERDICT_CASES row, one pwsh process each."""
    cases = [_case(row) for row in LOOP_VERDICT_CASES]
    settled = _loop_rows(
        [dict(line=_summary_line(**fields), window=window, launch_only=launch_only, clip_frames=clip_frames)
         for fields, window, launch_only, _expected, clip_frames in cases], gate)
    return [(fields, window, launch_only, expected, row)
            for (fields, window, launch_only, expected, _clip_frames), row in zip(cases, settled, strict=True)]


def _table_verdicts(gate: Path = GATE) -> list[tuple]:
    """_table_rows with each row's verdict; failed rows raise, each named."""
    rows = _table_rows(gate)
    verdicts = _row_values([row for *_case, row in rows], [f"behaviour row {index}" for index in range(len(rows))])
    return [(*case, verdict) for (*case, _row), verdict in zip(rows, verdicts, strict=True)]


# CI-UBUNTU-PLAY-GATE-CLASS-COST-1 r2: the rows of a table run at the same time, so a verdict must not depend on anything one
# row can hand another. This reads the gate's source (it never runs it): it finds the gate functions the row statement calls
# and every gate function those call, and refuses in them, and in the file's top-level statements and traps, anything that is
# not on the lists of harmless commands, types and methods below. File access, waits, named mutexes and events and process
# starts are on none of them; a new harmless name is added here by the change that needs it.
# A name must also resolve to one thing only (sol A1 on a45015fcc): every function is defined once, at the top level, under a
# Verb-Noun name; a variable called with & appears, in the whole file, only as `$x = { ... }` and as `& $x`; nothing binds a
# variable by a name in a string (out-variable parameters, splatting, data statements, default parameter values). Code
# outside the end block (clean, begin, process, param, using, #requires) is refused.
_SHARES_NOTHING_CHECK = r"""
param([string[]]$Gate, [string]$Statement)
$ErrorActionPreference = 'Stop'
$L = 'System.Management.Automation.Language'
$cmdlets = @('Where-Object')
$newObjects = @('System.Collections.Generic.List[string]')
$held = @([powershell]::Create().AddScript('(Get-Variable).Name').Invoke())   # what a session starts with
# The ones a verdict may read: plain values of this process. Others are objects whose members can read the machine at
# that moment ($PWD.Drive.Free reads the disk).
$plain = @('true', 'false', 'null', 'args', 'input', 'ErrorActionPreference', 'IsCoreCLR', 'IsLinux', 'IsMacOS',
    'IsWindows', 'PSCommandPath', 'PSScriptRoot')
$types = @('bool', 'char', 'decimal', 'double', 'int', 'int64', 'long', 'single', 'string', 'string[]', 'void', 'ref', 'ordered',
    'pscustomobject', 'Math', 'regex', 'StringComparison', 'Numerics.BigInteger', 'Globalization.CultureInfo',
    'Globalization.NumberStyles', 'System.Globalization.CultureInfo', 'System.Globalization.NumberStyles',
    'System.Text.RegularExpressions.RegexOptions')
$methods = @('Abs', 'Add', 'Ceiling', 'ContainsKey', 'DivRem', 'EndsWith', 'Equals', 'Floor', 'GetType', 'IndexOf', 'IsInfinity',
    'IsMatch', 'IsNaN', 'IsNegativeInfinity', 'IsNullOrEmpty', 'IsNullOrWhiteSpace', 'IsPositiveInfinity', 'LastIndexOf', 'Match',
    'Matches', 'Max', 'Min', 'new', 'NextMatch', 'Parse', 'Pow', 'Remove', 'Substring', 'ToString', 'Trim', 'TrimStart',
    'Truncate', 'TryParse')
function Read-Source($ast) { $all = $ast.FindAll({ $true }, $true); return $all }
# True when one of the assignments (or a definition) has run whenever the call runs: a statement before the call, of a
# block that holds it. A trap can run before the statements above it, so nothing outside a trap counts for a call inside one.
function Test-RunsFirst($assignments, $call) {
    foreach ($d in $assignments) {
        if ($d.Extent.EndOffset -gt $call.Extent.StartOffset) { continue }
        if ($d.Parent -isnot "$L.StatementBlockAst" -and $d.Parent -isnot "$L.NamedBlockAst") { continue }
        for ($p = $call.Parent; $p -and $p -isnot "$L.TrapStatementAst"; $p = $p.Parent) {
            if ([object]::ReferenceEquals($p, $d.Parent)) { return $true }
        }
    }
    return $false
}
$reports = foreach ($path in $Gate) {
    $tokens = $null; $errors = $null
    $file = [System.Management.Automation.Language.Parser]::ParseFile($path, [ref]$tokens, [ref]$errors)
    $refused = [System.Collections.Generic.List[string]]::new()
    if ($errors.Count) { $refused.Add("<file>: the source does not parse: $($errors[0].Message)") }
    # The row statement runs in every row too: it is bound by the same naming and binding rules as the file.
    $call = [System.Management.Automation.Language.Parser]::ParseInput($Statement, [ref]$tokens, [ref]$errors)
    if ($errors.Count) { $refused.Add("<statement>: the statement does not parse: $($errors[0].Message)") }
    $everything = @(Read-Source $file) + @(Read-Source $call)
    # A return or an exit at load ends it, and so does a break or a continue outside a loop: what is written after one
    # may never be defined. A trap can run after any statement, so a return in one ends the load from the start.
    $ends = [int]::MaxValue
    # Every depth is searched: a search that leaves out nested blocks leaves out a trap's body too.
    # A file may have no end block at all (only begin, process or clean): that is refused below, not a crash here.
    foreach ($n in @(if ($file.EndBlock) { $file.EndBlock.FindAll({ $true }, $true) })) {
        if ($n -isnot "$L.ReturnStatementAst" -and $n -isnot "$L.ExitStatementAst" -and
            $n -isnot "$L.BreakStatementAst" -and $n -isnot "$L.ContinueStatementAst") { continue }
        $loop = $false; $trap = $false; $inner = $false
        for ($p = $n.Parent; $p -and $p -ne $file.EndBlock; $p = $p.Parent) {
            if ($p -is "$L.FunctionDefinitionAst" -or $p -is "$L.ScriptBlockExpressionAst") { $inner = $true }
            if ($p -is "$L.LoopStatementAst" -or $p -is "$L.SwitchStatementAst") { $loop = $true }
            if ($p -is "$L.TrapStatementAst") { $trap = $true }
        }
        if ($inner) { continue }   # it leaves its own function or block
        if (($n -is "$L.BreakStatementAst" -or $n -is "$L.ContinueStatementAst") -and ($loop -or $trap)) { continue }
        $ends = [Math]::Min($ends, $(if ($trap) { 0 } else { $n.Extent.StartOffset }))
    }
    $functions = @{}
    foreach ($n in $everything) {
        if ($n -isnot "$L.FunctionDefinitionAst") { continue }
        # A Verb-Noun name is one no alias has; an alias would run in the function's place.
        if ($n.Name -notmatch '^[A-Za-z]+-[A-Za-z0-9]+$' -or $n.Parent -ne $file.EndBlock -or $functions.ContainsKey($n.Name)) {
            $refused.Add("<file>: a function that is not defined once, at the top level, under a Verb-Noun name: $($n.Name)")
        } elseif ($n.Extent.StartOffset -gt $ends) {
            $refused.Add("<file>: a function written after a statement that ends the load: $($n.Name)")
        }
        $functions[$n.Name] = $n
    }
    $called = @{}
    foreach ($n in $everything) {
        if ($n -is "$L.CommandAst" -and $n.InvocationOperator -eq 'Ampersand' -and $n.CommandElements[0] -is "$L.VariableExpressionAst") {
            $called[($n.CommandElements[0].VariablePath.UserPath -replace '^.*:')] = $true
        }
    }
    foreach ($n in $everything) {
        $bad = $null
        if ($n -is "$L.VariableExpressionAst") {
            $name = $n.VariablePath.UserPath -replace '^.*:'
            if ($n.Splatted) { $bad = 'splatting' }
            elseif (@('ExecutionContext', 'Host', 'PSCmdlet', 'PSDefaultParameterValues') -contains $name) { $bad = 'engine variable' }
            elseif ($called.ContainsKey($name)) {
                $parent = $n.Parent
                $isDefinition = $parent -is "$L.AssignmentStatementAst" -and $parent.Left -eq $n -and $parent.Operator -eq 'Equals' -and
                    $parent.Right -is "$L.CommandExpressionAst" -and $parent.Right.Expression -is "$L.ScriptBlockExpressionAst"
                $isCall = $parent -is "$L.CommandAst" -and $parent.InvocationOperator -eq 'Ampersand' -and $parent.CommandElements[0] -eq $n
                # one the session already holds may refuse the assignment (a read-only one), and then keeps its value
                if ((@('_', 'args', 'input', 'this', 'matches', 'foreach', 'switch', 'PSItem') + $held) -contains $name -or
                    -not ($isDefinition -or $isCall)) { $bad = 'a called variable used any other way' }
            }
        } elseif ($n -is "$L.CommandParameterAst") {
            if ($n.ParameterName -match '^(ov|ev|wv|iv|pv|outv|errorv|warningv|informationv|pi)') { $bad = 'out-variable parameter' }
        } elseif ($n -is "$L.DataStatementAst") { $bad = 'data statement' }
        elseif ($n -is "$L.AttributeAst" -and $n.Parent -is "$L.ParamBlockAst" -and
            $n.TypeName.FullName -match '(^|\.)Alias(Attribute)?$') { $bad = 'a function alias' }
        if ($bad) { $refused.Add("<file>: ${bad}: $($n.Parent.Extent.Text)") }
    }
    $roots = @(foreach ($n in (Read-Source $call)) {
            if ($n -is "$L.CommandAst" -and $n.GetCommandName() -and $functions.ContainsKey($n.GetCommandName())) { $n.GetCommandName() } })
    # Where the load first can enter one of the file's functions: a function it enters then finds only what is defined by
    # there. It enters one by a statement that names it, or calls a block, at any depth; a trap can run after any statement.
    $enters = { param($n) $n -is "$L.CommandAst" -and ($n.InvocationOperator -ne 'Unknown' -or
            ($n.GetCommandName() -and $functions.ContainsKey($n.GetCommandName()))) }
    $loadRuns = [int]::MaxValue
    foreach ($s in $file.EndBlock.Statements) {
        if ($s -isnot "$L.FunctionDefinitionAst" -and $s.Find($enters, $true)) { $loadRuns = $s.Extent.StartOffset; break }
    }
    foreach ($s in $file.EndBlock.Traps) { if ($s.Find($enters, $true)) { $loadRuns = 0 } }
    $queue = [System.Collections.Generic.Queue[object]]::new()
    $seen = [ordered]@{}
    foreach ($name in $roots) { $seen[$name] = $true; $queue.Enqueue(@($name, $functions[$name])) }
    $queue.Enqueue(@('<statement>', $call))   # the statement runs in every row too: the same rules
    foreach ($s in $file.EndBlock.Statements) { if ($s -isnot "$L.FunctionDefinitionAst") { $queue.Enqueue(@('<top level>', $s)) } }
    foreach ($s in $file.EndBlock.Traps) { $queue.Enqueue(@('<top level>', $s)) }
    if ($file.UsingStatements.Count -gt 0 -or $file.ParamBlock -or $file.BeginBlock -or $file.ProcessBlock -or $file.DynamicParamBlock -or
        $file.CleanBlock -or $file.ScriptRequirements) {
        $refused.Add('<top level>: a using statement, #requires, param block or named block')
    }
    while ($queue.Count -gt 0) {
        $where, $body = $queue.Dequeue()
        $nodes = Read-Source $body
        # A variable invoked with & must hold a script block written in this same function, and nothing else, and the
        # assignment must have run by then: until it has, the name holds what it held before.
        $blocks = @{}; $written = @{}
        foreach ($n in $nodes) {
            if ($n -is "$L.AssignmentStatementAst" -and $n.Left -is "$L.VariableExpressionAst") {
                $isBlock = $n.Right -is "$L.CommandExpressionAst" -and $n.Right.Expression -is "$L.ScriptBlockExpressionAst"
                $key = $n.Left.VariablePath.UserPath
                $blocks[$key] = $isBlock -and (-not $blocks.ContainsKey($key) -or $blocks[$key])
                $written[$key] = @($written[$key]) + @($n)
            }
        }
        foreach ($n in $nodes) {
            $bad = $null
            if ($n -is "$L.CommandAst") {
                $command = $n.GetCommandName()
                if (-not $command) {
                    $target = $n.CommandElements[0]
                    if (-not ($n.InvocationOperator -eq 'Ampersand' -and $target -is "$L.VariableExpressionAst" -and
                            $blocks[$target.VariablePath.UserPath] -and
                            (Test-RunsFirst @($written[$target.VariablePath.UserPath] | Where-Object { $_ }) $n))) { $bad = 'call' }
                } elseif ($functions.ContainsKey($command) -and
                        # it is the file's function only once defined: by this call, or, inside a function, by any load
                        ($where -eq '<statement>' -or (Test-RunsFirst @($functions[$command]) $n) -or
                            ($where -ne '<top level>' -and $functions[$command].Extent.EndOffset -le $loadRuns))) {
                    if (-not $seen.Contains($command)) { $seen[$command] = $true; $queue.Enqueue(@($command, $functions[$command])) }
                } elseif ($where -eq '<statement>' -and $command -eq 'ConvertTo-Json') {   # it writes the verdict out
                } elseif ($command -eq 'New-Object') {
                    if ($n.CommandElements.Count -ne 2 -or $newObjects -notcontains $n.CommandElements[1].Extent.Text) { $bad = 'new object' }
                } elseif ($cmdlets -notcontains $command) { $bad = 'command' }
                elseif ($n.CommandElements.Count -ne 2 -or $n.CommandElements[1] -isnot "$L.ScriptBlockExpressionAst") { $bad = 'filter form' }
            } elseif ($n -is "$L.TypeExpressionAst" -or $n -is "$L.TypeConstraintAst") {
                if ($types -notcontains $n.TypeName.FullName) { $bad = 'type' }
            } elseif ($n -is "$L.InvokeMemberExpressionAst") {
                if ($n.Member -isnot "$L.StringConstantExpressionAst" -or $methods -notcontains $n.Member.Value -or
                    ($n.Static -and $n.Expression -isnot "$L.TypeExpressionAst")) { $bad = 'method' }
            } elseif ($n -is "$L.MemberExpressionAst") {
                if ($n.Static -and $n.Expression -isnot "$L.TypeExpressionAst") { $bad = 'static member' }
            } elseif ($n -is "$L.VariableExpressionAst") {
                $name = $n.VariablePath.UserPath -replace '^.*:'
                if ($n.VariablePath.IsDriveQualified) { $bad = 'drive variable' }
                elseif ($held -contains $name -and $plain -notcontains $name) { $bad = 'session variable' }
            } elseif ($n -is "$L.RedirectionAst") { $bad = 'redirection' }
            elseif ($n -is "$L.SwitchStatementAst") { if ($n.Flags -band [System.Management.Automation.Language.SwitchFlags]::File) { $bad = 'switch -File' } }
            elseif ($n -is "$L.BinaryExpressionAst") { if ($n.Operator -eq 'As' -and $n.Right -isnot "$L.TypeExpressionAst") { $bad = '-as' } }
            if ($bad) { $refused.Add("${where}: ${bad}: $($n.Extent.Text)") }
        }
    }
    [pscustomobject]@{ roots = $roots; reached = @($seen.Keys); refused = @($refused) }
}
ConvertTo-Json -InputObject @($reports) -Depth 4 -Compress
"""


def _gone_within(pid: int, seconds: float, born: str = "") -> bool:
    """True once the process `pid` is seen to have ended (a zombie has ended) within `seconds`; one first seen later is no.
    With `born` (when that process started), another process under the same number means it has ended."""
    deadline = time.monotonic() + seconds
    if os.name == "nt":
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.restype = wintypes.HANDLE
        kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel.OpenProcess(0x00101000, False, pid)   # SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            # ERROR_INVALID_PARAMETER: no such process
            return ctypes.get_last_error() == 87 and time.monotonic() <= deadline
        try:
            if born:
                times = [wintypes.FILETIME() for _ in range(4)]   # creation, exit, kernel, user
                kernel.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(wintypes.FILETIME)] * 4
                if (kernel.GetProcessTimes(handle, *(ctypes.byref(each) for each in times))
                        and str(times[0].dwHighDateTime << 32 | times[0].dwLowDateTime) != born):
                    return time.monotonic() <= deadline
            left = max(0, deadline - time.monotonic())   # the identity check spent from the same limit
            return kernel.WaitForSingleObject(handle, int(left * 1000)) == 0 and time.monotonic() <= deadline
        finally:
            kernel.CloseHandle(handle)
    while True:
        try:
            # the process's name is in it, in whatever bytes it was given
            stat = Path(f"/proc/{pid}/stat").read_text(errors="replace").rsplit(")", 1)[1].split()
            ended = stat[0] == "Z" or (born != "" and stat[19] != born)   # field 22: when this process started
        except (FileNotFoundError, ProcessLookupError):
            ended = True
        now = time.monotonic()
        if ended or now >= deadline:
            return ended and now <= deadline
        time.sleep(min(0.05, deadline - now))


def _child_wait(alive: Path, seconds: int) -> str:
    """What a fixture's child does: it waits while `alive` exists and no `.stop` file does, at most `seconds`. A child
    that ran out that time says so in a `.ran-out` file."""
    return (f"for ($i = 0; $i -lt {seconds * 10} -and [IO.File]::Exists({_q(alive)}) -and "
            f"-not [IO.File]::Exists({_q(alive.with_suffix('.stop'))}); $i++) "
            "{ Start-Sleep -Milliseconds 100 }; "
            f"if ($i -ge {seconds * 10}) {{ [IO.File]::WriteAllText({_q(alive.with_suffix('.ran-out'))}, '') }}")


def _child_row(record: Path, seconds: int, tail: str) -> str:
    """A row that starts a child which holds its pipes until _let_go(record), at most `seconds`; the row then records the
    child's pid, all or nothing, and runs `tail`. The tree stop cannot always reach the child (no job, or taskkill
    refused), so the test that started it lets it go itself: that needs no record and can end no other process."""
    alive, part = record.with_suffix(".run"), record.with_suffix(".part")
    alive.write_text("", encoding="utf-8")
    child = base64.b64encode(_child_wait(alive, seconds).encode("utf-16-le")).decode("ascii")
    return (f"$p = Start-Process -NoNewWindow -PassThru -FilePath {_q(PWSH)} -ArgumentList "
            f"'-NoLogo','-NoProfile','-NonInteractive','-EncodedCommand','{child}'; "
            # when the child started, as _gone_within reads it from the OS: written first, so a record always has it
            "$born = if ($IsWindows) { $p.StartTime.ToFileTimeUtc() } else "
            "{ ([IO.File]::ReadAllText(\"/proc/$($p.Id)/stat\") -replace '(?s)^.*\\) ').Split(' ')[19] }; "
            f"[IO.File]::WriteAllText({_q(record.with_suffix('.born'))}, [string]$born); "
            f"[IO.File]::WriteAllText({_q(part)}, [string]$p.Id); [IO.File]::Move({_q(part)}, {_q(record)}){tail}")


def _born_record(record: Path) -> str:
    """When the child of _child_row(record, ...) started, as its row wrote it; '' when the row wrote none."""
    born = record.with_suffix(".born")
    return born.read_text(encoding="utf-8").strip() if born.is_file() else ""


def _let_go(record: Path) -> None:
    """The child of _child_row(record, ...) leaves, whether or not the row got as far as recording it."""
    try:
        record.with_suffix(".stop").touch()   # needs no delete, which a reader that shares no delete would refuse
    finally:
        record.with_suffix(".run").unlink(missing_ok=True)


def _record_of(script: str) -> str:
    """The pid record that a script of _child_row moves into place, read back out of the form _q writes."""
    literal = f"'((?:{_QUOTES}{{2}}|(?!{_QUOTES}).)*)'"
    # Every literal is taken whole, left to right, so a path that spells the call is never read as the call (sol r11 1).
    found = re.finditer(rf"\[IO\.File\]::Move\({literal}, {literal}\)|{literal}", script, re.DOTALL)   # a line break too
    moved = next(match for match in found if match[2] is not None)
    return re.sub(f"{_QUOTES}({_QUOTES})", r"\1", moved[2])


@requires_pwsh
class RuntimeBackstopBehaviourTests(_RowCase):
    """3. The runtime backstop, EXECUTED: the app's real summary format goes through the runner's real
    parser and decision function (sol hardening: a text match passed under inverted/disabled guards)."""

    def test_the_app_summary_and_gate_lines_carry_wrap_fields(self) -> None:
        text = MAIN_WINDOW.read_text(encoding="utf-8")
        summary = _literal_template(text, "playback_smoke.summary session=%1")
        gate = _literal_template(text, "playback_smoke.gate session=%1")
        for template in (summary, gate):
            for key in ("wrapped", "wrap_count", "total_frames", "clip_seconds"):
                self.assertRegex(template, rf"\b{key}=%\d+", template)

    def test_the_behaviour_table(self) -> None:
        for index, (fields, window, launch_only, expected, row) in enumerate(_table_rows()):
            with self.subTest(row=index, fields=fields, window=window, launch_only=launch_only):
                verdict = _row_value(row)
                self.assertEqual(verdict["invalid"], expected, verdict)

    def _shared_state_reports(self, gates: list[Path], statement: str = "") -> list[dict]:
        tmp = tempfile.TemporaryDirectory(prefix="gate-static-")
        self.addCleanup(tmp.cleanup)
        check = Path(tmp.name) / "shares-nothing.ps1"
        check.write_text(_SHARES_NOTHING_CHECK, encoding="utf-8")
        statement = statement or _verdict_statement(_summary_line(), 24, require_window_stop=True)
        proc = _pwsh(f"& {_q(check)} -Gate {','.join(_q(gate) for gate in gates)} -Statement {_q(statement)}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_a_loop_verdict_reads_and_waits_on_nothing_another_row_could_change(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1, adversary A1 on 186e587a: rows that run at the same time could wait for each
        # other through a file. The real gate's verdict path has no way to do that, and this keeps it so.
        (report,) = self._shared_state_reports([GATE])
        self.assertIn("Get-GuiSmokeLoopVerdict", report["roots"])
        self.assertGreater(len(report["reached"]), len(report["roots"]), report)
        self.assertEqual(report["refused"], [])

    def test_the_reads_and_waits_on_nothing_check_is_mutation_tested(self) -> None:
        source = GATE.read_text(encoding="utf-8")
        verdict = "\n    $failures = @()\n    $paceRule = 'native'; $conformPlaybackFps"
        # Test-GuiSmokeIntegerLiteral is reached only through another helper (Get-GuiSmokeExactCounter).
        helper = "\n    if ($null -eq $Text) { return $false }\n    $t = [regex]::Match"
        marker = "[IO.File]::WriteAllText('fixture.ready', 'x'); $null = [IO.File]::ReadAllText('fixture.ready')"
        mutations = {
            "a marker file in the verdict": (verdict, marker),
            "a marker file in a helper": (helper, marker),
            "a sleep": (verdict, "Start-Sleep -Seconds 5"),
            "a file cmdlet": (verdict, "Set-Content -LiteralPath fixture.ready -Value x"),
            "a redirection": (verdict, "'x' > fixture.ready"),
            "a drive variable": (verdict, "${C:fixture.ready} = 'x'"),
            "a named mutex": (verdict, "$m = New-Object Threading.Mutex($false, 'gate-row')"),
            "a named event": (verdict, "$e = [Threading.EventWaitHandle]::new($false, 'ManualReset', 'gate-row')"),
            "a wait on a handle": (verdict, "$null = $Summary.WaitOne(5000)"),
            "a process start": (verdict, "Start-Process cmd"),
            "a native command": (verdict, "& 'cmd.exe' /c exit"),
            # adversary A2 on 44f994ef: rows of a table share one console, and its title carries from row to row.
            "the console title": (verdict, "$Host.UI.RawUI.WindowTitle = 'gate-row'"),
            "the console title read": (verdict, "$seen = $host.UI.RawUI.WindowTitle"),
            "a built script block": (verdict, "& ([scriptblock]::Create('1'))"),
            "a top-level read": ("\nfunction Get-GuiSmokeLoopVerdict {", "$script:seen = Get-Content fixture.ready"),
        }
        # sol A1 on a45015fcc: a variable called with & could be bound again, by name, after its script block was written.
        block = "$review = { $false }; "
        call = "; & $review -LiteralPath fixture.ready"
        mutations.update({
            "foreach rebinds a called block": (verdict, block + "foreach ($review in @('Test-Path')) { }" + call),
            "a parameter rebinds a called block": (verdict, block + "$x = { param($review) & $review }; $null = & $x 'Test-Path'"),
            "a scoped assignment rebinds a called block": (verdict, block + "$script:review = 'Test-Path'" + call),
            "an out-variable rebinds a called block": (
                verdict, block + "$null = @('Test-Path') | Where-Object { $true } -OutVariable review" + call),
            "a gate function's out-variable": (
                verdict, block + "$null = Test-GuiSmokeIntegerLiteral -Text '1' -ov review" + call),
            "a splatted common parameter": (
                verdict, "$common = @{ OutVariable = 'x' }; $null = Test-GuiSmokeIntegerLiteral -Text '1' @common"),
            "a data statement": (verdict, "data review { 'Test-Path' }"),
            "default parameter values": (verdict, "$PSDefaultParameterValues = @{ 'Where-Object:OutVariable' = 'x' }"),
            # adversary A1 on d9f8c283: an assignment that has not run by its call leaves what the variable held before,
            # for an automatic one the gate's own path.
            "a called block assigned in a branch": (
                verdict, "if ($false) { $PSCommandPath = { $null } }; & $PSCommandPath"),
            "a called block assigned after its call": (verdict, "& $review; $review = { $false }"),
            "a trap calls a block assigned later": (verdict, "trap { & $review; continue }; $review = { $false }"),
            "a called read-only variable": (verdict, "trap { continue }; $PID = { 1 }; & $PID"),
        })
        mutated_sources = {}
        for name, (needle, added) in mutations.items():
            self.assertEqual(source.count(needle), 1, f"mutation anchor not unique or vanished: {name}")
            mutated_sources[name] = source.replace(needle, f"\n    {added}{needle}")
        read = "$null = [IO.File]::ReadAllText('fixture.ready')"
        self.assertEqual(source.count(helper), 1)
        # sol A1 and A2 on a45015fcc: a name resolved to the wrong definition, and code outside the scanned blocks.
        mutated_sources.update({
            "a later nested definition hides the live one": (
                source.replace(helper, f"\n    {marker}{helper}")
                + "\nfunction Unused-GuiSmokeShadow { function Test-GuiSmokeIntegerLiteral { param($Text) $true } }\n"),
            "a scoped function shadows an allowed cmdlet": source + f"\nfunction script:Where-Object {{ {read} }}\n",
            "a clean block": f"end {{\n{source}\n}}\nclean {{ {read} }}\n",
            "a trap": source + f"\ntrap {{ {read}; continue }}\n",
            "a required module": "#requires -Modules NoSuchGateModule\n" + source,
            # An alias outranks a function of the same name: `gc` here would run Get-Content, not the function scanned.
            "a function an alias outranks": (
                source.replace(verdict, f"\n    $null = gc fixture.ready{verdict}") + "\nfunction gc { $true }\n"),
            # sol A1 and A5 on 0f9e893c8: an alias a function declares for itself, and source the parser gave up on.
            "a function declares another one's name as its alias": source + (
                "\nfunction Test-GateShadow { [Alias('Test-GuiSmokeIntegerLiteral')] param([string]$Text) " + read + " }\n"),
            "source that does not parse": source + "\n<# never closed\n",
            # adversary A5 on 8cfb81d7: a gate with no end block stopped the check itself, and no gate got a report.
            "only a begin block": "begin { $null = 1 }",
            "only a process block": "process { $null = 1 }",
            "only a clean block": "clean { $null = 1 }",
            "the gate reads itself again at its top level": source + (
                "\nif (-not $reviewSawGate) { $reviewSawGate = $true; "
                "if ($false) { $PSCommandPath = { $null } }; & $PSCommandPath }\n"),
            # adversary A4 on 6c79a68c: a call that runs before the function is defined runs the cmdlet of that name,
            # at the top level or in a function that the file enters while it loads.
            "a cmdlet read before a function takes its name": (
                "$seen = Get-Content fixture.ready\nfunction Get-Content { 'deny' }\n" + source),
            "a function entered at load before the name is defined": (
                "function Read-GateEarly { Get-Content fixture.ready }\n$seen = Read-GateEarly\n"
                "function Get-Content { 'deny' }\n" + source),
        })
        # The other ways a load enters a function before a later definition takes the name: by a block it calls or a
        # filter runs, or by a trap, which can run after any statement.
        early = "function Read-GateEarly { Get-Content fixture.ready }\n"
        late = "\nfunction Get-Content { 'deny' }\n" + source
        for name, load in (("a filter at load", "$seen = 1 | Where-Object { Read-GateEarly }"),
                           ("a called block at load", "$enter = { Read-GateEarly }\n$seen = & $enter"),
                           ("a trap at load", "trap { $null = Read-GateEarly; continue }\n$seen = [int]'x'")):
            mutated_sources[f"{name} enters a function before the name is defined"] = early + load + late
        # sol r13 2: what follows a statement that ends the load is never defined, so it cannot take a cmdlet's name.
        shared = source.replace(verdict, f"\n    $null = Get-Content -LiteralPath fixture.ready{verdict}")
        for name, ends in (("a return", "return"), ("a return in a branch", "if ($true) { return }"),
                           ("a return in a loop", "foreach ($one in 1) { return }"), ("an exit", "exit 0"),
                           ("a break outside a loop", "break"), ("a continue outside a loop", "continue"),
                           ("a trap that returns", "trap { return }\n$seen = [int]'x'")):
            mutated_sources[f"{name} before a shadow definition"] = (
                f"{shared}\n{ends}\nfunction Get-Content {{ 'deny' }}\n")
        mutants = [self.tmp_gate(text) for text in mutated_sources.values()]
        for name, report in zip(mutated_sources, self._shared_state_reports(mutants), strict=True):
            with self.subTest(name):
                self.assertTrue(report["refused"], f"mutation '{name}' survived the check")

    def test_the_reads_and_waits_on_nothing_check_passes_a_harmless_load(self) -> None:
        # sol r13 1: a load command that enters no function refused the gate's own calls to functions written below them.
        source = GATE.read_text(encoding="utf-8")
        preambles = {
            "a filter": "$null = 1 | Where-Object { $true }",
            "a new list": "$null = New-Object System.Collections.Generic.List[string]",
            "a loop left by break": "foreach ($one in 1, 2) { if ($one) { break } }",
            "a loop left by continue": "foreach ($one in 1, 2) { continue }",
            "a trap that goes on": "trap { continue }",
        }
        gates = [self.tmp_gate(f"{preamble}\n{source}") for preamble in preambles.values()]
        for name, report in zip(preambles, self._shared_state_reports(gates), strict=True):
            with self.subTest(name):
                self.assertIn("Get-GuiSmokeLoopVerdict", report["roots"])
                self.assertEqual(report["refused"], [])

    def test_a_failing_row_names_itself_and_hides_no_other(self) -> None:
        # adversary A2 on 186e587a: the first failing row raised before any subTest, unnamed, and the rest were never judged.
        calls = []

        def failing_row(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
            calls.append(script)
            if len(calls) % 2:
                raise subprocess.TimeoutExpired("pwsh", timeout)
            return subprocess.CompletedProcess([], 1, "", "row fault")

        for method in ("test_the_behaviour_table", "test_the_overrun_table",
                       "test_r8_a1_a_counter_text_that_is_not_an_integer_is_refused_not_rounded"):
            with self.subTest(method):
                calls.clear()
                result = unittest.TestResult()
                with mock.patch(f"{__name__}._pwsh", failing_row):
                    type(self)(method).run(result)
                reported = result.failures + result.errors
                self.assertGreater(len(calls), 1)
                self.assertEqual(len(reported), len(calls), reported[:2])
                self.assertEqual(len({str(test) for test, _text in reported}), len(calls))

    def test_the_row_limit_cannot_be_switched_off_or_raised(self) -> None:
        # adversary A3 on 186e587a: None removed the limit and a number past 120 raised it. No process runs here: the
        # stand-in cuts a row the way subprocess does, when the row would take longer than its limit.
        asked = []

        def row(script: str, *, timeout: float) -> subprocess.CompletedProcess:
            asked.append(timeout)
            if float(script if script.replace(".", "").isdigit() else 0) > timeout:
                raise subprocess.TimeoutExpired("pwsh", timeout)
            return subprocess.CompletedProcess([], 0, '{"invalid": false, "failures": []}', "")

        allowed = [0.001, 119.999, *range(1, 121)]
        refused = [None, True, "120", 0, -0.0, 120.001, 10**9, float("inf"), float("-inf"), float("nan"),
                   *range(-130, 0), *range(121, 131)]
        entries = {
            "one row": lambda limit: _loop_verdict("", 24, timeout=limit),
            "a table": lambda limit: _loop_verdicts([dict(line="", window=24)], row_timeout=limit),
            "scripts": lambda limit: _pwsh_each(["x"], timeout=limit),
        }
        with mock.patch(f"{__name__}._pwsh", row):
            for name, call in entries.items():
                for limit in allowed:
                    asked.clear()
                    call(limit)
                    self.assertEqual(asked, [limit], name)
                for limit in refused:
                    asked.clear()
                    with self.assertRaises(ValueError, msg=f"{name} took {limit!r}"):
                        call(limit)
                    self.assertEqual(asked, [], name)
            durations = [0, 4.999, 5, 5.001, 119.999, 120, 120.001, 130]
            for limit in (0.001, 5, 119.999, 120):
                settled = _pwsh_each([f"{takes:.3f}" for takes in durations], timeout=limit)
                self.assertEqual([error is None for _proc, error in settled], [takes <= limit for takes in durations], limit)

    def test_the_rows_of_a_table_keep_their_order(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1: rows run at the same time; each verdict still belongs to its row.
        forward = _overrun_outcomes(OVERRUN_CASES)
        self.assertEqual(_overrun_outcomes(OVERRUN_CASES[::-1])[::-1], forward)
        for name in ("O1 F1 8bcdb433, true count", "O8 a real wrap", "O5 1a667e8d"):
            index = next(i for i, row in enumerate(OVERRUN_CASES) if row[0] == name)
            self.assertEqual(_overrun_outcome(OVERRUN_CASES[index]), forward[index], name)

    def test_a_row_never_sees_what_an_earlier_row_left_behind(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1, adversary A1 on b1ef6313 and on 66605579: a gate that keeps state between calls
        # must judge a row of a table as it judges that row alone. A shared process kept $script: state; a runspace per row
        # still kept process-wide .NET state. O7 is judged here by a gate that switches its overrun rule off for the first
        # caller that reaches it, wherever that state is kept.
        source = GATE.read_text(encoding="utf-8")
        needle = "\n    $failures = @()\n    $paceRule = 'native'"
        self.assertEqual(source.count(needle), 1)
        index = next(i for i, row in enumerate(OVERRUN_CASES) if row[0] == "O7 23.976 one over")
        _name, fields, window, launch_only, require, clip_frames, *_expected = OVERRUN_CASES[index]
        leaks = {name: (f"\n    if (-not ${name}ReviewSawVerdict -and $Summary.native_fps -eq 23.976) "
                        f"{{ $RequireWindowStop = $false }}; ${name}ReviewSawVerdict = '1'")
                 for name in ("script:", "global:", "env:")}
        leaks["AppContext"] = ("\n    if ($Summary.source_advanced -eq 649 -and $null -eq [AppContext]::GetData('mlv.seen')) "
                               "{ $RequireWindowStop = $false }; [AppContext]::SetData('mlv.seen', $true)")
        # adversary A4 on 186e587a: a parent that already has the env: variable handed it to every row. Each mutant gate
        # clears it as it loads, so only in the row's own process; the parent has it set here to prove that is enough.
        load = "function Get-GuiSmokeLoopVerdict {"
        self.assertEqual(source.count(load), 1)
        clean = source.replace(load, "Remove-Item -LiteralPath Env:ReviewSawVerdict -ErrorAction Ignore\n" + load)
        with mock.patch.dict(os.environ, {"ReviewSawVerdict": "1"}):
            for name, leak in leaks.items():
                with self.subTest(name):
                    mutated = self.tmp_gate(clean.replace(needle, leak + needle))
                    alone = _loop_verdict(_summary_line(**fields), window, launch_only, gate=mutated, clip_frames=clip_frames,
                                          require_window_stop=require)
                    self.assertFalse(alone["invalid"], alone)
                    self.assertEqual(_overrun_outcomes(OVERRUN_CASES, mutated)[index][0][0], alone["invalid"])

    def test_a_row_that_blocks_past_its_limit_is_cut(self) -> None:
        # adversary A2 on 66605579: a synchronous .NET call kept a row running past its limit.
        source = GATE.read_text(encoding="utf-8")
        needle = "function Get-GuiSmokeLoopVerdict {"
        self.assertEqual(source.count(needle), 1)
        blocker = ("[IO.File]::WriteAllText(\"$PSCommandPath.began\", ''); "
                   f"[Threading.Thread]::Sleep({_OWN_END_S * 1000}); "
                   "[IO.File]::WriteAllText(\"$PSCommandPath.ran-out\", '')\n")
        # A row cut before it reached its blocker shows nothing. A slow machine that had not is given the longer limits
        # in turn, up to the most a row may have. Each attempt has a gate of its own, so its marks and its report are
        # its own (sol r15 hardening).
        for limit in (5, 30, _ROW_LIMIT_S):
            mutated = self.tmp_gate(source.replace(needle, blocker + needle, 1))
            with self.assertRaises(subprocess.TimeoutExpired) as caught:
                _loop_verdicts([dict(line=_summary_line(), window=24)], mutated, row_timeout=limit)
            if Path(f"{mutated}.began").is_file():
                break
        self.assertTrue(Path(f"{mutated}.began").is_file(), "no row reached its blocker within its limit")
        # A row whose tree could not be ended may still be blocked: that report is no cut (sol r11 2).
        self.assertEqual(caught.exception.unended, "", "a row was not ended")
        # The row was cut before its blocker ended by itself. No number of seconds is asked: starting a process, its job
        # and its tree stop have no limit here, so an elapsed bound would charge them to the row (sol r10 2).
        self.assertFalse(Path(f"{mutated}.ran-out").exists(), "the blocked row ran to its own end")

    def test_a_timed_out_row_is_not_held_open_by_a_child_it_started(self) -> None:
        # sol A3 on a45015fcc: on a timeout Windows read the row's pipes to their end, and a child the row had started
        # kept them open for as long as it lived, so no row of the table was reported before then.
        tmp = tempfile.TemporaryDirectory(prefix="gate-holder-")
        self.addCleanup(tmp.cleanup)
        # A row cut before it started its child shows nothing, so a slow machine is given the longer limits in turn.
        for attempt, limit in enumerate((10, 30, _ROW_LIMIT_S), start=1):
            record = Path(tmp.name) / f"attempt-{attempt}.pid"
            self.addCleanup(_let_go, record)
            holder = _child_row(record, _OWN_END_S, "; $p.WaitForExit()")
            ran_out = []

            def held() -> subprocess.CompletedProcess:
                try:
                    return _pwsh(holder, timeout=limit)
                finally:   # looked at as this report settles: the row beside it may finish long after (sol r11 3)
                    ran_out.append(record.with_suffix(".ran-out").exists())

            # The healthy row beside it has a limit of its own: how long pwsh takes to start is not what this row is about.
            rows = _each_row([held, lambda: _pwsh("1", timeout=_ROW_LIMIT_S)])
            control = rows[1]
            # sol r15 5: a report whose drain gave up on the pipes did not wait for what held them, whenever it is looked
            # at. (A launcher that waits after its drain, closing a pipe, is caught on the stand-in clock below.)
            gave_up = isinstance(rows[0][1], _RowTimeout) and _DRAIN_GAVE_UP in rows[0][1].unended
            # sol r13 4: the worker looks after its report, by as long as it is off, so otherwise a mark seen here cannot
            # be put before or after the report: the attempt decides nothing and the next one is made. A report that
            # waits for its child drains its pipes and shows the mark every time.
            if record.is_file() and (gave_up or ran_out == [False]):
                break
        self.assertTrue(record.is_file(), "no row started its child within its limit")
        # The report came before the child ran out its own time. No number of seconds is asked: the OS calls that start
        # and end a process have no limit here (sol r10 2).
        self.assertTrue(gave_up or ran_out == [False], "the report waited for the child to end by itself, on every attempt")
        self.assertIsInstance(rows[0][1], subprocess.TimeoutExpired, rows[0])
        self.assertEqual((control[1], control[0] and (control[0].returncode, control[0].stdout.strip())),
                         (None, (0, "1")), control)

    def test_a_row_is_judged_on_all_its_output_and_within_its_limit(self) -> None:
        # sol A3 and A4 on 0f9e893c8, swept over every limit, row duration and child lifetime with no process and no
        # sleep: a row passes only once its output has ENDED (the row and every child holding it let go), and settles by
        # its limit either way. The stand-in is a Popen: a PIPE ends when the last holder lets go, a file does not say.
        clock = []

        class Popen:
            def __init__(self, args, *, stdout=None, **_options):
                self.args, self.returncode = args, 0
                # closing a pipe on Windows waits for the thread still reading it, so until its holders let go
                self.stdout = self.stderr = SimpleNamespace(close=lambda: clock.append(self.ends))
                takes, held = (float(part) for part in args[-1].split())
                self.ends = max(takes, held) if stdout == subprocess.PIPE else takes

            def communicate(self, input=None, timeout=None):
                if timeout is None:   # an unbounded drain: CPython's run() on Windows after a timeout
                    clock.append(self.ends)
                    return "", ""
                clock.append(min(self.ends, timeout))
                if self.ends > timeout:
                    raise subprocess.TimeoutExpired(self.args, timeout)
                return "", ""

            def poll(self):
                return 0

            def wait(self, timeout=None):
                return 0

            def kill(self):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *_exc):
                self.stdout.close()
                return False

        seconds = [0, 0.001, 4.999, 5, 5.001, 30, 119.999, 120, 120.001, 130, 3600]
        # The stand-in has no process to put in a job or to stop; the tree stop has its own tests below.
        with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", lambda _proc: None), \
                mock.patch(f"{__name__}._end_row_tree", lambda _proc, _job: ""), \
                mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: sum(clock))):
            for limit in (0.001, 5, 119.999, 120):
                for takes in seconds:
                    for held in seconds:
                        clock.clear()
                        _proc, error = _settled(lambda: _pwsh(f"{takes} {held}", timeout=limit))
                        ends = max(takes, held)
                        self.assertEqual((clock, error is None), ([min(ends, limit)], ends <= limit), (limit, takes, held))

    def test_output_a_child_writes_after_the_row_exits_is_still_read(self) -> None:
        # sol A3 on 0f9e893c8: a verdict followed by more output must not be judged on the part written first.
        # sol r3 B2: only an event may order the two, never a number of seconds.
        proc = self._late_output()
        self.assertEqual((proc.returncode, proc.stdout.split()), (0, ["first", "7"]), proc.stderr)

    def _late_output(self, tail: str = "") -> subprocess.CompletedProcess:
        """A row that prints `first`, then runs `tail`; the child it started prints `7` once the row's own process has ENDED.
        The row goes on only when the child is watching it, so the child cannot miss it or take a later process for it.
        On Linux the ended row stays a zombie until its output ends, and that waits for the child: a zombie has ended."""
        tmp = tempfile.TemporaryDirectory(prefix="gate-late-")
        self.addCleanup(tmp.cleanup)
        watching = Path(tmp.name) / "watching"
        child = (
            "$stat = \"/proc/$env:GATE_ROW_PID/stat\"\n"
            "if ($IsWindows) { $row = [Diagnostics.Process]::GetProcessById([int]$env:GATE_ROW_PID); $null = $row.Handle }\n"
            f"[IO.File]::WriteAllText({_q(watching)}, 'x')\n"
            "if ($IsWindows) { $row.WaitForExit() } else {\n"
            "  while ((Test-Path -LiteralPath $stat) -and [IO.File]::ReadAllText($stat) -notmatch '\\) [ZX] ') { Start-Sleep -Milliseconds 50 } }\n"
            "'7'")
        encoded = base64.b64encode(child.encode("utf-16-le")).decode("ascii")
        late = (f"$env:GATE_ROW_PID = $PID; Start-Process -NoNewWindow -FilePath {_q(PWSH)} -ArgumentList "
                f"'-NoLogo','-NoProfile','-NonInteractive','-EncodedCommand','{encoded}'; "
                f"while (-not (Test-Path -LiteralPath {_q(watching)})) {{ Start-Sleep -Milliseconds 50 }}; "
                f"[Console]::Out.WriteLine('first'); [Console]::Out.Flush(){tail}")
        return _pwsh(late, timeout=90)

    def test_the_late_output_comes_after_the_row_has_really_ended(self) -> None:
        # sol r4 B3: a row still running a second after its first line had its child's output read before its own last line.
        proc = self._late_output("; Start-Sleep -Seconds 1; [Console]::Out.WriteLine('last'); [Console]::Out.Flush()")
        self.assertEqual((proc.returncode, proc.stdout.split()), (0, ["first", "last", "7"]), proc.stderr)

    def test_every_failed_row_of_a_batch_is_named(self) -> None:
        # sol A2 on 0f9e893c8: a batch raised its first failed row only, and the others vanished.
        def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
            if "first" in script:
                raise subprocess.TimeoutExpired("pwsh", timeout)
            raise OSError("second row only")

        requests = [dict(line="first", window=24), dict(line="second", window=24)]
        with mock.patch(f"{__name__}._pwsh", stand_in):
            with self.assertRaises(AssertionError) as caught:
                _loop_verdicts(requests)
        for expected in ("row 0", "TimeoutExpired", "row 1", "second row only"):
            self.assertIn(expected, str(caught.exception))

    def test_a_row_whose_output_is_not_one_verdict_object_is_refused(self) -> None:
        # sol A4 on a45015fcc: a zero exit with `null` or a list was handed on as a verdict.
        for text in ("null", "[]", "1", '"x"'):
            def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
                return subprocess.CompletedProcess([], 0, text, "")
            with self.subTest(text), mock.patch(f"{__name__}._pwsh", stand_in):
                with self.assertRaises(AssertionError):
                    _loop_verdict("", 24)

    def test_a_table_row_that_gives_no_verdict_is_refused(self) -> None:
        source = GATE.read_text(encoding="utf-8")
        needle = "function Get-GuiSmokeLoopVerdict {"
        self.assertEqual(source.count(needle), 1)
        mutated = self.tmp_gate(source.replace(needle, needle + "\n    throw 'mutant'", 1))
        with self.assertRaises(AssertionError):
            _table_verdicts(mutated)

    # r17: a row on hosted Ubuntu failed with AssertionError(''). Its process exited non-zero with nothing on either
    # output, and the check reported those outputs and nothing else. A failed check now says how the process ended.
    def test_a_row_that_ends_silently_says_how_it_ended(self) -> None:
        # A real process: the gate leaves at once, with a code of its own and nothing on either output.
        source = GATE.read_text(encoding="utf-8")
        needle = "\n    $failures = @()\n    $paceRule = 'native'"   # in the verdict's body, past its param block
        self.assertEqual(source.count(needle), 1)
        mutated = self.tmp_gate(source.replace(needle, "\n    [Environment]::Exit(7)" + needle))
        with self.assertRaises(AssertionError) as caught:
            _loop_verdict(_summary_line(), 24, gate=mutated)
        report = str(caught.exception)
        for part in ("the row's process failed", "exit code 7: no signal", "its time limit of 120 s did not run out",
                     "last lines of stdout:\n    (nothing)", "last lines of stderr:\n    (nothing)"):
            self.assertIn(part, report)
        self.assertRegex(report, r"took \d+\.\d{3} s")

    def test_every_way_a_row_fails_its_check_says_how_its_process_ended(self) -> None:
        many = "".join(f"line {number}.\n" for number in range(200))
        cases = {   # name: (exit code, stdout, stderr, what the report says)
            "silent exit": (1, "", "", ("the row's process failed", "exit code 1: no signal")),
            "silent signal": (-11, "", "", ("exit code -11: ended by signal 11 (SIGSEGV)",)),
            "silent caught signal": (143, "", "", ("exit code 143", "catches signal 15")),
            "a large exit code": (3221225477, "", "", ("exit code 3221225477 (0xC0000005)",)),
            "long outputs": (1, many, many + "the last word", ("line 199.", "the last word")),
            "no output on success": (0, "", "a warning", ("is not a verdict", "exit code 0", "a warning")),
            "not a verdict object": (0, "null", "", ("no verdict object", "exit code 0", "    null")),
            "invalid against its failures": (0, '{"invalid": true, "failures": []}', "",
                                             ("is not what its failures say", "exit code 0")),
        }
        for name, (code, out, err, parts) in cases.items():
            def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
                return subprocess.CompletedProcess([], code, out, err)
            with self.subTest(name), mock.patch(f"{__name__}._pwsh", stand_in):
                with self.assertRaises(AssertionError) as caught:
                    _loop_verdict("", 24)
                report = str(caught.exception)
                for part in (*parts, "how long it took was not measured", "last lines of stdout:", "last lines of stderr:"):
                    self.assertIn(part, report)
                self.assertNotIn("line 100.", report)   # the last lines, not all of them

    def test_every_exit_check_of_a_child_says_how_it_ended(self) -> None:
        # The other checks of the same shape in this file: each was a bare assert on the two outputs alone.
        def silent(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess([], -15, "", "")

        checks = {"_gate": lambda: _gate(Path("x"), 24), "_policy": lambda: _policy("x"),
                  "_pass_through": lambda: _pass_through([]), "_run_oracle_table": lambda: _run_oracle_table("", [])}
        for name, check in checks.items():
            with self.subTest(name), mock.patch(f"{__name__}._pwsh", silent):
                with self.assertRaises(AssertionError) as caught:
                    check()
                self.assertIn("exit code -15: ended by signal 15 (SIGTERM)", str(caught.exception))

    def test_a_finished_row_keeps_how_long_it_took_and_its_limit(self) -> None:
        proc = _run([sys.executable, "-c", "raise SystemExit(3)"], timeout=60)
        self.assertEqual((proc.returncode, proc.limit_s), (3, 60))
        self.assertTrue(0 < proc.took_s <= 60, proc.took_s)

    @unittest.skipIf(os.name == "nt", "Windows has no signal to end a process by")
    def test_a_row_ended_by_a_real_signal_names_it(self) -> None:
        proc = _run([sys.executable, "-c", "import os, signal; os.kill(os.getpid(), signal.SIGKILL)"], timeout=60)
        self.assertIn("exit code -9: ended by signal 9 (SIGKILL)", _row_report(proc, "a row"))

    def test_an_output_that_does_not_decode_is_reported_like_a_failed_exit(self) -> None:
        # adversary A4, A5, A6 on 3dcb40c9: a decoder's own error could carry the whole output into the report, escape it
        # (a too deep value) or be the only word from a child that exited 0 and printed nothing.
        early = "X" * 501
        doubled = '{\n"early":"' + early + '",\n' + "\n" * 21 + '"invalid":false,"invalid":true,"failures":[]}'
        cases = {   # name: (stdout, what the report says)
            "a doubled field": (doubled, "a field is doubled"),
            "no JSON constant": (doubled.replace('"invalid":true,', '"value":NaN,'), "NaN is not JSON"),
            "a too deep value": ("[" * 100000 + "]" * 100000, "RecursionError"),
        }
        for name, (out, why) in cases.items():
            def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
                return subprocess.CompletedProcess([], 0, out, "a warning")
            with self.subTest(name), mock.patch(f"{__name__}._pwsh", stand_in):
                with self.assertRaises(AssertionError) as caught:
                    _loop_verdict("", 24)
                report = str(caught.exception)
                for part in (why, "exit code 0", "a warning"):
                    self.assertIn(part, report)
                self.assertNotIn(early, report)

        def silent(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess([], 0, "", "")

        checks = {"_gate": lambda: _gate(Path("x"), 24), "_policy": lambda: _policy("x"),
                  "_pass_through": lambda: _pass_through([]), "_run_oracle_table": lambda: _run_oracle_table("", [])}
        for name, check in checks.items():
            with self.subTest(name), mock.patch(f"{__name__}._pwsh", silent):
                with self.assertRaises(AssertionError) as caught:
                    check()
                self.assertIn("exit code 0", str(caught.exception))

    def test_a_second_ctrl_c_inside_the_first_ones_mark_waits_on_no_lock(self) -> None:
        # adversary A1 on 3dcb40c9: the batch's mark was a threading.Event, whose set() holds a lock that is not
        # re-entrant. A second Ctrl+C inside the first one's set() waited for that lock on its own thread for ever.
        blocked, cuts, real_set = [], [1], threading.Event.set

        def cut_set(event) -> None:
            # By ident: a thread that is starting sets an Event before current_thread() knows it.
            if threading.get_ident() != threading.main_thread().ident:
                return real_set(event)
            if not event._cond.acquire(blocking=False):
                return blocked.append(True)   # the real set() would wait here for ever
            try:
                if cuts:
                    cuts.pop()
                    signal.raise_signal(signal.SIGINT)
            finally:
                event._cond.release()
            real_set(event)

        class Pool(ThreadPoolExecutor):
            def submit(self, fn, *args, **kwargs):
                future = super().submit(fn, *args, **kwargs)
                future.result = lambda timeout=None: signal.raise_signal(signal.SIGINT)
                return future

        before = signal.signal(signal.SIGINT, signal.default_int_handler)
        try:
            with mock.patch.object(threading.Event, "set", cut_set), mock.patch(f"{__name__}.ThreadPoolExecutor", Pool):
                with self.assertRaises(KeyboardInterrupt):
                    _each_row([lambda: None])
        finally:
            signal.signal(signal.SIGINT, before)
        self.assertEqual(blocked, [])

    def test_a_ctrl_c_at_either_end_of_a_batch_leaves_the_handler_as_it_was(self) -> None:
        # adversary A2 on 3dcb40c9: one between the install and the try, or one that cut the restore, left the batch's
        # handler installed, and every later row then took it for a handler of the caller's.
        real = signal.signal
        for where in ("as it is installed", "before it is restored"):
            cut = []

            def put(number, handler):
                restoring = handler is signal.default_int_handler
                if where == "before it is restored" and restoring and not cut:
                    cut.append(True)
                    signal.raise_signal(signal.SIGINT)
                old = real(number, handler)
                if where == "as it is installed" and not restoring and not cut:
                    cut.append(True)
                    signal.raise_signal(signal.SIGINT)
                return old

            before = real(signal.SIGINT, signal.default_int_handler)
            try:
                with self.subTest(where):
                    with mock.patch.object(signal, "signal", put), self.assertRaises(KeyboardInterrupt):
                        _each_row([])
                    self.assertEqual(cut, [True])
                    self.assertIs(signal.getsignal(signal.SIGINT), signal.default_int_handler)
            finally:
                real(signal.SIGINT, before)

    def test_a_row_reaped_as_an_exception_left_its_wait_is_not_signalled(self) -> None:
        # adversary A3 on 3dcb40c9: only a Ctrl+C is held while the leader is waited for. Any other exception that leaves
        # the wait between the reap and the store of the status leaves returncode unset on a number that is free.
        stopped = []

        class Popen(subprocess.Popen):
            pid = 4242

            def __init__(self, args, **_options):
                self.args, self.returncode, self._child_created = args, None, True

            def communicate(self, input=None, timeout=None):
                raise bdb.BdbQuit()

            def __del__(self):
                pass

        def waitid(_kind, _pid, _options):
            raise ChildProcessError(10, "No child processes")

        host = SimpleNamespace(name="posix", waitid=waitid, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x01000000)
        with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}.os", host), \
                mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda row, _job: stopped.append(row.pid)):
            with self.assertRaises(bdb.BdbQuit):
                _run(["x"], timeout=5)
        self.assertEqual(stopped, [])

    def test_a_group_is_signalled_only_while_the_kernel_still_holds_the_leader(self) -> None:
        # adversary A4 on 0ffa99c0: a wait reaps before it stores the status, so an exception between the two leaves
        # returncode unset on a number that may already be another's. Swept: status stored x the kernel still holds it.
        for stored, held in itertools.product((None, 0), (True, False)):
            stopped, looked = [], []

            def waitid(_kind, pid, options):
                looked.append(options)
                if not held:
                    raise ChildProcessError(10, "No child processes")

            host = SimpleNamespace(name="posix", waitid=waitid, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x01000000)
            proc = SimpleNamespace(pid=4242, returncode=stored, _child_created=True, wait=lambda timeout: 0,
                                   communicate=lambda timeout: ("", ""))
            with self.subTest(stored=stored, held=held), mock.patch(f"{__name__}.os", host), \
                    mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda row, _job: stopped.append(row.pid)):
                self.assertEqual(_end_row_tree(proc, None), "")
                self.assertEqual(stopped, [4242] if stored is None and held else [])
                self.assertTrue(all(options & host.WNOWAIT for options in looked), looked)   # a look, never a reap

    def test_a_row_interrupted_while_it_is_set_up_is_still_ended(self) -> None:
        # adversary A3 on d9f8c283: the job was made before the clean-up's `try`, so an interrupt there left the row running.
        class Popen:
            pid, returncode = 0, None

            def __init__(self, args, **_options):
                self.args = args

        for thrown in (KeyboardInterrupt, SystemExit, MemoryError):
            ended = []

            def interrupted(_proc):
                raise thrown()

            with self.subTest(thrown.__name__), mock.patch.object(subprocess, "Popen", Popen), \
                    mock.patch(f"{__name__}._row_job", interrupted), \
                    mock.patch(f"{__name__}._end_row_tree", lambda _proc, job: ended.append(job) or ""):
                with self.assertRaises(thrown):
                    _pwsh("x", timeout=5)
                self.assertEqual(ended, [None])

    def test_a_reaped_rows_group_is_never_signalled(self) -> None:
        # adversary A2 on d9f8c283 and A3 on df5772f7: a result seen late has been reaped, so the row's number may name
        # another group by the time it is signalled, and no look before the signal holds it. Swept: host x reaped or not.
        for host, returncode in itertools.product(("posix", "nt"), (None, 0, 1, -9)):
            stopped = []
            proc = SimpleNamespace(pid=4242, returncode=returncode, wait=lambda timeout: 0,
                                   communicate=lambda timeout: ("", ""))
            with self.subTest(host=host, returncode=returncode), \
                    mock.patch(f"{__name__}.os", SimpleNamespace(name=host)), \
                    mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda held, _job: stopped.append(held.pid)):
                self.assertEqual(_end_row_tree(proc, None), "")
                self.assertEqual(stopped, [] if host == "posix" and returncode is not None else [4242])

    def test_a_row_interrupted_as_soon_as_its_process_exists_is_still_ended(self) -> None:
        # adversary A2 on df5772f7: the `try` began after the process did. The interrupt lands on the first line of the
        # launcher that runs once Popen has returned.
        made, ended = [], []

        class Popen:
            pid, returncode = 0, None

            def __init__(self, args, **_options):
                self.args = args
                made.append(True)

        def interrupt(frame, event, _arg):
            if frame.f_code is not _run.__code__:
                return None
            if event == "line" and made:
                raise KeyboardInterrupt
            return interrupt

        before = sys.gettrace()
        with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", lambda _proc: None), \
                mock.patch(f"{__name__}._end_row_tree", lambda proc, _job: ended.append(proc.args) or ""):
            try:
                sys.settrace(interrupt)
                with self.assertRaises(KeyboardInterrupt):
                    _run(["x"], timeout=5)
            finally:
                sys.settrace(before)
        self.assertEqual(ended, [["x"]])

    def test_an_interrupt_at_any_line_of_the_launcher_closes_the_job(self) -> None:
        # sol r13 5: one interrupt between the collected output and the close left the job open, and with it any child
        # that had let go of the pipes. Swept: the row passes or times out x the interrupt on each line that runs once
        # the job exists, in the launcher and in its clean-up.
        # Each row runs inside a generator, which has an exception state of its own that ends with it. An interrupt that a
        # trace raises as a `with` block is being left on an exception lands before CPython has pushed that exception, and
        # its clean-up of the push then leaves the row's time-out as the exception being handled, for good. A real Ctrl+C
        # is held for the whole row and cannot land there.
        def apart(call):
            yield call()

        for times_out in (False, True):
            for at in itertools.count(1):
                closed, made, lines, fired = [], [], [], []

                class Job:
                    def kill_and_wait(self, timeout):
                        return 0

                    def close(self):
                        closed.append(True)

                class Popen:
                    pid, returncode = 0, None

                    def __init__(self, args, **_options):
                        self.args, self.timed_out = args, times_out

                    def communicate(self, input=None, timeout=None):
                        if self.timed_out:
                            self.timed_out = False
                            raise subprocess.TimeoutExpired(self.args, timeout)
                        self.returncode = 0
                        return "", ""

                    def wait(self, timeout=None):
                        return 0

                def job(_proc):
                    made.append(True)
                    return Job()

                def interrupt(frame, event, _arg):
                    if frame.f_code not in (_run.__code__, _end_row_tree.__code__):
                        return None
                    if event == "line" and made:
                        lines.append(frame.f_lineno)
                        if len(lines) == at:
                            fired.append(frame.f_lineno)
                            raise KeyboardInterrupt   # a trace that raises is switched off: one interrupt
                    return interrupt

                before = sys.gettrace()
                with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", job), \
                        mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda _proc, _job: None):
                    try:
                        sys.settrace(interrupt)
                        next(apart(lambda: _settled(lambda: _run(["x"], timeout=5))))
                    except KeyboardInterrupt:
                        pass
                    finally:
                        sys.settrace(before)
                if not fired:
                    break
                with self.subTest(times_out=times_out, line=fired[0]):
                    self.assertTrue(closed, "the job was left open")
            self.assertGreater(at, 3)

    def test_a_ctrl_c_never_lands_between_making_a_thing_and_keeping_it(self) -> None:
        # adversary A1 and A2 on 8cfb81d7: a Ctrl+C inside Popen or the job's set-up left nobody holding the process or
        # the job, and one part way through a close made the next close act on a handle that was no longer the row's.
        # A real SIGINT, swept: where it lands x the row passes or times out.
        for where, times_out in itertools.product(("the process starts", "the job is made", "the job is killed",
                                                   "the job is closing"), (False, True)):
            sent, handle, closed, ended = [], [], [], []

            def ctrl_c(place: str) -> None:
                if place == where and not sent:
                    sent.append(place)
                    signal.raise_signal(signal.SIGINT)

            class Job:
                def kill_and_wait(self, timeout):
                    ctrl_c("the job is killed")
                    return 0

                def close(self):
                    if handle:
                        closed.append(handle[0])   # the handle is gone, and not yet forgotten
                        ctrl_c("the job is closing")
                        handle.clear()

            class Popen:
                pid, returncode = 0, None

                def __init__(self, args, **_options):
                    self.args, self.timed_out = args, times_out
                    ctrl_c("the process starts")

                def communicate(self, input=None, timeout=None):
                    if self.timed_out:
                        self.timed_out = False
                        raise subprocess.TimeoutExpired(self.args, timeout)
                    self.returncode = 0
                    return "", ""

                def wait(self, timeout=None):
                    return 0

            def job(_proc):
                handle.append(44)
                ctrl_c("the job is made")
                return Job()

            before = signal.signal(signal.SIGINT, signal.default_int_handler)
            try:
                with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", job), \
                        mock.patch.object(doctrine_outbox, "_kill_route_tree",
                                          lambda proc, held: ended.append(proc) or held.kill_and_wait(10)):
                    try:
                        _settled(lambda: _run(["x"], timeout=5))
                        interrupted = False
                    except KeyboardInterrupt:
                        interrupted = True
                self.assertIs(signal.getsignal(signal.SIGINT), signal.default_int_handler)
            finally:
                signal.signal(signal.SIGINT, before)
            with self.subTest(where=where, times_out=times_out):
                self.assertEqual(interrupted, bool(sent))   # the Ctrl+C still arrives
                self.assertEqual(closed, [44])              # once: never left open, never closed twice

    def test_a_ctrl_c_on_any_line_of_a_row_leaves_nothing_of_it_running(self) -> None:
        # adversary A1 on 5943cd59: a Ctrl+C that landed as a time-out or a failure began to be handled, before its
        # clean-up had started to hold interrupts, skipped the clean-up. A real SIGINT on every line of the launcher:
        # the row passes, times out or fails x a job or none x the line.
        for outcome, has_job in itertools.product(("passes", "times out", "fails"), (True, False)):
            for at in itertools.count(1):
                lines, running, open_job = [], [], []

                class Job:
                    def kill_and_wait(self, timeout):
                        return 0

                    def close(self):
                        open_job.clear()

                class Popen:
                    pid, returncode = 0, None

                    def __init__(self, args, **_options):
                        self.args, self.answers = args, [outcome]
                        running.append(True)

                    def communicate(self, input=None, timeout=None):
                        answer = self.answers.pop() if self.answers else "passes"
                        if answer == "times out":
                            raise subprocess.TimeoutExpired(self.args, timeout)
                        if answer == "fails":
                            raise UnicodeDecodeError("utf-8", b"\xff", 0, 1, "invalid start byte")
                        running.clear()
                        return "", ""

                    def wait(self, timeout=None):
                        return 0

                def job(_proc):
                    if not has_job:
                        return None
                    open_job.append(True)
                    return Job()

                def ctrl_c(frame, event, _arg):
                    if frame.f_code is not _run.__code__:
                        return None
                    if event == "line":
                        lines.append(frame.f_lineno)
                        if len(lines) == at:
                            signal.raise_signal(signal.SIGINT)
                    return ctrl_c

                before, traced = signal.signal(signal.SIGINT, signal.default_int_handler), sys.gettrace()
                interrupted = False
                try:
                    with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", job), \
                            mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda _proc, _job: running.clear()):
                        try:
                            sys.settrace(ctrl_c)
                            _settled(lambda: _run(["x"], timeout=5))
                        except KeyboardInterrupt:
                            interrupted = True
                        finally:
                            sys.settrace(traced)
                finally:
                    signal.signal(signal.SIGINT, before)
                if len(lines) < at:
                    break
                with self.subTest(outcome=outcome, has_job=has_job, line=lines[at - 1]):
                    self.assertEqual((interrupted, running, open_job), (True, [], []))
            self.assertGreater(at, 5)

    def test_an_interrupted_batch_starts_no_further_row(self) -> None:
        # adversary A2 on 5943cd59: interrupted while the rows were being queued, the pool was shut down without cancelling
        # them, and every queued row still started, a wave at a time.
        started, submitted, release = [], [], threading.Event()

        class Pool(ThreadPoolExecutor):
            def submit(self, fn, /, *args):
                submitted.append(super().submit(fn, *args))
                if len(submitted) == 3:
                    raise KeyboardInterrupt
                return submitted[-1]

            def shutdown(self, wait=True, *, cancel_futures=False):
                super().shutdown(wait=False, cancel_futures=cancel_futures)
                release.set()   # the row that was running ends only now, so what was still queued shows
                super().shutdown(wait=wait)

        def row(index: int):
            return lambda: started.append(index) or release.wait(30)

        with mock.patch(f"{__name__}.ThreadPoolExecutor", Pool), mock.patch(f"{__name__}._ROW_WORKERS", 1):
            with self.assertRaises(KeyboardInterrupt):
                _each_row([row(index) for index in range(5)])
        self.assertEqual(started, [0])

    def test_a_named_row_keeps_what_its_clean_up_could_not_confirm(self) -> None:
        # adversary A3 on 5943cd59: the named report was made from repr(error), which leaves a failure's notes out.
        error = UnicodeDecodeError("utf-8", b"\xff", 0, 1, "invalid start byte")
        error.add_note(_not_confirmed("fixture still active"))
        for rows, names in (([(None, error)], ["O7"]), ([(None, error), (None, error)], None)):
            with self.subTest(names=names), self.assertRaises(AssertionError) as caught:
                _row_values(rows, names)
            self.assertEqual(str(caught.exception).count("NOT ended: fixture still active"), len(rows))

    def test_no_process_is_started_once_the_limit_has_passed(self) -> None:
        # adversary A4 on 5943cd59: a thread held up before the launch started a process whose time was already gone.
        # Swept on a stand-in clock: the limit x how long the thread is held up before the launch.
        for limit, held in itertools.product((0.001, 5, 120), (0, 0.0005, 0.001, 0.01, 4.999, 5, 5.001, 120, 130)):
            started, looks = [], []

            class Popen:
                pid, returncode = 0, 0

                def __init__(self, args, **_options):
                    started.append(True)
                    self.args = args

                def communicate(self, input=None, timeout=None):
                    return "", ""

            clock = SimpleNamespace(monotonic=lambda: looks.append(1) or (100.0 if len(looks) == 1 else 100.0 + held))
            with self.subTest(limit=limit, held=held), mock.patch.object(subprocess, "Popen", Popen), \
                    mock.patch(f"{__name__}._row_job", lambda _proc: None), mock.patch(f"{__name__}.time", clock):
                _proc, error = _settled(lambda: _pwsh("x", timeout=limit))
                self.assertEqual((bool(started), error is None), ((100.0 + held) - 100.0 < limit,) * 2, error)
                if error is not None:
                    self.assertIsInstance(error, subprocess.TimeoutExpired)
                    self.assertIn("timed out", str(error))

    def test_a_row_launched_as_its_limit_ran_out_is_ended_with_no_wait(self) -> None:
        # sol r15 1: no check can be one act with the launch (a thread can be held inside the OS call itself). So the limit
        # holds after it: a launch that ends late is given no wait, and its tree is ended. Swept: limit x how late it ends.
        for limit, late in itertools.product((0.001, 5, 120), (0, 0.001, 1, 30)):
            now, waits, ended = [0.0], [], []

            class Popen:
                pid, returncode = 0, None

                def __init__(self, args, **_options):
                    self.args, now[0] = args, limit + late

                def communicate(self, input=None, timeout=None):
                    waits.append(timeout)
                    raise subprocess.TimeoutExpired(self.args, timeout)

            with self.subTest(limit=limit, late=late), mock.patch.object(subprocess, "Popen", Popen), \
                    mock.patch(f"{__name__}._row_job", lambda _proc: None), \
                    mock.patch(f"{__name__}._end_row_tree", lambda proc, _job: ended.append(proc.args) or ""), \
                    mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])):
                _proc, error = _settled(lambda: _pwsh("x", timeout=limit))
                self.assertEqual((waits, len(ended), type(error)), ([0], 1, _RowTimeout))

    def test_an_interrupted_wait_stops_the_group_before_the_row_is_reaped(self) -> None:
        # sol r15 2: communicate() reaps an ended leader as a KeyboardInterrupt leaves it, and a reaped row's group is
        # never signalled, so a child that held the pipes ran on. The communicate() here is CPython's own.
        # adversary A3 on 89638a11: one that lands as the leader is waited for, its status not yet stored, is held: no
        # look afterwards can tell that the number is still the row's, so its group is left alone.
        for where in ("while the output is read", "before the wait", "as the leader is waited for"):
            stopped = []

            class Popen(subprocess.Popen):
                def __init__(self, args, **_options):   # no process: only what communicate() itself reads
                    self.args, self.pid, self.returncode, self.stdin = args, 4242, None, None
                    self.stdout, self.stderr = object(), object()
                    self._child_created, self._communication_started, self.cut = False, False, False

                def _communicate(self, input, endtime, orig_timeout):
                    if where == "while the output is read" and not self.cut:
                        self.cut = True
                        signal.raise_signal(signal.SIGINT)
                    return "", ""

                def _wait(self, timeout):
                    if where == "as the leader is waited for" and not self.cut:
                        self.cut = True
                        signal.raise_signal(signal.SIGINT)   # reaped, and the status not yet stored
                    self.returncode = 0   # the leader has ended; a child of its own still holds the pipes
                    return 0

            def job(_proc):
                if where == "before the wait":
                    signal.raise_signal(signal.SIGINT)

            before = signal.signal(signal.SIGINT, signal.default_int_handler)
            try:
                with self.subTest(where), mock.patch.object(subprocess, "Popen", Popen), \
                        mock.patch(f"{__name__}._row_job", job), \
                        mock.patch(f"{__name__}.os", SimpleNamespace(name="posix")), \
                        mock.patch.object(doctrine_outbox, "_kill_route_tree",
                                          lambda proc, _job: stopped.append(proc.returncode)):
                    with self.assertRaises(KeyboardInterrupt) as caught:
                        _run(["x"], timeout=5)
                    expected = [] if where == "as the leader is waited for" else [None]
                    self.assertEqual((stopped, type(caught.exception)), (expected, KeyboardInterrupt))
            finally:
                signal.signal(signal.SIGINT, before)

    def test_a_batch_interrupted_anywhere_starts_no_queued_row(self) -> None:
        # sol r15 3: a worker that finished its row before the queue was cancelled took the next one. Swept over where the
        # interrupt lands; the running row is always let go just before anything is cancelled.
        for interrupted_at in ("submit 1", "submit 3", "submit 5", "the first result", "the first result, then a cancel",
                               "a Ctrl+C in the first result"):
            started, submitted, began, release = [], [], threading.Event(), threading.Event()

            class Pool(ThreadPoolExecutor):
                def submit(self, fn, /, *args):
                    submitted.append(super().submit(fn, *args))
                    began.wait(30)
                    if interrupted_at == f"submit {len(submitted)}":
                        raise KeyboardInterrupt
                    if interrupted_at.startswith("the first result") and len(submitted) == 1:
                        def interrupted(timeout=None):
                            raise KeyboardInterrupt
                        submitted[0].result = interrupted
                    if interrupted_at.endswith("cancel") and len(submitted) == 1:
                        # adversary A1 on 0ffa99c0: map() cancelled the interrupted future on its way out, before the
                        # mark was set, and the running row could end there.
                        def cancel():
                            release.set()
                            wait_all(submitted, timeout=30)
                            return False
                        submitted[0].cancel = cancel
                    if interrupted_at == "a Ctrl+C in the first result" and len(submitted) == 1:
                        def cut(timeout=None):
                            # adversary A1 on 89638a11: the running row ends while the interrupt unwinds the wait.
                            try:
                                signal.raise_signal(signal.SIGINT)
                            finally:
                                release.set()
                                wait_all(submitted, timeout=30)
                        submitted[0].result = cut
                    return submitted[-1]

                def shutdown(self, wait=True, *, cancel_futures=False):
                    if cancel_futures:   # the worker goes on before anything is cancelled
                        release.set()
                        wait_all(submitted, timeout=30)
                    super().shutdown(wait=wait, cancel_futures=cancel_futures)

            def row(index: int):
                return lambda: started.append(index) or began.set() or release.wait(30)

            before = signal.signal(signal.SIGINT, signal.default_int_handler)
            try:
                with self.subTest(interrupted_at), mock.patch(f"{__name__}.ThreadPoolExecutor", Pool), \
                        mock.patch(f"{__name__}._ROW_WORKERS", 1):
                    with self.assertRaises(KeyboardInterrupt):
                        _each_row([row(index) for index in range(5)])
                    self.assertEqual(started, [0])
            finally:
                signal.signal(signal.SIGINT, before)

    def test_a_report_that_gave_up_on_the_pipes_is_not_judged_by_a_late_mark(self) -> None:
        # sol r15 5: every attempt looked at the mark after the child had run out, though each report had come before, and
        # three such looks were called a report that waited. The report itself orders them: its drain gave up on the pipes,
        # so it did not wait for what held them. Swept: the drain gives up or not x the attempts whose look shows the mark x
        # the first attempt whose row starts its child.
        def unended(gives_up: bool) -> str:   # what the real clean-up writes
            def drain(timeout):
                if gives_up:
                    raise subprocess.TimeoutExpired("pwsh", timeout)
                return "", ""

            proc = SimpleNamespace(pid=4242, returncode=0, wait=lambda timeout: 0, communicate=drain)
            with mock.patch(f"{__name__}.os", SimpleNamespace(name="posix")):
                return _end_row_tree(proc, None)

        marked = [frozenset(chosen) for count in (0, 1, 2, 3) for chosen in itertools.combinations((1, 2, 3), count)]
        wrong = []
        for gives_up, marks, starts in itertools.product((True, False), marked, (1, 2, 3, None)):
            report, attempts = unended(gives_up), []

            def stand_in(script: str, *, timeout: float) -> subprocess.CompletedProcess:
                if script == "1":
                    return subprocess.CompletedProcess([], 0, "1\n", "")
                attempts.append(timeout)
                if starts is not None and len(attempts) >= starts:
                    record = Path(_record_of(script))
                    record.write_text("1", encoding="utf-8")
                    if len(attempts) in marks:
                        record.with_suffix(".ran-out").write_text("", encoding="utf-8")
                raise _RowTimeout("pwsh", timeout, _ROW_CLEANUP_S, report)

            result = unittest.TestResult()
            with mock.patch(f"{__name__}._pwsh", stand_in):
                type(self)("test_a_timed_out_row_is_not_held_open_by_a_child_it_started").run(result)
            unmarked = starts is not None and any(attempt not in marks for attempt in range(starts, 4))
            if result.wasSuccessful() != (starts is not None and (gives_up or unmarked)):
                wrong.append((gives_up, sorted(marks), starts, result.wasSuccessful()))
        self.assertEqual(wrong[:3], [])

    def test_a_process_name_that_is_not_utf_8_does_not_stop_the_identity_check(self) -> None:
        # sol r15 hardening: /proc/<pid>/stat carries a process's name in whatever bytes it was given.
        class Stat:
            def __init__(self, *_parts):
                pass

            def read_text(self, encoding="utf-8", errors="strict"):
                return (b"7 (\xff\xfe) S " + b"0 " * 18 + b"2 0").decode(encoding, errors)

        with mock.patch(f"{__name__}.Path", Stat), mock.patch(f"{__name__}.os", SimpleNamespace(name="posix")):
            self.assertTrue(_gone_within(7, 30, "1"))

    def test_a_verdict_with_a_constant_json_does_not_have_is_refused(self) -> None:
        # sol r15 hardening: json.loads reads NaN and Infinity, which are no JSON, in any field.
        for constant in ("NaN", "Infinity", "-Infinity"):
            with self.subTest(constant), self.assertRaises(AssertionError):
                _json_once(f'{{"invalid": false, "failures": [], "extra": {constant}}}')

    def test_a_session_variable_is_refused_unless_it_is_a_plain_value(self) -> None:
        # sol r15 4: $PWD.Drive.Free reads the disk through a property, so a verdict could differ for one and the same
        # line. Swept over every variable a session starts with: a mutant gate reads a member of each.
        plain = {"true", "false", "null", "args", "input", "ErrorActionPreference", "IsCoreCLR", "IsLinux", "IsMacOS",
                 "IsWindows", "PSCommandPath", "PSScriptRoot"}
        proc = _pwsh("@([powershell]::Create().AddScript('(Get-Variable).Name').Invoke()) -join [char]10")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        names = [name for name in proc.stdout.split() if re.fullmatch(r"[A-Za-z_]\w*", name)]
        self.assertTrue({"PWD", "MyInvocation", "PSStyle", "true"} <= set(names), names)
        source = GATE.read_text(encoding="utf-8")
        verdict = "\n    $failures = @()\n    $paceRule = 'native'; $conformPlaybackFps"
        self.assertEqual(source.count(verdict), 1)
        reads = {name: f"$null = ${name}.Length" for name in names}
        reads["a scope-qualified name"] = "$null = $global:PWD.Drive.Used"
        reads["the reviewer's row"] = "if ($PWD.Drive.Free -lt 32212254720) { return }"
        gates = [self.tmp_gate(source.replace(verdict, f"\n    {read}{verdict}")) for read in reads.values()]
        for name, report in zip(reads, self._shared_state_reports(gates), strict=True):
            with self.subTest(name):
                self.assertEqual(not report["refused"], name in plain, report["refused"])

    def test_the_wait_is_measured_after_a_held_ctrl_c_has_been_delivered(self) -> None:
        # adversary A3 on 0ffa99c0: the time left was worked out before a held Ctrl+C was delivered, so a handler that
        # returned late gave the row a wait it no longer had. Swept: limit x when that handler returns.
        for limit, returns in itertools.product((1, 5, 120), (0.75, 1, 3, 130)):
            now, waits = [0.0], []

            class Popen:
                pid, returncode = 0, None

                def __init__(self, args, **_options):
                    self.args = args

                def communicate(self, input=None, timeout=None):
                    waits.append(timeout)
                    return "", ""

            def job(_proc):
                signal.raise_signal(signal.SIGINT)   # held: the row is being set up

            def handler(_number, _frame):
                now[0] = returns

            before = signal.signal(signal.SIGINT, handler)
            try:
                with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", job), \
                        mock.patch(f"{__name__}._end_row_tree", lambda _proc, _job: ""), \
                        mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])):
                    _proc, error = _settled(lambda: _pwsh("x", timeout=limit))
            finally:
                signal.signal(signal.SIGINT, before)
            with self.subTest(limit=limit, returns=returns):
                self.assertEqual((waits[0], error is None), (max(0, limit - returns), returns <= limit))

    def test_a_handler_that_returns_cannot_stretch_the_wait(self) -> None:
        # adversary A2 on 89638a11: a Ctrl+C after the time left was read, and before communicate() made its deadline of
        # it, ran a handler that returned late, and the wait ended that much past the row's limit.
        for limit, returns in itertools.product((1, 5, 120), (0.5, 6, 130)):
            now, deadlines, handled = [0.0], [], []

            class Popen:
                pid, returncode = 0, None

                def __init__(self, args, **_options):
                    self.args = args

                def communicate(self, input=None, timeout=None):
                    signal.raise_signal(signal.SIGINT)
                    deadlines.append(now[0] + timeout)
                    return "", ""

            def handler(_number, _frame):
                handled.append(True)
                now[0] += returns

            before = signal.signal(signal.SIGINT, handler)
            try:
                with mock.patch.object(subprocess, "Popen", Popen), mock.patch(f"{__name__}._row_job", lambda _p: None), \
                        mock.patch(f"{__name__}._end_row_tree", lambda _proc, _job: ""), \
                        mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])):
                    _settled(lambda: _pwsh("x", timeout=limit))
            finally:
                signal.signal(signal.SIGINT, before)
            with self.subTest(limit=limit, returns=returns):
                self.assertEqual((deadlines, handled), ([limit], [True]))

    def test_a_row_is_not_charged_for_the_exception_its_caller_is_handling(self) -> None:
        # adversary A6 on 0ffa99c0: run inside an `except`, a passing row was failed for the caller's exception.
        class Passing(_RowCase):
            def runTest(self) -> None:
                pass

        result = unittest.TestResult()
        try:
            raise ValueError("the caller's")
        except ValueError:
            Passing().run(result)
        self.assertTrue(result.wasSuccessful(), result.failures)

    def test_a_row_that_failed_is_not_taken_for_a_healthy_one(self) -> None:
        # adversary A7 on 8cfb81d7: the control beside the held row, and the two late-output rows, were judged on what
        # they printed and not on how they ended.
        for method, printed in (("test_a_timed_out_row_is_not_held_open_by_a_child_it_started", "1\n"),
                                ("test_output_a_child_writes_after_the_row_exits_is_still_read", "first\n7\n"),
                                ("test_the_late_output_comes_after_the_row_has_really_ended", "first\nlast\n7\n")):
            for code in (0, 1):
                def stand_in(script: str, *, timeout: float) -> subprocess.CompletedProcess:
                    if "[IO.File]::Move(" in script:
                        Path(_record_of(script)).write_text("1", encoding="utf-8")
                        raise subprocess.TimeoutExpired("pwsh", timeout)
                    return subprocess.CompletedProcess([], code, printed, "")

                result = unittest.TestResult()
                with mock.patch(f"{__name__}._pwsh", stand_in):
                    type(self)(method).run(result)
                with self.subTest(method, code=code):
                    self.assertEqual(result.wasSuccessful(), code == 0, (result.errors + result.failures)[:2])

    def test_the_named_clean_up_limit_leaves_out_the_time_the_thread_is_not_run(self) -> None:
        # adversary A3 on 8cfb81d7: a thread that is off the processor before the tree stop still leaves taskkill its whole
        # 30 s, so the clean-up outlasts the named number. Swept: host x the pause x how long the tree stop takes.
        stop_tree = doctrine_outbox._kill_route_tree
        for name, (host, _clean_up) in self._stand_in_hosts().items():
            over, unsaid = [], []
            for pause, stop in itertools.product((0, 9.999, 10, 10.001, 11, 120), (0, 30, float("inf"))):
                with self._stand_in_row(*host) as run:
                    clock = sys.modules[__name__].time

                    def late(proc, job, pause=pause):
                        run.now[0] += pause
                        stop_tree(proc, job)

                    with mock.patch.object(doctrine_outbox, "_kill_route_tree", late):
                        _settled_at, error = run(5, float("inf"), 0, stop, 0, 0)
                        named = float(re.search(r"at most (\d+) s", str(error))[1])
                        if clock.monotonic() - 5 - pause > named + 1e-6:
                            over.append((pause, stop))
                        if "the time this thread is not run" not in str(error):
                            unsaid.append((pause, stop))
            with self.subTest(name):
                self.assertEqual((over[:3], unsaid[:3]), ([], []))

    def test_an_error_that_is_not_a_time_out_says_what_its_clean_up_cannot_prove(self) -> None:
        # sol r13 6: a row whose output cannot be decoded has been reaped, so on POSIX its group is not signalled, and
        # the caller got the decode error alone. Swept: host x reaped or not x the error x the tree stop fails or not.
        errors = (UnicodeDecodeError("utf-8", b"\xff", 0, 1, "invalid start byte"), MemoryError(), KeyboardInterrupt())
        for host, reaped, thrown, stops in itertools.product(("posix", "nt"), (True, False), errors, (True, False)):
            thrown.__traceback__, thrown.__notes__ = None, []

            class Popen:
                pid, returncode = 4242, None

                def __init__(self, args, **_options):
                    self.args, self.calls = args, 0

                def communicate(self, input=None, timeout=None):
                    self.calls += 1
                    if self.calls > 1:
                        return "", ""
                    self.returncode = 0 if reaped else None
                    raise thrown

                def wait(self, timeout=None):
                    return 0

            def stop(_proc, _job):
                if not stops:
                    raise PermissionError("access denied")

            with self.subTest(host=host, reaped=reaped, thrown=type(thrown).__name__, stops=stops), \
                    mock.patch.object(subprocess, "Popen", Popen), \
                    mock.patch(f"{__name__}.os", SimpleNamespace(name=host)), \
                    mock.patch(f"{__name__}._row_job", lambda _proc: None), \
                    mock.patch.object(doctrine_outbox, "_kill_route_tree", stop):
                with self.assertRaises(type(thrown)) as caught:
                    _run(["x"], timeout=5)
                self.assertIs(caught.exception, thrown)   # the failure itself is kept
                note = " ".join(getattr(thrown, "__notes__", []))
                signalled = not (host == "posix" and reaped)
                self.assertIn("clean-up not confirmed", note)
                self.assertIn("NOT ended" if signalled and not stops else "may still run", note)

    def test_a_timed_out_row_leaves_no_process_behind(self) -> None:
        # sol r3 B1: the time-out killed only the row's own pwsh, and a child it had started lived on. Both shapes: the
        # row still waits for its child, and the row has exited while the child holds its pipes.
        tmp = tempfile.TemporaryDirectory(prefix="gate-tree-")
        self.addCleanup(tmp.cleanup)
        # sol r7: where Windows refuses a row its Job Object, the tree stop has only taskkill, which cannot reach the child
        # of a row that has exited. Such a row has to say so, and the child is then let go here. Only that row's own
        # refusal excuses it: a helper that stopped asking for a row's job still fails.
        # A row has to have started its child before its limit cuts it. A slow machine that had not is given the longer
        # limits in turn, up to the most a row may have; only a run with both children started is judged.
        for attempt, limit in enumerate((15, 60, _ROW_LIMIT_S), start=1):
            rows = {}
            for name, tail in (("the row waits for its child", f"; Start-Sleep -Seconds {_OWN_END_S}"),
                               ("the row has exited", "")):
                pidfile = Path(tmp.name) / f"attempt-{attempt}-{len(rows)}.pid"
                self.addCleanup(_let_go, pidfile)   # whatever this test finds, its children do not outlive it
                rows[name] = (pidfile, _child_row(pidfile, _OWN_END_S, tail))
            settled = _pwsh_each([script for _pidfile, script in rows.values()], timeout=limit)
            if all(pidfile.is_file() and pidfile.read_text(encoding="utf-8") for pidfile, _script in rows.values()):
                break
        for (name, (pidfile, _script)), (_proc, error) in zip(rows.items(), settled, strict=True):
            with self.subTest(name):
                self.assertIsInstance(error, subprocess.TimeoutExpired, (_proc, error))
                pid = int(pidfile.read_text(encoding="utf-8"))
                # Read from the report's field: its text holds the whole command, and so any path (sol r11 1).
                excused = bool(error.unended) and error.job_refused
                if excused:
                    _let_go(pidfile)
                else:
                    self.assertEqual(error.unended, "", str(error))
                self.assertTrue(_gone_within(pid, 30, _born_record(pidfile)), f"the row's child {pid} outlived the row")
                if not excused:   # an excused child is not claimed ended by the stop: how it ended shows nothing
                    self.assertFalse(pidfile.with_suffix(".ran-out").exists(), f"the row's child {pid} ended by itself")

    @requires_windows
    def test_the_tree_fixture_holds_when_windows_refuses_a_job(self) -> None:
        # sol r7: without a job, taskkill cannot reach the child of a row that has exited, so the fixture above failed
        # and left its child running. Real processes; only the job is refused.
        seen, gone = [], _gone_within

        def refused(_pid):
            raise OSError("job refused")

        def watched(pid: int, seconds: float, born: str = "") -> bool:
            seen.append(pid)
            return gone(pid, seconds, born)

        result = unittest.TestResult()
        with mock.patch.object(doctrine_outbox, "_WinJob", refused), mock.patch(f"{__name__}._gone_within", watched):
            type(self)("test_a_timed_out_row_leaves_no_process_behind").run(result)
        reported = "\n".join(text for _test, text in result.failures + result.errors)
        self.assertTrue(result.wasSuccessful() and not result.skipped, reported)
        self.assertEqual(len(set(seen)), 2, seen)

        # The other way round: a row with no job and no refusal of its own is a fault in the helper, also when the row
        # beside it was refused. The fixture must still fail on it, and must still end the child it started.
        ended, end, ask = [], _let_go, _row_job

        def watched_end(record: Path) -> None:
            end(record)   # first: a record that cannot be read must not keep the child
            if record.is_file():
                ended.append(int(record.read_text(encoding="utf-8")))

        def only_the_waiting_row_asks(proc):
            # its tail, not anywhere in the script: a temporary folder may be spelled like it (sol r11 1, the class)
            return ask(proc) if proc.args[-1].endswith(f"; Start-Sleep -Seconds {_OWN_END_S}") else None

        result, reports, each = unittest.TestResult(), [], _pwsh_each

        def watched_each(scripts: list[str], *, timeout: float) -> list[tuple]:
            settled = each(scripts, timeout=timeout)
            reports.extend(error for _value, error in settled)
            return settled

        with mock.patch.object(doctrine_outbox, "_WinJob", refused), mock.patch(f"{__name__}._let_go", watched_end), \
                mock.patch(f"{__name__}._row_job", only_the_waiting_row_asks), \
                mock.patch(f"{__name__}._pwsh_each", watched_each):
            type(self)("test_a_timed_out_row_leaves_no_process_behind").run(result)
        # Read from the reports' fields: the failure text holds each command, and so any path (adversary A4 on d9f8c283).
        self.assertTrue(result.failures, result.errors)
        self.assertIn(True, [isinstance(report, _RowTimeout) and bool(report.unended) and not report.job_refused
                             for report in reports], reports)
        self.assertGreaterEqual(len(set(ended)), 2, ended)   # a slow machine's retry starts more
        for pid in set(ended):
            self.assertTrue(gone(pid, 30), f"the child {pid} outlived a failed run of the fixture")

    def test_the_fixture_child_waits_until_it_is_let_go_and_no_longer(self) -> None:
        # The timing sweep of the fixture child's wait: when it is let go x how long it may wait, in one pwsh on a
        # stand-in Start-Sleep that advances a clock. No real sleep.
        tmp = tempfile.TemporaryDirectory(prefix="gate-wait-")
        self.addCleanup(tmp.cleanup)
        alive = Path(tmp.name) / "child.run"
        # by_stop: how it is let go, by the flag's delete (0) or by the stop file, which needs no delete (1).
        cases = [(seconds, release, by_stop) for seconds, step in ((1, 50), (2, 50), (60, 997))
                 for release in [*range(0, seconds * 1000 + 301, step), 10**9] for by_stop in (0, 1)]
        waits = "; ".join(f"$wait{seconds} = {{ {_child_wait(alive, seconds)} }}" for seconds in (1, 2, 60))
        runs = ",".join(f"@({seconds},{release},{by_stop})" for seconds, release, by_stop in cases)
        script = (
            f"{waits}; $alive = {_q(alive)}; $stop = {_q(alive.with_suffix('.stop'))}; "
            "function Exit-Wait { if ($script:by) { [IO.File]::WriteAllText($stop, '') } "
            "else { [IO.File]::Delete($alive) } }; "
            "function Start-Sleep { param([int]$Milliseconds) $script:now += $Milliseconds; "
            "if ($script:now -ge $script:release) { Exit-Wait } }; "
            f"foreach ($case in @({runs})) {{ $seconds, $release, $script:by = $case; $script:now = 0; "
            "$script:release = $release; [IO.File]::Delete($stop); [IO.File]::WriteAllText($alive, ''); "
            "if ($release -le 0) { Exit-Wait }; [IO.File]::Delete($ran); "
            "& (Get-Variable \"wait$seconds\" -ValueOnly); "
            "[Console]::Out.WriteLine(\"$($script:now):$([int][IO.File]::Exists($ran))\") }")
        proc = _pwsh(f"$ran = {_q(alive.with_suffix('.ran-out'))}; {script}")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        # and it marks that it ran out its own time exactly when nothing let it go before its last sleep
        expected = [f"{min(math.ceil(release / 100) * 100, seconds * 1000)}:{int(math.ceil(release / 100) >= seconds * 10)}"
                    for seconds, release, _by_stop in cases]
        self.assertEqual(proc.stdout.split(), expected)

    def test_the_time_out_says_what_its_clean_up_bound_leaves_out(self) -> None:
        # adversary A3 on 2bab308e: starting a process and the OS calls that end it have no limit here, so a row can
        # settle after "limit + clean-up". Swept over each of those on a stand-in clock: the time is within the limit
        # (or the start, if longer) + the clean-up + the unlimited calls, and the message names what it leaves out.
        clock = []

        class Popen:
            pid = 0

            def __init__(self, args, **_options):
                clock.append(float(args[-1]))
                self.args, self.returncode, self.stdout, self.stderr = args, None, object(), object()   # not reaped
                self.timed_out = False

            def communicate(self, input=None, timeout=None):
                assert timeout is not None, "a drain with no limit"
                if self.timed_out:
                    return "", ""
                self.timed_out = True
                clock.append(timeout)
                raise subprocess.TimeoutExpired(self.args, timeout)

            def poll(self):
                return 0

            def wait(self, timeout=None):
                return 0

            def kill(self):
                pass

        for job, assign in itertools.product((True, False), (0, 25)):   # adversary A3 on f73c1d27: the job is made too
            for start in (0, 1, 13):
                for end in (0, 2):
                    for count in (0, 9, 100):
                        for limit in (0.001, 5, 120):
                            class Job:
                                def kill_and_wait(self, timeout):
                                    clock.extend((end, min(count, timeout)))
                                    return 0

                                def close(self):
                                    pass

                            clock.clear()
                            with mock.patch.object(subprocess, "Popen", Popen), \
                                    mock.patch(f"{__name__}._row_job",
                                               lambda _proc: clock.append(assign) or (Job() if job else None)), \
                                    mock.patch.object(doctrine_outbox, "_kill_route_tree",
                                                      lambda _proc, held: held and held.kill_and_wait(10)), \
                                    mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: sum(clock))):
                                _proc, error = _settled(lambda: _pwsh(str(start), timeout=limit))
                            inputs = (job, assign, start, end, count, limit)
                            self.assertIsInstance(error, subprocess.TimeoutExpired, (inputs, error))
                            self.assertLessEqual(sum(clock), max(limit, start + assign) + _ROW_CLEANUP_S + end + 1e-9,
                                                 inputs)
                            self.assertIn("not counting the OS calls that start a process, put it in its job or end it",
                                          str(error), inputs)
                            self.assertIn("decoding what it wrote", str(error), inputs)   # sol r11 hardening 2

    def test_the_reads_and_waits_on_nothing_check_reads_the_statement_too(self) -> None:
        # adversary A4 on 2bab308e: the check read only the gate's functions, so a statement that read a shared file
        # before calling one passed.
        statement = _verdict_statement(_summary_line(), 24, require_window_stop=True)
        for added in ("if (Test-Path -LiteralPath fixture.ready) { Start-Sleep -Seconds 5 }; ",
                      "'x' > fixture.ready; ", "[Threading.Thread]::Sleep(5000); ",
                      "$null = [IO.File]::ReadAllText('fixture.ready'); ",
                      # adversary A2 on f73c1d27: a called block the statement binds again, as the gate file may not.
                      "$probe = { $false }; foreach ($probe in @('Test-Path')) { }; "
                      "$null = & $probe -LiteralPath fixture.ready; "):
            with self.subTest(added):
                (report,) = self._shared_state_reports([GATE], added + statement)
                self.assertTrue(report["refused"], f"a statement with '{added}' passed the check")

    def test_a_tree_that_cannot_be_ended_fails_the_row_and_says_so(self) -> None:
        # sol r3 B1: a kill that raised replaced the time-out, and the wait after it had no limit. No process runs here.
        from tools.coordination import doctrine_outbox
        drains = []

        class Popen:
            pid = 0

            def __init__(self, args, **_options):
                self.args, self.returncode, self.stdout, self.stderr = args, None, object(), object()

            def communicate(self, input=None, timeout=None):
                assert timeout is not None, "a drain with no limit"
                if drains and drains.pop(0):
                    return "", ""
                raise subprocess.TimeoutExpired(self.args, timeout)

            def poll(self):
                return None

            def wait(self, timeout=None):
                assert timeout is not None, "a wait with no limit"
                return 0

            def kill(self):
                raise PermissionError("access denied")

        def refused(_proc, _job):
            raise PermissionError("access denied")

        def no_job(_pid):
            raise OSError("no job object")

        cases = (  # (name, the tree stop, what each drain of the row's pipes does: the row's own, then the clean-up's)
            ("the kill raises", refused, [False, True], "PermissionError"),
            ("the pipes stay held", lambda _proc, _job: None, [False, False], "TimeoutExpired"),
            ("the tree ends", lambda _proc, _job: None, [False, True], None),
        )
        for name, stop, answers, said in cases:
            with self.subTest(name), mock.patch.object(subprocess, "Popen", Popen), \
                    mock.patch.object(doctrine_outbox, "_WinJob", no_job), \
                    mock.patch.object(doctrine_outbox, "_kill_route_tree", stop):
                drains[:] = answers
                with self.assertRaises(subprocess.TimeoutExpired) as caught:
                    _pwsh("x", timeout=5)
                self.assertEqual(caught.exception.timeout, 5)
                for text in (str(caught.exception), repr(caught.exception)):
                    if said is None:
                        self.assertNotIn("NOT ended", text)
                    else:
                        self.assertIn("NOT ended", text)
                        self.assertIn(said, text)

    def test_the_row_clean_up_stays_within_its_own_limit(self) -> None:
        # The timing sweep: row limit x row duration x child lifetime x how long the pipes stay held after the tree
        # stop, on a clock the stand-in advances. No process and no sleep.
        from tools.coordination import doctrine_outbox
        clock = []

        class Popen:
            pid = 0

            def __init__(self, args, **_options):
                takes, held, release = (float(part) for part in args[-1].split())
                self.args, self.returncode, self.stdout, self.stderr = args, None, object(), object()   # not reaped
                self.left, self.release, self.stopped = max(takes, held), release, False

            def communicate(self, input=None, timeout=None):
                assert timeout is not None, "a drain with no limit"
                needs = self.release if self.stopped else self.left
                clock.append(min(needs, timeout))
                if needs > timeout:
                    raise subprocess.TimeoutExpired(self.args, timeout)
                return "", ""

            def poll(self):
                return 0

            def wait(self, timeout=None):
                assert timeout is not None, "a wait with no limit"
                return 0

            def kill(self):
                pass

        def no_job(_pid):
            raise OSError("no job object")

        def stop(proc, _job):
            proc.stopped = True

        seconds = [0, 0.001, 4.999, 5, 5.001, 30, 119.999, 120, 120.001, 130, 3600]
        releases = [0, 0.001, 9.999, 10, 10.001, 130, float("inf")]
        with mock.patch.object(subprocess, "Popen", Popen), mock.patch.object(doctrine_outbox, "_WinJob", no_job), \
                mock.patch.object(doctrine_outbox, "_kill_route_tree", stop), \
                mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: sum(clock))):
            for limit in (0.001, 5, 119.999, 120):
                for takes in seconds:
                    for held in seconds:
                        for release in releases:
                            clock.clear()
                            _proc, error = _settled(lambda: _pwsh(f"{takes} {held} {release}", timeout=limit))
                            ends = max(takes, held)
                            inputs = (limit, takes, held, release)
                            if ends <= limit:
                                self.assertEqual((clock, error), ([ends], None), inputs)
                                continue
                            self.assertIsInstance(error, subprocess.TimeoutExpired, inputs)
                            self.assertEqual(clock, [limit, min(release, _ROW_CLEANUP_S)], inputs)
                            self.assertEqual("NOT ended" in str(error), release > _ROW_CLEANUP_S, inputs)

    @contextlib.contextmanager
    def _stand_in_row(self, host: str, job: bool, killpg=None):
        """Yields run(limit, ends, late, stop, reap, drain) -> (the clock when the row settled, its error or None): one _pwsh
        row on a stand-in clock. Its output ends at `ends` and that is seen `late` seconds later; the tree stop, the reap
        and the drain each need that long. taskkill (the tree stop without a job) also needs `launch` to start, and `kill`
        to be ended once its own limit has passed. No process, no sleep; the real _run, clean-up and _kill_route_tree run."""
        now, needs = [0.0], {}

        def takes(step: str, timeout: float) -> bool:
            now[0] += min(needs[step], timeout)
            return needs[step] <= timeout

        class Popen:
            pid, returncode = 4242, None

            def __init__(self, args, **_options):
                self.args, self.step = args, "ends"

            def communicate(self, input=None, timeout=None):
                ended = takes(self.step, timeout)
                if self.step == "ends":
                    now[0] += needs["late"]
                self.step = "drain"
                if not ended:
                    raise subprocess.TimeoutExpired(self.args, timeout)
                self.returncode = 0   # reaped once its output has ended
                return "", ""

            def wait(self, timeout=None):
                if not takes("reap", timeout):
                    raise subprocess.TimeoutExpired(self.args, timeout)
                return 0

            def kill(self):
                pass

        class Job:
            def __init__(self, _pid):
                if not job:
                    raise OSError("no job object")

            def kill_and_wait(self, timeout):
                return 0 if takes("stop", timeout) else 1   # 0: no process is active IN THE JOB

            def close(self):
                pass

        def taskkill(args, **options):
            now[0] += needs["launch"]   # subprocess.run starts the clock of its timeout only once the process runs
            if not takes("stop", options["timeout"]):
                now[0] += needs["kill"]   # and after the timeout it kills and reads the process with no limit
                raise subprocess.TimeoutExpired(args, options["timeout"])
            return subprocess.CompletedProcess(args, 0)

        def run(limit, ends, late=0, stop=0, reap=0, drain=0, launch=0, kill=0):
            now[0] = 0.0
            needs.update(ends=ends, late=late, stop=stop, reap=reap, drain=drain, launch=launch, kill=kill)
            _proc, error = _settled(lambda: _pwsh("x", timeout=limit))
            return now[0], error

        run.now = now   # a test may move the clock itself
        system = SimpleNamespace(name=host, killpg=killpg or (lambda _pid, _signal: None))
        with mock.patch.object(subprocess, "Popen", Popen), mock.patch.object(subprocess, "run", taskkill), \
                mock.patch(f"{__name__}.os", system), mock.patch.object(doctrine_outbox, "os", system), \
                mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])), \
                mock.patch.object(doctrine_outbox.signal, "SIGKILL", 9, create=True), \
                mock.patch.object(doctrine_outbox, "_WinJob", Job):
            yield run

    def _stand_in_hosts(self) -> dict:
        def refused(_pid, _signal):
            raise PermissionError("access denied")
        # name: (_stand_in_row arguments, the one limit over the whole clean-up)
        return {"a job": (("nt", True), 10), "no job": (("nt", False), 40), "a process group": (("posix", False), 10),
                "a group that may not be signalled": (("posix", False, refused), 10)}

    def test_a_time_out_never_says_that_the_whole_tree_ended(self) -> None:
        # sol r4 B1: a child started before the row joined its job, or a killpg that raised, was left behind in silence.
        # In every row here the stop, the reap and the drain all succeed.
        for name, (host, clean_up) in self._stand_in_hosts().items():
            with self.subTest(name), self._stand_in_row(*host) as run:
                _settled_at, error = run(5, float("inf"))
                self.assertIsInstance(error, subprocess.TimeoutExpired)
                for text in (str(error), repr(error)):
                    for said in ("clean-up not confirmed", "after 5 seconds", f"at most {clean_up} s"):
                        self.assertIn(said, text)

    def test_a_late_result_gets_the_tree_stop_and_carries_its_refusal(self) -> None:
        # adversary A1 on f73c1d27: a result seen after the limit raised the time-out with no tree stop, so a child that
        # had let go of the pipes lived on where no job held it, and the time-out did not say the job was refused.
        clock, stopped = [0.0], []

        class Popen:
            pid = 0

            def __init__(self, args, **_options):
                self.args, self.returncode, self.stdout, self.stderr = args, 0, object(), object()

            def communicate(self, input=None, timeout=None):
                clock[0] = 5.01
                return "", ""

            def wait(self, timeout=None):
                return 0

        def no_job(_pid):
            raise OSError("job refused")

        with mock.patch.object(subprocess, "Popen", Popen), mock.patch.object(doctrine_outbox, "_WinJob", no_job), \
                mock.patch.object(doctrine_outbox, "_kill_route_tree", lambda proc, _job: stopped.append(proc)), \
                mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: clock[0])):
            _proc, error = _settled(lambda: _pwsh("x", timeout=5))
        self.assertIsInstance(error, subprocess.TimeoutExpired, error)
        # A late result has been reaped: on POSIX its number is no longer its own, so nothing is signalled there.
        self.assertEqual((len(stopped), error.job_refused), (int(os.name == "nt"), os.name == "nt"))

    def test_a_late_result_is_a_time_out_and_the_clean_up_has_one_limit(self) -> None:
        # sol r4 B2, swept: a result first seen after the limit is a time-out, and a hung row settles by its limit plus ONE
        # clean-up limit, not one each for the stop, the reap and the drain.
        forever = float("inf")
        waits = (0, 4, 10, 30, forever)
        for name, (host, clean_up) in self._stand_in_hosts().items():
            late_passed, too_long, passed = [], [], 0
            with self._stand_in_row(*host) as run:
                for limit in (0.001, 5, 119.999, 120):
                    for ends in (0, limit / 2, limit, limit + 0.001, forever):
                        for late in (0, 0.001, 0.1, 30):
                            for steps in itertools.product(waits, repeat=3):
                                settled_at, error = run(limit, ends, late, *steps)
                                inputs = (limit, ends, late, *steps)
                                passed += error is None
                                if (error is None) != (ends + late <= limit):
                                    late_passed.append(inputs)
                                if settled_at > min(ends, limit) + late + (clean_up if ends + late > limit else 0) + 1e-6:
                                    too_long.append((settled_at, *inputs))
            with self.subTest(name, check="a late result"):
                self.assertEqual((late_passed[:3], passed > 0), ([], True))
            with self.subTest(name, check="one clean-up limit"):
                self.assertEqual(too_long[:3], [])

    def test_the_named_clean_up_limit_holds_however_long_taskkill_takes_to_start(self) -> None:
        # sol r6 B2, swept: starting taskkill, and ending one that overruns, are outside every limit here, so the time-out
        # has to say so wherever taskkill is the tree stop; the number it names holds for the rest of the clean-up.
        forever = float("inf")
        for name, (host, _clean_up) in self._stand_in_hosts().items():
            over, told = [], set()
            with self._stand_in_row(*host) as run:
                for launch, kill in itertools.product((0, 1, 10, 10.001, 11, 30, 120), (0, 0.5, 30)):
                    for stop, reap, drain in itertools.product((0, 4, 10, 30, forever), repeat=3):
                        settled_at, error = run(5, forever, 0, stop, reap, drain, launch=launch, kill=kill)
                        says = "starting taskkill" in str(error)
                        told.add(says)
                        named = float(re.search(r"at most (\d+) s", str(error))[1])
                        outside = launch + (kill if stop > 30 else 0) if says else 0
                        if settled_at - 5 - outside > named + 1e-6:
                            over.append((settled_at, named, launch, kill, stop, reap, drain))
            with self.subTest(name, check="the named number holds"):
                self.assertEqual(over[:3], [])
            with self.subTest(name, check="what it leaves out is said where taskkill stops the tree"):
                self.assertEqual(told, {name == "no job"})

    def test_a_slow_healthy_control_does_not_decide_the_held_open_row(self) -> None:
        # sol r6 B3, swept on a stand-in clock: how long the healthy control takes to start and answer x when the hung
        # row settles. The control has its own limit, the most a row may have, and only the hung row is timed. The two
        # rows run side by side, so the clock is at the later of them; one worker, so the hung row is read first.
        # sol r10 2: nor does the time the hung row takes to settle, which holds OS calls with no limit; only whether
        # its child ran out its own time does.
        now, wrong = [0.0], []
        for control in (0, 9.999, 10, 10.001, 10.1, 30, 45, 119.999, 120, 120.001):
            # adversary A2 on 38934d5d: a row cut before it started its child shows nothing. `starts` is the first
            # attempt whose row gets that far; None is never.
            # sol r11 3: `ran_out` is when the child ran out its own time: never, only after the hung row's report, while
            # the control was still running, or already there when the report is looked at, on the attempts named.
            # sol r13 4: a look comes after its report, by as long as the worker is off, so a mark seen there on one
            # attempt orders nothing. Only a report that waits for its child shows the mark on every attempt.
            marked = [frozenset(chosen) for count in (1, 2, 3) for chosen in itertools.combinations((1, 2, 3), count)]
            for settles, ran_out, starts in itertools.product(
                    (10, 50.001, 56, 289, 299), (None, "after", *marked), (1, 2, 3, None)):
                attempts, records = [], []

                def stand_in(script: str, *, timeout: float) -> subprocess.CompletedProcess:
                    if script != "1":
                        attempts.append(timeout)
                        now[0] += settles
                        if starts is not None and len(attempts) >= starts:
                            records.append(Path(_record_of(script)))
                            records[-1].write_text("1", encoding="utf-8")
                            if isinstance(ran_out, frozenset) and len(attempts) in ran_out:
                                records[-1].with_suffix(".ran-out").write_text("", encoding="utf-8")
                        raise subprocess.TimeoutExpired("pwsh", timeout)
                    now[0] = max(now[0], min(control, timeout))
                    if ran_out == "after" and records:
                        records[-1].with_suffix(".ran-out").write_text("", encoding="utf-8")
                    if control > timeout:
                        raise subprocess.TimeoutExpired("pwsh", timeout)
                    return subprocess.CompletedProcess([], 0, "1\n", "")

                now[0] = 0.0
                result = unittest.TestResult()
                with mock.patch(f"{__name__}._pwsh", stand_in), mock.patch(f"{__name__}._ROW_WORKERS", 1), \
                        mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])):
                    type(self)("test_a_timed_out_row_is_not_held_open_by_a_child_it_started").run(result)
                unmarked = starts is not None and (not isinstance(ran_out, frozenset)
                                                   or any(attempt not in ran_out for attempt in range(starts, 4)))
                if result.wasSuccessful() != (unmarked and control <= _ROW_LIMIT_S):
                    wrong.append((control, settles, ran_out, starts, result.wasSuccessful()))
        self.assertEqual(wrong[:3], [])

    def test_only_the_children_of_one_attempt_are_judged(self) -> None:
        # sol r4 B4: one attempt left only the first pid file and the next only the second, and the two made one pass.
        # Swept over which file each of the three attempts writes: 64 patterns.
        for pattern in itertools.product((0, 1, 2, 3), repeat=3):
            attempts, judged = [], []

            def each(scripts: list[str], *, timeout: float) -> list[tuple]:
                attempts.append(timeout)
                for index, script in enumerate(scripts):
                    if pattern[len(attempts) - 1] >> index & 1:
                        pidfile = _record_of(script)
                        Path(pidfile).write_text(str(100 * len(attempts) + index), encoding="utf-8")
                return [(None, _RowTimeout("pwsh", timeout, _ROW_CLEANUP_S, "")) for _script in scripts]

            result = unittest.TestResult()
            with mock.patch(f"{__name__}._pwsh_each", each), \
                    mock.patch(f"{__name__}._gone_within", lambda pid, *_seen: judged.append(pid) or True):
                type(self)("test_a_timed_out_row_leaves_no_process_behind").run(result)
            whole = pattern.index(3) + 1 if 3 in pattern else None
            with self.subTest(pattern):
                self.assertEqual(result.wasSuccessful(), whole is not None)
                if whole:
                    self.assertEqual(judged, [100 * whole, 100 * whole + 1])

    def test_the_retry_sweep_holds_under_a_temporary_folder_with_an_apostrophe(self) -> None:
        # sol r9 2: a script doubles the apostrophe of such a folder, and the sweep could not read the path back.
        tmp = tempfile.TemporaryDirectory(prefix="gate-quote-")
        self.addCleanup(tmp.cleanup)
        folder = Path(tmp.name) / "ci's-cache"
        folder.mkdir()
        folders = [folder]
        if os.name != "nt":   # sol r10 1: a Linux temporary folder may hold a line break too
            # sol r11 1: and may spell the very call the record is read from
            for name in ("ci\ncache", "[IO.File]::Move(', ')"):
                folders.append(Path(tmp.name) / name)
                folders[-1].mkdir()
        for folder in folders:
            result = unittest.TestResult()
            with self.subTest(folder=folder.name), mock.patch.object(tempfile, "tempdir", str(folder)):
                type(self)("test_only_the_children_of_one_attempt_are_judged").run(result)
                self.assertTrue(result.wasSuccessful() and not result.skipped, (result.errors + result.failures)[:2])

    def test_a_path_in_a_row_script_reads_back_as_written(self) -> None:
        # sol r9 2, the class: generated folder names over every character that ends a single-quoted PowerShell string.
        # The oracle is the name itself: PowerShell must read the literal as it, and so must _record_of.
        rng = random.Random(10)
        alphabet = "ab .$`&()'\u2018\u2019\u201a\u201b\n\r\t"   # sol r10 1: and the line breaks a Linux path may hold
        names = ["ci's-cache", "ci\ncache", "ci\r\ncache"] + ["".join(rng.choice(alphabet) for _ in range(rng.randint(1, 8))) for _ in range(60)]
        # sol r11 1: names made of the pieces of the call the record is read from
        pieces = ["[IO.File]::Move(", "'", "', '", "')", ", ", "a"]
        names += ["[IO.File]::Move(', ')"] + ["".join(rng.choice(pieces) for _ in range(rng.randint(1, 8))) for _ in range(60)]
        read_back = []
        with mock.patch.object(Path, "write_text", lambda *_args, **_options: 0):
            for name in names:
                record = Path("fixture") / name / "child.pid"
                script, error = _settled(lambda: _record_of(_child_row(record, 1, "")))
                read_back.append((name, error is None and script == str(record)))
        self.assertEqual([name for name, same in read_back if not same][:5], [])
        proc = _pwsh(f"foreach ($name in @({','.join(_q(name) for name in names)})) "
                     "{ [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($name)) }")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual([base64.b64decode(line).decode("utf-8") for line in proc.stdout.split()], names)

    def test_a_child_is_let_go_when_the_test_throws_before_it_is_recorded(self) -> None:
        # sol r9 hardening 2: the release must not ask for the pid record, which a test can throw before.
        released, end = [], _let_go

        def watched_end(record: Path) -> None:
            end(record)
            released.append((record.is_file(), record.with_suffix(".run").exists(), record.with_suffix(".stop").exists()))

        def thrown(*_rows, **_options):
            raise RuntimeError("thrown before any record")

        for method, rows, children in (("test_a_timed_out_row_leaves_no_process_behind", "_pwsh_each", 2),
                                       ("test_a_timed_out_row_is_not_held_open_by_a_child_it_started", "_each_row", 1)):
            with self.subTest(method):
                released.clear()
                result = unittest.TestResult()
                with mock.patch(f"{__name__}._let_go", watched_end), mock.patch(f"{__name__}.{rows}", thrown):
                    type(self)(method).run(result)
                self.assertIn("thrown before any record", "".join(text for _test, text in result.errors))
                self.assertEqual(released, [(False, False, True)] * children, result.errors)

    def test_the_release_reaches_the_child_when_its_flag_cannot_be_deleted(self) -> None:
        # sol r9 1: a program that holds the flag without delete sharing must not be able to keep the child.
        tmp = tempfile.TemporaryDirectory(prefix="gate-held-")
        self.addCleanup(tmp.cleanup)
        record = Path(tmp.name) / "child.pid"
        with mock.patch.object(Path, "unlink", side_effect=PermissionError("held")):
            _verdict, error = _settled(lambda: _let_go(record))
        self.assertIsInstance(error, PermissionError)   # the delete's failure is still reported
        self.assertTrue(record.with_suffix(".stop").exists())

    def test_a_row_that_blocks_may_take_every_supported_clean_up(self) -> None:
        # sol r9 hardening 1 and sol r10 2: the supported time of the row beside it holds OS calls with no limit, so no
        # bound in seconds is one. Swept on a stand-in clock over how long the blocked row takes to settle: only whether
        # its blocker ran to its own end decides.
        now, gates, wrong = [0.0], [], []
        make = type(self).tmp_gate

        def watched_gate(case, text: str) -> Path:
            gates.append(make(case, text))
            return gates[-1]

        # adversary A2 on 38934d5d: `starts` is the first attempt whose row reaches its blocker before its limit.
        # sol r11 2: `unended` is what the clean-up saw fail; a row whose tree it could not end has not been cut.
        # sol r15 hardening: `early` is what an attempt cut before its row reached the blocker could not confirm; it says
        # nothing of the attempt that is judged.
        denied = "PermissionError('access denied')"
        for settles, ran_out, starts, unended, early in itertools.product(
                (5, 45.001, 51, 60, 299), (False, True), (1, 2, 3, None), ("", denied), ("", denied)):
            attempts = []

            def stand_in(script: str, *, timeout: float) -> subprocess.CompletedProcess:
                attempts.append(timeout)
                now[0] += settles
                if starts is None or len(attempts) < starts:
                    raise _RowTimeout("pwsh", timeout, _ROW_CLEANUP_S, early)
                Path(f"{gates[-1]}.began").write_text("", encoding="utf-8")
                if ran_out:
                    Path(f"{gates[-1]}.ran-out").write_text("", encoding="utf-8")
                raise _RowTimeout("pwsh", timeout, _ROW_CLEANUP_S, unended)

            now[0] = 0.0
            result = unittest.TestResult()
            with mock.patch(f"{__name__}._pwsh", stand_in), mock.patch.object(type(self), "tmp_gate", watched_gate), \
                    mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])):
                type(self)("test_a_row_that_blocks_past_its_limit_is_cut").run(result)
            if result.wasSuccessful() != (starts is not None and not ran_out and not unended):
                wrong.append((settles, ran_out, starts, unended, early, result.wasSuccessful()))
        self.assertEqual(wrong[:3], [])

    def test_a_child_that_ran_out_its_own_time_fails_the_tree_fixture(self) -> None:
        # adversary A2 on 38934d5d: a child the tree stop missed could end by itself and count as ended by the stop.
        # sol r11 3, the class: a row that says its job was refused and its tree not ended claims nothing about its
        # child, which the fixture then lets go itself; how that child ended is no evidence, however late that is.
        # sol r11 1, the class: what the report says is read from its fields. Its text holds the whole command, so a
        # temporary folder spelled like the report must not decide.
        folder = tempfile.TemporaryDirectory(prefix="gate-said-")
        self.addCleanup(folder.cleanup)
        spelled = Path(folder.name) / "NOT ended"
        spelled.mkdir()
        for ran_out, unended, refused in itertools.product(
                itertools.product((False, True), repeat=2), ("", "PermissionError('access denied')"), (False, True)):
            def each(scripts: list[str], *, timeout: float) -> list[tuple]:
                for script, out in zip(scripts, ran_out, strict=True):
                    record = Path(_record_of(script))
                    record.write_text("7", encoding="utf-8")
                    if out:
                        record.with_suffix(".ran-out").write_text("", encoding="utf-8")
                return [(None, _RowTimeout(["pwsh", script], timeout, _ROW_CLEANUP_S, unended, refused))
                        for script in scripts]

            result = unittest.TestResult()
            with mock.patch(f"{__name__}._pwsh_each", each), mock.patch(f"{__name__}._gone_within", lambda *_seen: True), \
                    mock.patch.object(tempfile, "tempdir", str(spelled)):
                type(self)("test_a_timed_out_row_leaves_no_process_behind").run(result)
            with self.subTest(ran_out=ran_out, unended=unended, refused=refused):
                self.assertEqual(result.wasSuccessful(), refused if unended else not any(ran_out))

    def test_the_identity_check_spends_from_the_same_deadline(self) -> None:
        # adversary A3 on 38934d5d: on Windows the wait after the identity check got the whole limit again.
        from ctypes import wintypes
        now, wrong = [0.0], []
        for limit, takes in itertools.product((0, 0.02, 1, 30), (0, 0.01, 0.07, 1.1, 29, 31)):
            def times(_handle, created, *_rest):
                now[0] += takes
                created._obj.dwLowDateTime = 1
                return 1

            def wait(_handle, milliseconds):
                now[0] += milliseconds / 1000
                return 258

            kernel = SimpleNamespace(OpenProcess=lambda *_a: 1, GetProcessTimes=times,
                                     WaitForSingleObject=wait, CloseHandle=lambda _handle: 1)
            now[0] = 0.0
            with mock.patch.object(ctypes, "WinDLL", lambda *_a, **_k: kernel, create=True), \
                    mock.patch(f"{__name__}.time", SimpleNamespace(monotonic=lambda: now[0])), \
                    mock.patch(f"{__name__}.os", SimpleNamespace(name="nt")):
                answer = _gone_within(7, limit, str(wintypes.DWORD(1).value))
            if answer or now[0] > max(limit, takes) + 1e-6:
                wrong.append((limit, takes, answer, now[0]))
        self.assertEqual(wrong[:3], [])

    def test_the_blocked_rows_mark_is_written_when_its_blocker_ends(self) -> None:
        # The other side of the mark: a blocker that does end writes it, so a missing mark means the row was cut.
        with mock.patch(f"{__name__}._OWN_END_S", 0):
            result = unittest.TestResult()
            type(self)("test_a_row_that_blocks_past_its_limit_is_cut").run(result)
        reported = "".join(text for _test, text in result.failures + result.errors)
        self.assertIn("TimeoutExpired not raised", reported)
        source = GATE.read_text(encoding="utf-8")
        made = self.tmp_gate("[IO.File]::WriteAllText(\"$PSCommandPath.ran-out\", '')\n" + source)
        proc = _pwsh(f". {_q(made)}")
        self.assertEqual((proc.returncode, Path(f"{made}.ran-out").is_file()), (0, True), proc.stderr)

    def test_a_reused_process_number_is_not_the_recorded_child(self) -> None:
        # sol r10 hardening 2: an exit seen by number alone takes a later process for the fixture's child. A real child:
        # PowerShell records when it started and this test reads the same mark from the OS, so both read it alike.
        tmp = tempfile.TemporaryDirectory(prefix="gate-born-")
        self.addCleanup(tmp.cleanup)
        record = Path(tmp.name) / "child.pid"
        with ThreadPoolExecutor(max_workers=1) as pool:
            try:
                row = pool.submit(_pwsh, _child_row(record, _OWN_END_S, ""), timeout=_ROW_LIMIT_S)
                while not record.is_file() and not row.done():
                    time.sleep(0.05)
                pid, born = int(record.read_text(encoding="utf-8")), _born_record(record)
                self.assertNotEqual(born, "")
                self.assertFalse(_gone_within(pid, 0.2, born))        # alive, and it is the recorded one
                # The number names another process: it has ended. Seen at once however long the limit is, and a look a
                # busy machine delays past a short one would not count (sol r11 4).
                self.assertTrue(_gone_within(pid, 30, born + "0"))
            finally:
                _let_go(record)
        self.assertTrue(_gone_within(pid, 30, born))

    def test_the_live_identity_check_holds_however_late_each_look_is(self) -> None:
        # sol r11 4: one look 201 ms late failed a correct observer. Swept on stand-ins: how long the test stalls
        # before its first look, and how late each look then is. The observer answers as _gone_within does (the sweeps
        # beside this one pin that): yes only for a child that has ended, or another one, and only when seen in time.
        lifetimes, wrong, child_row = [], [], _child_row

        def watched_child(record: Path, seconds: int, tail: str) -> str:
            lifetimes.append(seconds)
            return child_row(record, seconds, tail)

        def row(script: str, *, timeout: float) -> subprocess.CompletedProcess:
            record = Path(_record_of(script))
            record.with_suffix(".born").write_text("5", encoding="utf-8")
            record.write_text("7", encoding="utf-8")
            return subprocess.CompletedProcess([], 0, "", "")

        for stall, late, reads_born in itertools.product(
                (0, 59.999, 60.001, _ROW_LIMIT_S), (0, 0.199, 0.2, 0.201, 1, 29.999), (True, False)):
            released = []

            def gone(_pid: int, seconds: float, born: str = "") -> bool:
                ended = bool(released) or stall >= lifetimes[-1] or (reads_born and born not in ("", "5"))
                return ended and late <= seconds

            result = unittest.TestResult()
            with mock.patch(f"{__name__}._child_row", watched_child), mock.patch(f"{__name__}._pwsh", row), \
                    mock.patch(f"{__name__}._let_go", released.append), mock.patch(f"{__name__}._gone_within", gone):
                type(self)("test_a_reused_process_number_is_not_the_recorded_child").run(result)
            if result.wasSuccessful() != reads_born:   # an observer that ignores when a process started still fails
                wrong.append((stall, late, reads_born))
        self.assertEqual(wrong[:3], [])

    def test_another_process_under_the_number_counts_only_when_seen_in_time(self) -> None:
        # The exit observation's new way to say yes, swept: limit x how long one look takes, both hosts.
        now = [0.0]
        for host in ("posix", "nt"):
            wrong = []
            for limit, takes in itertools.product((0, 0.02, 1, 30), (0, 0.01, 0.07, 1.1, 31)):
                class Stat:
                    def __init__(self, *_parts):
                        pass

                    def read_text(self, **_how):
                        now[0] += takes
                        return "7 (pwsh) S " + "0 " * 18 + "2 0"

                def times(_handle, created, *_rest):
                    now[0] += takes
                    created._obj.dwLowDateTime = 2
                    return 1

                kernel = SimpleNamespace(OpenProcess=lambda *_a: 1, GetProcessTimes=times,
                                         WaitForSingleObject=lambda *_a: 258, CloseHandle=lambda _handle: 1)
                now[0] = 0.0
                clock = SimpleNamespace(monotonic=lambda: now[0], sleep=lambda _seconds: None)
                with mock.patch.object(ctypes, "WinDLL", lambda *_a, **_k: kernel, create=True), \
                        mock.patch(f"{__name__}.Path", Stat), mock.patch(f"{__name__}.time", clock), \
                        mock.patch(f"{__name__}.os", SimpleNamespace(name=host)):
                    answer = _gone_within(7, limit, "1")
                if answer != (takes <= limit):
                    wrong.append((limit, takes, answer))
            with self.subTest(host):
                self.assertEqual(wrong[:3], [])

    def test_names_that_do_not_cover_the_rows_are_refused(self) -> None:
        # sol r10 hardening 2: a short list lost the diagnostic of a failed row to an IndexError.
        failed = (None, OSError("row fault"))
        for names, rows in ((["first"], [failed, failed]), ([], [failed]), (["a", "b"], [(1, None)])):
            with self.subTest(names=names), self.assertRaises(ValueError):
                _row_values(rows, names)
        self.assertEqual(_row_values([(1, None), (2, None)], iter(["a", "b"])), [1, 2])
        with self.assertRaisesRegex(AssertionError, "(?s)a: .*b: "):
            _row_values([failed, failed], iter(["a", "b"]))

    def test_the_verdict_checks_hold_in_optimised_python(self) -> None:
        # sol r10 hardening 1: python -O drops `assert`, and with it the checks a verdict has to pass.
        script = (
            "import subprocess\n"
            "from unittest import mock\n"
            f"from tools.repo_hygiene import {Path(__file__).stem} as gate\n"   # __name__ is __main__ when run directly
            "for code, text in ((0, '{\"invalid\": true, \"invalid\": false, \"failures\": []}'), (1, "
            "'{\"invalid\": false, \"failures\": []}'), (0, 'null'), (0, '{\"invalid\": true, \"failures\": []}'), "
            "(0, '{\"invalid\": false, \"failures\": []}')):\n"
            "    answer = subprocess.CompletedProcess([], code, text, '')\n"
            "    with mock.patch.object(gate, '_pwsh', lambda *_a, **_k: answer):\n"
            "        try:\n"
            "            gate._loop_verdict('', 24)\n"
            "            print('accepted')\n"
            "        except AssertionError:\n"
            "            print('refused')\n")
        proc = _run([sys.executable, "-O", "-c", script], timeout=_ROW_LIMIT_S, cwd=ROOT)
        self.assertEqual(proc.stdout.split(), ["refused"] * 4 + ["accepted"], proc.stderr)

    def test_an_end_first_seen_after_the_limit_does_not_count(self) -> None:
        # sol r4 B4, swept on a stand-in clock: limit x how long one look takes x when the process ends x how it shows.
        now, seen = [0.0], []

        def look(takes: float, ends: float) -> bool:
            gone = now[0] >= ends
            now[0] += takes
            if gone:
                seen.append(now[0])
            return gone

        def judge(limit: float, takes: float, ends: float, how: str) -> bool:
            class Stat:
                def __init__(self, *_parts):
                    pass

                def read_text(self, **_how):
                    if look(takes, ends) and how == "no such process":
                        raise FileNotFoundError
                    return "7 (pwsh) Z 1" if seen else "7 (pwsh) S 1"

            def wait(_handle, milliseconds):   # the kernel ends the wait on time; the waiter runs again `takes` later
                now[0] += min(ends, milliseconds / 1000)
                return 0 if look(takes, ends) else 258

            kernel = SimpleNamespace(OpenProcess=lambda *_a: 0 if how == "no such process" and look(takes, ends) else 1,
                                     WaitForSingleObject=wait, CloseHandle=lambda _handle: 1)
            now[0] = 0.0
            seen.clear()
            with mock.patch.object(ctypes, "WinDLL", lambda *_a, **_k: kernel, create=True), \
                    mock.patch.object(ctypes, "get_last_error", lambda: 87, create=True), mock.patch(f"{__name__}.Path", Stat):
                return _gone_within(7, limit)

        clock = SimpleNamespace(monotonic=lambda: now[0], sleep=lambda seconds: now.__setitem__(0, now[0] + seconds))
        for host in ("posix", "nt"):
            wrong, answers = [], set()
            with mock.patch(f"{__name__}.time", clock), mock.patch(f"{__name__}.os", SimpleNamespace(name=host)):
                for limit in (0, 0.02, 1, 30):
                    for takes in (0, 0.01, 0.07, 1.1, 31):
                        for ends in (0, limit / 2, limit, limit + 0.001, limit + 1, float("inf")):
                            for how in ("no such process", "a zombie, or a signalled handle"):
                                answer = judge(limit, takes, ends, how)
                                answers.add(answer)
                                in_time = bool(seen) and seen[0] <= limit
                                must_see = ends + 2 * takes + 0.06 <= limit
                                if answer != in_time or now[0] > limit + 2 * takes + 1e-6 or (must_see and not answer):
                                    wrong.append((limit, takes, ends, how, answer, now[0]))
            with self.subTest(host):
                self.assertEqual((wrong[:3], answers), ([], {True, False}))

    def test_doubled_fields_and_a_verdict_against_its_own_failures_are_refused(self) -> None:
        # sol r4 B5: json.loads keeps the last of two fields with one name, and `invalid` was not held against `failures`.
        # Swept over every object of one to four of these fields; the oracle counts the fields as they are written.
        fields = ('"invalid": true', '"invalid": false', '"failures": []', '"failures": ["INVALID_LOOPED"]')
        good = {frozenset((fields[0], fields[3])), frozenset((fields[1], fields[2]))}
        answer = [""]

        def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess([], 0, answer[0], "")

        rows = OVERRUN_CASES[:2]
        with mock.patch(f"{__name__}._pwsh", stand_in):
            wrong = []
            for count in range(1, 5):
                for chosen in itertools.product(fields, repeat=count):
                    answer[0] = "{" + ", ".join(chosen) + "}"
                    _verdict, error = _settled(lambda: _loop_verdict("", 24))
                    if (error is None) != (count == 2 and frozenset(chosen) in good) or not isinstance(error, (AssertionError, type(None))):
                        wrong.append((answer[0], error))
            self.assertEqual(wrong[:3], [])
            for answer[0] in ('{"invalid":true,"invalid":false,"failures":[]}', '{"invalid":false,"failures":["INVALID_LOOPED"]}'):
                with self.subTest(answer[0]), self.assertRaises(AssertionError) as caught:
                    _overrun_outcomes(rows)
                for row in rows:
                    self.assertIn(row[0], str(caught.exception))
            for answer[0] in ('{"ok":false,"ok":true}', '{"ok":true,"ok":false,"reason":"not_an_integer"}'):
                result = unittest.TestResult()
                type(self)("test_r8_a1_a_counter_text_that_is_not_an_integer_is_refused_not_rounded").run(result)
                with self.subTest(answer[0]):
                    self.assertEqual(len(result.failures + result.errors), 14)

    def test_no_child_of_this_file_is_run_without_a_tree_stop(self) -> None:
        # sol r3 B1, the class: subprocess.run kills only the direct child at its time-out and then, on Windows, reads the
        # pipes to their end with no limit. Every child here goes through _run.
        source = Path(__file__).read_text(encoding="utf-8")
        self.assertEqual(_launches_outside_run(source), [])
        # adversary A6 on d9f8c283: an imported alias, and a Popen beside the launcher's, were not seen.
        for added in ("from subprocess import run as fixture_run", "from subprocess import Popen",
                      "import subprocess as processes", "subprocess.Popen(['x'])", "subprocess.run(['x'])",
                      "subprocess.getoutput('x')", "def fixture():\n    return subprocess.check_output(['x'])",
                      # adversary A5 on 6c79a68c: a second name taken without a call.
                      "fixture_run = subprocess.run", "list(map(subprocess.check_call, ['x']))",
                      "getattr(subprocess, 'run')(['x'])", "def fixture(start=subprocess.Popen):\n    start(['x'])",
                      # sol r13 3: a second name for the module or for getattr; the module's other doors; os's own.
                      "processes = subprocess\nprocesses.Popen(['x'])", "read_attr = getattr\nread_attr(subprocess, 'run')(['x'])",
                      "vars(subprocess)['run'](['x'])", "subprocess.__dict__['run'](['x'])",
                      "__import__('subprocess').run(['x'])", "importlib.import_module('subprocess').run(['x'])",
                      "sys.modules['subprocess'].run(['x'])", "globals()['subprocess'].run(['x'])",
                      "os.system('x')", "os.popen('x')", "os.spawnv(0, 'x', ['x'])", "os.execv('x', ['x'])",
                      "os.startfile('x')", "from os import system", "import os as host", "host = os\nhost.system('x')",
                      # adversary A5 on 5943cd59: one of the two reached through another module's own name for it.
                      "from subprocess import os as host\nstart = host.popen", "from shutil import os as host",
                      "subprocess.os.popen('x')", "shutil.os.system('x')", "tempfile._os.system('x')",
                      # sol r15 hardening: the other modules that start a process.
                      "import asyncio", "from asyncio import create_subprocess_exec", "import asyncio.subprocess",
                      "import multiprocessing as other", "from multiprocessing import Process", "import pty",
                      "from concurrent.futures import ProcessPoolExecutor",
                      "concurrent.futures.ProcessPoolExecutor()", "sys.modules['asyncio'].create_subprocess_exec('x')",
                      "class Start(subprocess.Popen):\n    pass",
                      # adversary A2 on 0ffa99c0: a base is an expression, and runs; a launcher reached through itself.
                      "class Start((subprocess.Popen(['x']), object)[1]):\n    def __init__(self):\n        pass",
                      "subprocess.run.__call__(['x'])", "subprocess.Popen.__call__(['x'])",
                      "class Start(subprocess.Popen):\n    def __init__(self):\n        super().__init__(['x'])",
                      "class Start(subprocess.Popen):\n    def __init__(self):\n        subprocess.Popen.__init__(self, ['x'])"):
            with self.subTest(added):
                self.assertTrue(_launches_outside_run(f"{source}\n{added}\n"), "not seen")
        # sol r13 3: the one launch of _run is excused, never a second one beside it, in it or in a second _run.
        anchor = "                job = _row_job(proc)\n"
        self.assertIn(anchor, source)
        for name, mutated in (
                ("a second launch inside _run", source.replace(anchor, "                subprocess.Popen(argv)\n" + anchor, 1)),
                ("a second _run", source + "\ndef _run(argv):\n    proc = subprocess.Popen(argv)\n")):
            with self.subTest(name):
                self.assertTrue(_launches_outside_run(mutated), "not seen")
        for harmless in ("with mock.patch.object(subprocess, 'Popen', None):\n    pass", "def f(x: subprocess.Popen): pass",
                         "seen = os.environ.get(subprocess.__name__)",
                         "class Borrow(subprocess.Popen):\n    def __init__(self):\n        pass"):
            with self.subTest(harmless):
                self.assertEqual(_launches_outside_run(f"{source}\n{harmless}\n"), [])

    def test_every_row_without_the_verdict_fields_is_refused_and_named(self) -> None:
        # sol r3 B3: two rows that gave `{}` settled as good ones; the first KeyError named neither and hid the second.
        answers = ("{}", '{"failures": []}', '{"invalid": false}', '{"invalid": 1, "failures": []}',
                   '{"invalid": "False", "failures": []}', '{"invalid": false, "failures": null}',
                   '{"invalid": true, "failures": "INVALID_LOOPED"}', '{"invalid": true, "failures": [1]}')
        rows = OVERRUN_CASES[:2]
        for text in answers:
            def stand_in(script: str, *, timeout: float = 120) -> subprocess.CompletedProcess:
                return subprocess.CompletedProcess([], 0, text, "")

            with self.subTest(text), mock.patch(f"{__name__}._pwsh", stand_in):
                with self.assertRaises(AssertionError):
                    _loop_verdict("", 24)
                with self.assertRaises(AssertionError) as caught:
                    _overrun_outcomes(rows)
                for row in rows:
                    self.assertIn(row[0], str(caught.exception))
                with self.assertRaises(AssertionError) as caught:
                    _overrun_outcomes(rows[1:])
                self.assertIn(rows[1][0], str(caught.exception))
                with self.assertRaises(AssertionError) as caught:
                    _table_verdicts()
                for index in (0, len(LOOP_VERDICT_CASES) - 1):
                    self.assertIn(f"behaviour row {index}:", str(caught.exception))

    def test_a_summary_without_the_source_frame_fields_is_invalid(self) -> None:
        # ENFORCE-3: a build that cannot report source_advanced / required_source_frames cannot prove the footage
        # played; the receipt oracle fails closed (it used to wave such a build through with a warning).
        verdict = _loop_verdict("playback_smoke.summary session=1 presented_frames=900", 24)
        self.assertTrue(verdict["invalid"], verdict)
        self.assertIn("INVALID_SOURCE_FRAMES", json.dumps(verdict))
        # ... and a launch-only probe, which never plays, needs none.
        self.assertFalse(_loop_verdict("playback_smoke.summary session=1 presented_frames=0", 24, launch_only=True)["invalid"])

    def test_the_absent_fields_check_is_mutation_tested(self) -> None:
        source = GATE.read_text(encoding="utf-8")
        needle = "} elseif ($null -eq $advanced -or $null -eq $required) {"
        self.assertIn(needle, source)
        mutated = self.tmp_gate(source.replace(needle, "} elseif ($false) {"))
        line = "playback_smoke.summary session=1 presented_frames=900"
        self.assertTrue(_loop_verdict(line, 24)["invalid"])
        # with the check gone the verdict no longer names the absent fields (the absent-summary branch is the only
        # other way to fail), so the mutation is visible
        self.assertNotIn("carries no source_advanced", json.dumps(_loop_verdict(line, 24, gate=mutated)))

    def test_the_app_summary_and_gate_lines_carry_the_source_frame_fields(self) -> None:
        text = MAIN_WINDOW.read_text(encoding="utf-8")
        for anchor in ("playback_smoke.summary session=%1", "playback_smoke.gate session=%1"):
            template = _literal_template(text, anchor)
            for key in ("source_advanced", "required_source_frames", "native_fps", "pace_fps", "fps_override"):
                self.assertRegex(template, rf"\b{key}=%\d+", template)

    def test_the_decision_code_is_mutation_tested(self) -> None:
        # Sol's two mutations (invert the wrapped check; disable the enclosing guard) plus the other
        # decision points: each must flip at least one row of the behaviour table, or the table is too weak.
        source = GATE.read_text(encoding="utf-8")
        mutations = {
            "wrapped check inverted": ("[int]$wrapped -ne 0", "[int]$wrapped -eq 0"),
            "wrap_count check inverted": ("[int64]$wrapCount -gt 0", "[int64]$wrapCount -le 0"),
            "playback guard disabled": ("if ($LaunchOnlyProbe) {", "if ($true) {"),
            "clip_seconds compare inverted": ("[double]$clipSeconds -lt [Math]::Max", "[double]$clipSeconds -gt [Math]::Max"),
            "verdict never invalid": ("invalid = ($failures.Count -gt 0)", "invalid = $false"),
            "presented-over-clip check inverted": ("[int64]$presented -gt $ClipFrames", "[int64]$presented -le $ClipFrames"),
            "last-before-first check inverted": ("[int64]$lastPresented -lt [int64]$firstPresented", "[int64]$lastPresented -gt [int64]$firstPresented"),
            # ENFORCE-3: the source-frame oracle
            "source short check inverted": ("[int64]$advanced -lt [int64]$required", "[int64]$advanced -ge [int64]$required"),
            "unknown requirement accepted": ("[int64]$required -le 0", "[int64]$required -lt 0"),
            "fps override ignored": ("[int]$fpsOverride -ne 0", "[int]$fpsOverride -eq 0"),
            "pace comparison inverted": ("-gt (0.005 * [double]$nativeFps)", "-le (0.005 * [double]$nativeFps)"),
            "source verdict dropped": ("$failures += @($sourceFramesVerdict.failures)", "$null = @($sourceFramesVerdict.failures)"),
            # PLAYBACK-CLIP-LENGTH-HFR-10S-1: the floor derivation itself
            "HFR floor collapsed to 20 s": ("        return $script:GuiSmokeHfrMinPlaySeconds\n", "        return $script:GuiSmokeStandardMinPlaySeconds\n"),
            "every clip given the 10 s floor": ("$floorSeconds = Get-GuiSmokeMinPlaySeconds -NativeFps $nativeFps", "$floorSeconds = 10.0"),
            "HFR threshold ignored": ("$fps -ge $script:GuiSmokeHfrNativeFpsThreshold", "$fps -ge 0"),
        }
        for name, (needle, replacement) in mutations.items():
            with self.subTest(name):
                self.assertIn(needle, source, f"mutation anchor vanished: {name}")
                mutated = self.tmp_gate(source.replace(needle, replacement))
                flipped = [fields for fields, _window, _launch_only, expected, got in _table_verdicts(mutated)
                           if got["invalid"] != expected]
                self.assertTrue(flipped, f"mutation '{name}' survived the behaviour table")

    def test_the_overrun_table(self) -> None:
        for row, settled in zip(OVERRUN_CASES, _loop_rows(_overrun_requests(OVERRUN_CASES)), strict=True):
            name, _fields, _window, _launch, _require, _clip, *expected = row
            with self.subTest(name):
                outcome, failures = _overrun_judged(_row_value(settled))
                self.assertEqual(outcome, tuple(expected), failures)

    def test_r8_a1_a_counter_text_that_is_not_an_integer_is_refused_not_rounded(self) -> None:
        # The profile receipt keeps a counter as TEXT; [decimal]::TryParse rounds a 29+ digit fraction to an integer, and the
        # Truncate check then passes it. The text must be an integer literal (a fraction of zeros, an exponent) to be read as one.
        table = (("599.99999999999999999999999999999", False), ("600.0000000000000000000000000000001", False),
                 ("0.9999999999999999999999999999999", False), ("1.5", False), ("600.0", True), ("6e2", True),
                 ("+600", True), ("600", True), ("59999999999999999999999999999999e-29", False), ("6.48e2", True),
                 ("64800e-2", True), ("64801e-2", False), ("0e-9999", True), ("1e-1", False))
        procs = _pwsh_each([f". {_q(GATE)}; Get-GuiSmokeExactCounter -Value {_q(text)} | ConvertTo-Json -Compress"
                            for text, _ok in table])
        for (text, ok), settled in zip(table, procs, strict=True):
            with self.subTest(text):
                proc = _row_value(settled)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                read = _json_once(proc.stdout)
                self.assertIsInstance(read.get("ok"), bool, read)   # 1 == True: the type is part of the answer
                self.assertEqual(read["ok"], ok, read)
                if not ok:
                    self.assertEqual(read["reason"], "not_an_integer", read)

    def test_the_overrun_failure_carries_its_numbers_and_says_what_it_means(self) -> None:
        _outcome, failures = _overrun_outcome(OVERRUN_CASES[0])
        overran = [f for f in failures if f.startswith("PLAY_OVERRAN_WINDOW: ")]
        self.assertEqual(len(overran), 1, failures)
        for token in ("source_advanced=2859", "required_source_frames=1499", "overrun=1360", "tolerance=120",
                      "native_fps=59.94", "reason=play-stop", "elapsed_ms=47904", "ran past its window",
                      "does not measure the requested window"):
            self.assertIn(token, overran[0])
        self.assertRegex(overran[0], r"tolerance=120 frames \(2(\.0)? s\b")

    def test_a_real_wrap_is_reported_before_any_overrun(self) -> None:
        row = next(r for r in OVERRUN_CASES if r[0] == "O8 a real wrap")
        _outcome, failures = _overrun_outcome(row)
        self.assertTrue(failures[0].startswith("INVALID_LOOPED"), failures)

    def test_the_overrun_oracle_is_mutation_tested(self) -> None:
        source = GATE.read_text(encoding="utf-8")
        mutations = {
            "overrun compare inverted": ("$overrun -gt $tolerance", "$overrun -le $tolerance"),
            "tolerance replaced by 0": (
                "$tolerance = [Math]::Ceiling($script:GuiSmokePlayOverrunToleranceSeconds * $overrunFps)",
                "$tolerance = 0.0"),
            "oracle guard always false": ("if ($RequireWindowStop -and ", "if ($false -and "),
            "RequireWindowStop default ignored": ("if ($RequireWindowStop -and ", "if ($true -and "),
            "presented-over-clip suppression dropped": (" -and -not $overranWithoutWrap", ""),
            # r8 (adversary A1): the exact double read and its 2^53 bound
            # A direct [decimal]$d can preserve all 16 digits on newer runtimes.
            # Force the intended precision loss even there. G15 may use an exponent.
            "double counter read through a 15-digit decimal cast": (
                "$exact = [decimal][int64]$d }",
                "$exact = [decimal]::Parse($d.ToString('G15', [cultureinfo]::InvariantCulture), "
                "[Globalization.NumberStyles]::Float, [cultureinfo]::InvariantCulture) }"),
            "2^53 double accepted as exact": ("[Math]::Abs($d) -ge 9007199254740992.0", "[Math]::Abs($d) -gt 9007199254740992.0"),
            "a rounded fractional text read as an integer": ("-and (Test-GuiSmokeIntegerLiteral -Text ([string]$Value))", ""),
            "parser keeps a rounded fractional literal as a double": (
                "-not (Test-GuiSmokeIntegerLiteral -Text $rawValue)) { $result[$key] = $rawValue }",
                "-not (Test-GuiSmokeIntegerLiteral -Text $rawValue) -and $false) { $result[$key] = $rawValue }"),
            "overrun block reads a double through its printed digits": (
                "[Math]::Abs([double]$v) -lt 9007199254740992.0) { [decimal][int64][double]$v }",
                "[Math]::Abs([double]$v) -lt 0.0) { [decimal][int64][double]$v }"),
        }
        for name, (needle, replacement) in mutations.items():
            with self.subTest(name):
                self.assertEqual(source.count(needle), 1, f"mutation anchor not unique or vanished: {name}")
                mutated = self.tmp_gate(source.replace(needle, replacement))
                flipped = [row[0] for row, (outcome, _failures)
                           in zip(OVERRUN_CASES, _overrun_outcomes(OVERRUN_CASES, mutated), strict=True) if outcome != tuple(row[6:])]
                self.assertTrue(flipped, f"mutation '{name}' survived the overrun table")

    def test_exit_43_is_reachable_under_erroractionpreference_stop(self) -> None:
        # Fable r1: Write-Error under $ErrorActionPreference = "Stop" terminated the runner before the exit
        # code was assigned, so INVALID_LOOPED never exited 43. EXECUTE the runner's real tail block.
        text = RUNNER.read_text(encoding="utf-8")
        start = text.index("$scriptExitCode = 0")
        block = text[start:text.index("finally {", start)]
        block = block[:block.rindex("}")]          # drop the try-closing brace that precedes `finally`
        for invalid_looped, expected in (("$true", 43), ("$false", 2)):
            with self.subTest(invalid_looped=invalid_looped):
                proc = _pwsh(
                    "$ErrorActionPreference = 'Stop'; $processExitCode = 0; "
                    f"$invalidLooped = {invalid_looped}; $validationFailures = @('first failure', 'second failure'); "
                    f"{block}\nexit $scriptExitCode")
                self.assertEqual(proc.returncode, expected, proc.stdout + proc.stderr)
                self.assertIn("second failure", proc.stderr)   # every failure is still reported

    def tmp_gate(self, text: str) -> Path:
        tmp = tempfile.TemporaryDirectory(prefix="gate-mutant-")
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "gate.ps1"
        path.write_text(text, encoding="utf-8")
        return path

    def test_the_runner_turns_a_wrap_into_invalid_looped_and_never_a_pass(self) -> None:
        # The DECISION is executed above; this pins only the wiring that feeds it and applies its result.
        text = RUNNER.read_text(encoding="utf-8")
        self.assertIn("Get-GuiSmokeLoopVerdict -Summary $playbackSummary", text)
        self.assertIn("$validationFailures += $loopVerdict.failures", text)
        self.assertIn("$scriptExitCode = if ($invalidLooped) { 43 } else { 2 }", text)
        self.assertIn("$invalidLooped = -not $LaunchOnlyProbe", text)
        # The runner no longer carries its own copy of the parser or of the decision.
        self.assertNotIn("function Convert-PlaybackLogLineToObject", text)

    # ---- sol r2 hardening (ENFORCE-2): the runner's APPLICATION of the verdict is executed and mutated ----

    def _application_block(self, text: str) -> str:
        start = text.index('$loopWrappedRaw = Get-ObjectPropertyValue $playbackSummary "wrapped"')
        end = text.index("if ($LaunchOnlyProbe -and ($playbackStartLine -or $summaryLine)) {", start)
        return text[start:end]

    def _run_application_block(self, block: str, recent_lines: tuple = (), stress: bool = False, seconds: float = 24,
                               **summary_fields: object) -> dict:
        proc = _pwsh(
            f". {_q(GATE)}\n"
            "function Get-ObjectPropertyValue { param($Object, $Name) "
            "if ($null -ne $Object -and $Object.PSObject.Properties[$Name]) { $Object.$Name } else { $null } }\n"
            f"$playbackSummary = Convert-PlaybackLogLineToObject {_q(_summary_line(**summary_fields))}\n"
            f"$recentLines = @({', '.join(_q(line) for line in recent_lines)})\n"
            f"$runNonce = {_q(RUN_NONCE)}; "
            f"$Seconds = {seconds}; $LaunchOnlyProbe = $false; $validationFailures = @(); $validationWarnings = @(); "
            f"$ExerciseClipLifecycleStress = ${'true' if stress else 'false'}; "
            "$clipLengthGate = [pscustomobject]@{ frames = 720 }\n"
            f"{block}\n"
            "[pscustomobject]@{ invalidLooped = [bool]$invalidLooped; invalidSourceFrames = [bool]$invalidSourceFrames; "
            "playOverranWindow = [bool]$playOverranWindow; windowStopRequired = [bool]$windowStopRequired; "
            "failures = @($validationFailures).Count; paceRule = $loopVerdict.paceRule } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_the_runners_verdict_application_is_executed_and_every_guard_mutation_is_caught(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        block = self._application_block(text)
        wrapped = dict(wrapped=1, wrap_count=1, total_frames=720, clip_seconds=30.03, presented_frames=500, **GOOD_SOURCE)
        clean = dict(wrapped=0, wrap_count=0, total_frames=720, clip_seconds=30.03, presented_frames=500, **GOOD_SOURCE)
        # sol r2: 20 s of wall clock under a 12 fps override = 240 source frames of the 480 required
        short = dict(clean, source_advanced=240, native_fps=24.0, pace_fps=12.0, fps_override=1)
        # The real block: a wrap makes the run INVALID_LOOPED with its failure recorded; a clean run does not.
        got = self._run_application_block(block, **wrapped)
        self.assertTrue(got["invalidLooped"], got)
        self.assertGreaterEqual(got["failures"], 1, got)
        got = self._run_application_block(block, **clean)
        self.assertFalse(got["invalidLooped"], got)
        self.assertEqual(got["failures"], 0, got)
        got = self._run_application_block(block, **short)
        self.assertTrue(got["invalidLooped"], got)           # exit 43, never a PASS
        self.assertTrue(got["invalidSourceFrames"], got)
        self.assertGreaterEqual(got["failures"], 1, got)
        got = self._run_application_block(block, **wrapped)
        self.assertFalse(got["invalidSourceFrames"], got)    # a wrap is INVALID_LOOPED, not a source-frame shortfall

        # Mutations of the APPLICATION guard (fable/sol r2: the old test pinned text, so these survived).
        mutations = {
            "guard disabled": ("if ($loopVerdict.invalid) {", "if ($false -and $loopVerdict.invalid) {"),
            "guard inverted": ("if ($loopVerdict.invalid) {", "if (-not $loopVerdict.invalid) {"),
            "invalid flag never set": ("$invalidLooped = -not $LaunchOnlyProbe", "$invalidLooped = $false"),
            "failures dropped": ("$validationFailures += $loopVerdict.failures", "$null = $loopVerdict.failures"),
            "source-frame flag never set": ("$invalidSourceFrames = (-not $LaunchOnlyProbe) -and", "$invalidSourceFrames = $false -and"),
            "verdict ignored": ("$loopVerdict = Get-GuiSmokeLoopVerdict -Summary $playbackSummary",
                                "$loopVerdict = [pscustomobject]@{ invalid = $false; failures = @() }; "
                                "$null = Get-GuiSmokeLoopVerdict -Summary $playbackSummary"),
        }
        for name, (needle, replacement) in mutations.items():
            with self.subTest(name):
                self.assertIn(needle, block, f"mutation anchor vanished: {name}")
                mutated = block.replace(needle, replacement, 1)
                survived = True
                for fields, expected_invalid in ((wrapped, True), (clean, False), (short, True)):
                    outcome = self._run_application_block(mutated, **fields)
                    if outcome["invalidLooped"] != expected_invalid or \
                            (expected_invalid and outcome["failures"] < 1) or \
                            (fields is short and not outcome["invalidSourceFrames"]):
                        survived = False
                self.assertFalse(survived, f"guard mutation '{name}' survived the application test")

    def test_the_runner_requires_the_window_stop_except_for_launch_only_and_lifecycle_stress(self) -> None:
        """GUI-SMOKE-OVERRUN-ORACLE-SPANNED-COUNT-1: the runner opts into the overrun oracle for a measured Play only. The call
        passes -RequireWindowStop with an expression (directly, or through the one variable it assigns) naming both switches,
        the receipt's clipLength block records it, and the executed block types the F1 overrun."""
        text = RUNNER.read_text(encoding="utf-8")
        block = self._application_block(text)
        call = next(line for line in block.splitlines()
                    if line.startswith("$loopVerdict = Get-GuiSmokeLoopVerdict -Summary $playbackSummary"))
        match = re.search(r"-RequireWindowStop\s+(\$\w+|\(.*\))\s*$", call)
        self.assertIsNotNone(match, call)
        expression = match.group(1)
        if re.fullmatch(r"\$\w+", expression):
            assignment = re.search(rf"^\{expression}\s*=\s*(.+)$", block, re.MULTILINE)
            self.assertIsNotNone(assignment, f"{expression} is never assigned in the application block")
            expression = assignment.group(1)
        self.assertIn("$LaunchOnlyProbe", expression)
        self.assertIn("$ExerciseClipLifecycleStress", expression)
        clip_length = text[text.index("    clipLength = [pscustomobject]@{"):]
        clip_length = clip_length[:clip_length.index("\n    }\n")]
        after = clip_length[clip_length.index("invalidSourceFrames = $invalidSourceFrames"):]
        self.assertIn("playOverranWindow = $playOverranWindow", after)
        self.assertRegex(after, r"windowStopRequired = \$\w+")

        f1 = dict(_OVERRUN_F1)
        got = self._run_application_block(block, seconds=25, **f1)
        self.assertEqual((got["playOverranWindow"], got["windowStopRequired"], got["invalidLooped"]), (True, True, True), got)
        self.assertFalse(got["invalidSourceFrames"], got)
        got = self._run_application_block(block, seconds=25, stress=True, **f1)
        self.assertEqual((got["playOverranWindow"], got["windowStopRequired"]), (False, False), got)

    def test_the_runner_hands_the_summarys_own_session_conform_line_to_the_verdict(self) -> None:
        """HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the runner picks the playback_smoke.conform line of the summary's session out of the run log and
        the loop verdict relaxes the native-pace rule only on a line it can prove; the block is executed and its wiring mutated."""
        block = self._application_block(RUNNER.read_text(encoding="utf-8"))
        hfr = dict(wrapped=0, wrap_count=0, total_frames=1500, clip_seconds=25.0, presented_frames=500, session=7, source_advanced=1200,
                   required_source_frames=1199, native_fps="59.940", pace_fps="24.000", fps_override=0)
        own, other = _conform_line("7"), _conform_line("8")
        got = self._run_application_block(block, recent_lines=("noise", own), **hfr)
        self.assertEqual((got["invalidSourceFrames"], got["failures"], got["paceRule"]), (False, 0, "conform"), got)
        self.assertEqual(self._run_application_block(block, recent_lines=(own, other), **hfr)["paceRule"], "conform")   # another session's line is never picked
        for lines in ((), (other,), ("playback_smoke.conform session=70 clip_fps=59.940 playback_fps=24.000 conform_active=1",)):
            got = self._run_application_block(block, recent_lines=lines, **hfr)
            self.assertTrue(got["invalidSourceFrames"], (lines, got))
            self.assertEqual(got["paceRule"], "native", got)
        # the conform line must actually reach the verdict: without it the conformed run is judged on the native pace and is INVALID
        needle = " -ConformLine $loopConformLine"
        self.assertIn(needle, block, "mutation anchor vanished: conform line not passed on")
        mutated = block.replace(needle, "", 1)
        self.assertTrue(self._run_application_block(mutated, recent_lines=(own,), **hfr)["invalidSourceFrames"],
                        "runner conform-wiring mutation 'conform line not passed on' survived")

    def test_the_runner_source_never_spells_loop_as_an_argument(self) -> None:
        text = "\n".join(_code_lines(RUNNER))
        self.assertNotIn('"--loop"', text)
        self.assertNotIn("'--loop'", text)
        self.assertNotIn("$AllowLoop", text)

    def test_the_app_refuses_loop_and_has_a_launch_only_mode(self) -> None:
        main = (ROOT / "platform" / "qt" / "main.cpp").read_text(encoding="utf-8")
        self.assertRegex(main, r'QStringLiteral\("launch-only"\)')
        self.assertIn("--loop is refused", main)
        window = MAIN_WINDOW.read_text(encoding="utf-8")
        # launch-only returns BEFORE the measured Play trigger of runGuiPlaybackSmoke.
        launch_only_at = window.index("if( options.launchOnly )")
        self.assertLess(launch_only_at, window.index("m_playbackSmokeFullscreenLossLatchArmed = true;"))
        # The app's own gates (a direct exe launch that bypassed the runner): the whole clip, the stress
        # switch clip and the receipt's cut range (the shared programmaticPlay gate), each refused before
        # the measured Play.
        play_at = window.index('"[GUI-SMOKE] ERROR: Play action did not enter checked state.')
        for marker in ("ERROR: CLIP_TOO_SHORT (clip=", "(stress switch clip)",
                       'programmaticPlay( "gui-smoke-measured"'):
            self.assertIn(marker, window)
            self.assertLess(window.index(marker), play_at, marker)
        # Loop is forced OFF before the measured Play (a persisted GUI Loop must not loop it).
        self.assertIn('forceLoopOffForAutomation( "gui-smoke-measured" );', window)
        self.assertNotIn("options.loopPlayback", window)
        # The autoplay hook never loops and plays only through the shared gate (typed refusal reason).
        self.assertIn("autoplay.loop_ignored", window)
        self.assertIn('programmaticPlay( "autoplay", autoplaySeconds )', window)
        self.assertIn('QStringLiteral("reason=%1 window_seconds=%2")', window)


@requires_pwsh
class SourceFramesOracleParityTests(_RowCase):
    """ENFORCE-3: the attribution job cannot dot-source the gate (the emitted-template lint forbids it), so it embeds
    Get-AttrCudaSourceFramesVerdict from AttrCudaArtifacts.psm1. Both implementations are EXECUTED on the same
    summary lines and must agree -- one rule, two carriers."""

    MODULE = ROOT / "tools" / "profiling" / "bachelor" / "AttrCudaArtifacts.psm1"

    def _gate_invalid(self, line: str) -> bool:
        proc = _pwsh(
            f". {_q(GATE)}; $s = Convert-PlaybackLogLineToObject {_q(line)}; "
            f"$v = Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)}; "
            "$w = (($s.PSObject.Properties['wrapped'] -and [int]$s.wrapped -ne 0) -or "
            "($s.PSObject.Properties['wrap_count'] -and [int64]$s.wrap_count -gt 0)); "
            "[pscustomobject]@{ invalid = ($v.invalid -or $w) } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return _json_once(proc.stdout)["invalid"]

    def _module_invalid(self, line: str) -> bool:
        proc = _pwsh(
            f"Import-Module {_q(self.MODULE)} -Force -DisableNameChecking; "
            f"$v = Get-AttrCudaSourceFramesVerdict -SummaryLine {_q(line)} -ExpectedRunNonce {_q(RUN_NONCE)}; "
            "[pscustomobject]@{ invalid = [bool]$v.invalid } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return _json_once(proc.stdout)["invalid"]

    def test_both_carriers_agree_on_every_source_frame_row_and_on_an_absent_summary(self) -> None:
        for row in SOURCE_FRAME_CASES:
            fields, _window, launch_only, expected, _frames = _case(row)
            if launch_only:
                continue   # a launch-only probe never reaches the oracle
            with self.subTest(fields=fields):
                line = _summary_line(**fields)
                self.assertEqual(self._gate_invalid(line), expected, line)
                self.assertEqual(self._module_invalid(line), expected, line)
        absent = "playback_smoke.summary session=1 presented_frames=900"
        self.assertTrue(self._gate_invalid(absent))
        self.assertTrue(self._module_invalid(absent))
        self.assertTrue(self._module_invalid(""))

    def _module_failures(self, line: str, module: Path | None = None) -> list[str]:
        proc = _pwsh(
            f"Import-Module {_q(module or self.MODULE)} -Force -DisableNameChecking; "
            f"$v = Get-AttrCudaSourceFramesVerdict -SummaryLine {_q(line)} -ExpectedRunNonce {_q(RUN_NONCE)}; "
            "[pscustomobject]@{ failures = @($v.failures | ForEach-Object { [string]$_ }) } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return _json_once(proc.stdout)["failures"]

    def _assert_hfr_wording(self, module: Path | None = None) -> None:
        """PLAYBACK-CLIP-LENGTH-HFR-10S-1 r3e: the module applies the HFR wording with a -replace on the base message, so a
        base-message change would make that replace a silent no-op and an HFR failure would name 20 s again. Pin the text."""
        hfr = _summary_line(**{**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, "total_frames": 720, "clip_seconds": 12.012,
                              "presented_frames": 500, "native_fps": 59.94, "pace_fps": 59.94,
                              "source_advanced": 300, "required_source_frames": 600})
        hfr_failures = self._module_failures(hfr, module)
        self.assertTrue(any(f.startswith("INVALID_SOURCE_FRAMES") and "under 10 s of real footage" in f for f in hfr_failures), hfr_failures)
        self.assertFalse(any("20 s of real footage" in f for f in hfr_failures), hfr_failures)

    def test_an_hfr_source_frames_failure_names_ten_seconds_and_every_other_rate_names_twenty(self) -> None:
        self._assert_hfr_wording()
        for native in (23.976, 49.99):
            with self.subTest(native_fps=native):
                low = _summary_line(**{**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, "native_fps": native, "pace_fps": native,
                                       "source_advanced": 100, "required_source_frames": 1200, "total_frames": 1200})
                failures = self._module_failures(low)
                self.assertTrue(any("under 20 s of real footage" in f for f in failures), failures)
                self.assertFalse(any("10 s of real footage" in f for f in failures), failures)
        # RED arm: break the -replace pattern in a scratch copy and the pin must fail on it (the real file stays untouched).
        source = self.MODULE.read_text(encoding="utf-8")
        needle = "-replace 'under 20 s of real footage', 'under 10 s of real footage'"
        self.assertEqual(source.count(needle), 1, "the HFR wording replace moved; update this pin")
        with tempfile.TemporaryDirectory(prefix="hfr-wording-red-") as tmp:
            broken = Path(tmp) / "AttrCudaArtifacts.psm1"
            broken.write_text(source.replace(needle, "-replace 'under 21 s of real footage', 'under 10 s of real footage'"), encoding="utf-8")
            with self.assertRaises(AssertionError):
                self._assert_hfr_wording(broken)

    def _job_oracle_block(self) -> str:
        job = JOB_GENERATOR.read_text(encoding="utf-8")
        start = job.index("$sourceFramesSummaryLine = $null")
        end = job.index("$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId", start)
        return job[start:end]

    def _run_job_block(self, block: str, raw_log: str) -> tuple[int, dict]:
        with tempfile.TemporaryDirectory(prefix="job-oracle-") as tmp:
            pub = Path(tmp) / "pub"
            pub.mkdir()
            script = Path(tmp) / "probe.ps1"
            script.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                f"Import-Module {_q(SourceFramesOracleParityTests.MODULE)} -Force -DisableNameChecking\n"
                f"$Pub = {_q(pub)}\n"
                f"$rawLog = {_q(raw_log)}\n"
                "$measuredSmokeSessionId = '7'; $FixtureRehearsal = $false; $displayWake = [ordered]@{}; $displayBlock = $null\n"
                f"$runLog = [pscustomobject]@{{ runNonce = {_q(RUN_NONCE)} }}\n"
                "$SourceCommit = ('1' * 40); $ClipId = 'clip'; $ContactSheetEnabled = $false; $contactSheetDir = ''\n"
                "function Publish-AttrCudaContactSheetRawCaptures { param($Enabled, $SourceDir, $PubRoot) }\n"
                "function Save-Json($Object, [string]$Path) { [IO.File]::WriteAllText($Path, ($Object | ConvertTo-Json -Depth 20)) }\n"
                + block + "\nWrite-Output 'RESULT=FELL_THROUGH'\n",
                encoding="utf-8")
            proc = _pwsh(f"& {_q(script)}; exit $LASTEXITCODE")
            summary_path = pub / "summary.json"
            summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
            if proc.returncode == 0:
                self.assertIn("RESULT=FELL_THROUGH", proc.stdout, proc.stdout + proc.stderr)
            elif proc.returncode != 29:
                self.fail(f"job oracle probe exited {proc.returncode}: {proc.stdout}{proc.stderr}")
            return proc.returncode, summary

    def test_the_jobs_oracle_block_is_executed_and_mutation_tested(self) -> None:
        block = self._job_oracle_block()

        def line(**extra: object) -> str:
            fields = {**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, **extra}
            return _summary_line(**fields).replace("session=0", "session=7", 1)

        good = line()
        short = line(source_advanced=241, native_fps=24.0, pace_fps=12.0, fps_override=1)
        wrapped = line(wrapped=1, wrap_count=1)
        other_session = short.replace("session=7", "session=8", 1)
        # the last line FOR THE MEASURED SESSION decides; another session's short line is not this run's evidence
        code, summary = self._run_job_block(block, good + "\n" + other_session)
        self.assertEqual(code, 0, summary)
        code, summary = self._run_job_block(block, short)
        self.assertEqual(code, 29)
        self.assertEqual(summary["result"], "SOURCE_FRAMES_INVALID")
        self.assertEqual(summary["smokeRefusalReason"], "INVALID_SOURCE_FRAMES")
        self.assertEqual(summary["sourceFrames"]["sourceAdvanced"], 241)
        self.assertEqual(summary["sourceFrames"]["requiredSourceFrames"], 480)
        code, summary = self._run_job_block(block, wrapped)
        self.assertEqual(code, 29)
        self.assertEqual(summary["smokeRefusalReason"], "INVALID_LOOPED")
        code, summary = self._run_job_block(block, "")
        self.assertEqual(code, 29)                      # no summary line for the session at all -> fail closed
        mutations = {
            "guard disabled": ("if ($sourceFramesVerdict.invalid) {", "if ($false -and $sourceFramesVerdict.invalid) {"),
            "guard inverted": ("if ($sourceFramesVerdict.invalid) {", "if (-not $sourceFramesVerdict.invalid) {"),
            # HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r5: the effective summary pick is the anchored re-pick (SESSION-ANCHOR-1), which
            # replaces the baseline's substring pick kept verbatim above it, so the mutation targets the re-pick
            "any session's line accepted": ("($sourceFramesRecordStart + 'playback_smoke\\.summary session=' + [regex]::Escape([string]$measuredSmokeSessionId)",
                                            "($sourceFramesRecordStart + 'playback_smoke\\.summary session=' + ''"),
            "verdict ignored": ("$sourceFramesVerdict = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine $sourceFramesSummaryLine -ExpectedRunNonce $runLog.runNonce -ConformLine $sourceFramesConformLine",
                                "$sourceFramesVerdict = [pscustomobject]@{ invalid = $false; wrapped = $false; failures = @(); sourceAdvanced = 0; requiredSourceFrames = 0 }"),
        }
        for name, (needle, replacement) in mutations.items():
            with self.subTest(name):
                self.assertIn(needle, block, f"mutation anchor vanished: {name}")
                mutated = block.replace(needle, replacement, 1)
                verdicts = [
                    self._run_job_block(mutated, short)[0] == 29,
                    self._run_job_block(mutated, good + "\n" + other_session)[0] == 0,
                ]
                self.assertFalse(all(verdicts), f"job oracle mutation '{name}' survived")

    def test_the_jobs_block_hands_the_measured_sessions_conform_line_to_the_oracle(self) -> None:
        """HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the job picks the playback_smoke.conform line of the MEASURED session (the last one wins) and the
        oracle relaxes the native-pace rule only on a line it can prove; the block is executed, its verdict recorded on the receipt, its wiring mutated."""
        block = self._job_oracle_block()
        hfr = {**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, "source_advanced": 1200, "required_source_frames": 1199,
               "native_fps": "59.940", "pace_fps": "24.000"}
        summary = _summary_line(**hfr).replace("session=0", "session=7", 1)
        own, other = _conform_line("7"), _conform_line("8")
        code, _ = self._run_job_block(block, summary + "\n" + own)
        self.assertEqual(code, 0)
        code, _ = self._run_job_block(block, summary + "\n" + own + "\n" + other)      # another session's line never replaces the measured one
        self.assertEqual(code, 0)
        for name, raw in (("no conform line", summary), ("another session's line only", summary + "\n" + other),
                          ("inactive", summary + "\n" + _conform_line("7", conform_active=0))):
            with self.subTest(name):
                code, receipt = self._run_job_block(block, raw)
                self.assertEqual(code, 29, name)
                self.assertEqual(receipt["sourceFrames"]["paceRule"], "native", name)
        needle = "-ConformLine $sourceFramesConformLine"
        self.assertIn(needle, block, "mutation anchor vanished: conform line not passed on")
        self.assertEqual(self._run_job_block(block.replace(needle, "", 1), summary + "\n" + own)[0], 29,
                         "job conform-wiring mutation 'conform line not passed on' survived")

    def test_r19_a1_the_source_frame_gate_reads_the_record_body_never_a_location_tail(self) -> None:
        """HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r19 (r18 adversary A1 on 1d2d2850): the job's anchored summary and conform picks are read as
        their record BODY by the Get-DvLogRecordBody rule (DualVenueRunner.psm1): the first ` (` that is not the summary's in-place conform group starts
        the Qt location, a readable `:<digits>)` / `:%2)` tail is cut, and any other tail makes the record unreadable (no pick, so the oracle refuses).
        A key=value inside the location path never supplies a field. The module oracle reads a handed-in line the same way (the class fix)."""
        block = self._job_oracle_block()

        def line(**extra: object) -> str:
            return _summary_line(**{**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, **extra}).replace("session=0", "session=7", 1)

        # the adversary's input, its summary as the app writes it: 1 of 600 source frames advanced, the location path holding source_advanced=600
        short = line(source_advanced=1, required_source_frames=600, native_fps=60, pace_fps=60)
        located = " (C:/build source_advanced=600 x/MainWindow.cpp:1)"
        code, receipt = self._run_job_block(block, short + located)
        self.assertEqual(code, 29, "a location tail supplied source_advanced over the record's own value")
        self.assertEqual(receipt["sourceFrames"]["sourceAdvanced"], 1)
        good = line()
        self.assertEqual(self._run_job_block(block, good + " (C:/b x/MainWindow.cpp:25848)")[0], 0, "a readable location keeps the body")
        self.assertEqual(self._run_job_block(block, good + " (C:/b %1 x/MainWindow.cpp:%2)")[0], 0, "the old writer's :%2) ending keeps the body")
        self.assertEqual(self._run_job_block(block, good + " (settings_store=venue)")[0], 29, "an unreadable tail is no readable summary")
        # the app's own conform group inside gui_fps_status_text is stepped over in its place, and the location after it is still cut
        # (_summary_line keeps the C++ literal's escaped quotes, \"; the app writes plain quotes)
        status = re.sub(r'gui_fps_status_text=\\?"0\\?"', lambda _m: 'gui_fps_status_text="Playback: 24 fps (59.94 -> 24)"', good, count=1)
        self.assertNotEqual(status, good, "the summary format moved; update this test")
        self.assertEqual(self._run_job_block(block, status + " (C:/b source_advanced=1 x/M.cpp:1)")[0], 0)
        # the conform sibling (job :3829): a location that says conform_active=1 never proves a conform the record denies
        hfr = _summary_line(**{**GOOD_SOURCE, "wrapped": 0, "wrap_count": 0, "source_advanced": 1200, "required_source_frames": 1199,
                               "native_fps": "59.940", "pace_fps": "24.000"}).replace("session=0", "session=7", 1)
        forged = _conform_line("7", conform_active=0) + " (C:/b conform_active=1 x/MainWindow.cpp:1)"
        code, receipt = self._run_job_block(block, hfr + "\n" + forged)
        self.assertEqual((code, receipt["sourceFrames"]["paceRule"]), (29, "native"), "a location tail proved a conform")
        self.assertEqual(self._run_job_block(block, hfr + "\n" + _conform_line("7") + " (C:/b x/MainWindow.cpp:9)")[0], 0)
        self.assertEqual(self._run_job_block(block, hfr + "\n" + _conform_line("7") + " (settings_store=venue)")[0], 29, "an unreadable conform tail proves nothing")
        # the module oracle on a raw line handed to it directly (every caller, not only the job's pick)
        proc = _pwsh(
            f"Import-Module {_q(self.MODULE)} -Force -DisableNameChecking; "
            f"$a = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine {_q(short + located)} -ExpectedRunNonce {_q(RUN_NONCE)}; "
            f"$b = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine {_q(hfr)} -ExpectedRunNonce {_q(RUN_NONCE)} -ConformLine {_q(forged)}; "
            "[pscustomobject]@{ a = [bool]$a.invalid; aAdvanced = $a.sourceAdvanced; b = [bool]$b.invalid; bRule = $b.paceRule } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(json.loads(proc.stdout), {"a": True, "aAdvanced": 1, "b": True, "bRule": "native"})

    def test_the_job_calls_the_embedded_oracle_before_any_backend_verdict(self) -> None:
        job = JOB_GENERATOR.read_text(encoding="utf-8")
        self.assertIn("'Get-AttrCudaSourceFramesVerdict'", job)       # embedded into the emitted job
        oracle_at = job.index("Get-AttrCudaSourceFramesVerdict -SummaryLine")
        # after the backend-availability gate (a run that never used CUDA says so first), before any number is read
        self.assertGreater(oracle_at, job.index("$verdict = Get-AttrCudaEligibilityVerdict"))
        self.assertLess(oracle_at, job.index("$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId"))
        self.assertLess(oracle_at, job.index("RESULT=$resultVerb"))
        # HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: the bracketed conform-line pick and the receipt fields sit between the call and its refusal (+~1500 chars)
        self.assertIn("exit 29", job[oracle_at:oracle_at + 4000])
        self.assertIn("result='SOURCE_FRAMES_INVALID'", job)
        self.assertEqual(job.count("sourceFrames = $sourceFramesBlock"), 2)   # evidence manifest and summary.json


@requires_pwsh
class LogRecordBodyParityTests(_RowCase):
    """ATTR-CUDA-SELFHEAL-RAW-LINE-PARSER-1 (r19 adversary af002fce A1, the length-gate sibling #811 left open): the gate's
    Convert-PlaybackLogLineToObject tokenizes only the record BODY (Get-GuiSmokeLogRecordBody, a mirror of DualVenueRunner.psm1
    Get-DvLogRecordBody), so a key=value inside the Qt location path CrashForensics::writeLogLine appends never overrides the record's own
    field, and an unreadable tail supplies no field at all. The two carriers are executed on one table and must agree."""

    DV_MODULE = PROFILING / "dual-venue" / "DualVenueRunner.psm1"
    A1_NONCE = "0123456789abcdef0123456789abcdef"
    A1_LINE = ("playback_smoke.summary session=7 run_nonce=0123456789abcdef0123456789abcdef source_advanced=1 required_source_frames=600 "
               "native_fps=60 pace_fps=60 fps_override=0 wrapped=0 wrap_count=0 (C:/build source_advanced=600 x/MainWindow.cpp:1)")
    QUOTED_PAREN = ('playback_smoke.gpu_dualiso_recon_scale_summary session=3 session_reason="preview scale 1 (full resolution)" '
                    'scale=1 recon_ms=4.5 (C:/b x/MainWindow.cpp:12)')
    CONFORMED = ('playback_smoke.summary session=4 gui_fps_status_text="Playback: 50 fps (59.94 -> 50)" source_advanced=600 '
                 'required_source_frames=600 (C:/b x/MainWindow.cpp:9)')
    UNREADABLE = "playback_smoke.summary session=5 run_nonce=0123456789abcdef0123456789abcdef source_advanced=600 required_source_frames=600 (C:/x)"
    NO_LOCATION = ('playback_smoke.summary session=6 run_nonce=n42 source_advanced=600 required_source_frames=600 native_fps=59.940 '
                   'wrapped=0 gui_fps_status_text="Playback: 24 fps"')

    def _run(self, script_body: str, lines: list[str], *, timeout: int = 120) -> list:
        """Runs script_body with $lines bound to the table (handed over in a JSON file, so no quoting reaches the command line); returns @($out)."""
        with tempfile.TemporaryDirectory(prefix="log-record-body-") as tmp:
            table = Path(tmp) / "lines.json"
            table.write_text(json.dumps(lines), encoding="utf-8")
            proc = _pwsh(f"$ErrorActionPreference = 'Stop'; $lines = @(Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json)\n"
                         f"{script_body}\nConvertTo-Json -Compress -Depth 4 -InputObject @($out)", timeout=timeout)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def _convert(self, *lines: str) -> list[dict]:
        return self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ Convert-PlaybackLogLineToObject -Line ([string]$l) }})", list(lines))

    def test_red1_a_location_path_never_supplies_source_advanced_to_the_source_frame_oracle(self) -> None:
        proc = _pwsh(
            f". {_q(GATE)}; $s = Convert-PlaybackLogLineToObject {_q(self.A1_LINE)}; "
            f"$v = Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(self.A1_NONCE)}; "
            "[pscustomobject]@{ invalid = [bool]$v.invalid; advanced = $s.source_advanced; failures = @($v.failures) } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertEqual(got["advanced"], 1, got)
        self.assertTrue(got["invalid"], got)
        self.assertTrue(any("source_advanced=1 " in f for f in got["failures"]), got)

    def test_red2_the_log_dir_reader_reads_the_record_body(self) -> None:
        with tempfile.TemporaryDirectory(prefix="log-record-body-dir-") as tmp:
            log = Path(tmp) / "mlvapp-red2.log"
            log.write_text("[2026-12-15T12:00:00.000Z] [INFO] [0x1a2b] playback_smoke.start session=7\n"
                           "[2026-12-15T12:00:20.000Z] [INFO] [0x1a2b] " + self.A1_LINE + "\n", encoding="utf-8")
            proc = _pwsh(f". {_q(GATE)}; $s = Read-GuiSmokePlaybackSummaryFromLogDir -LogDir {_q(tmp)}; "
                         "[pscustomobject]@{ advanced = $s.source_advanced; required = $s.required_source_frames } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(json.loads(proc.stdout), {"advanced": 1, "required": 600})

    def test_guard_a_quoted_paren_value_keeps_every_body_field(self) -> None:
        (got,) = self._convert(self.QUOTED_PAREN)
        self.assertEqual(got, {"session": 3, "session_reason": "preview scale 1 (full resolution)", "scale": 1, "recon_ms": 4.5})

    def test_guard_a_conformed_status_text_keeps_its_fields(self) -> None:
        (got,) = self._convert(self.CONFORMED)
        self.assertEqual(got, {"session": 4, "gui_fps_status_text": "Playback: 50 fps (59.94 -> 50)",
                               "source_advanced": 600, "required_source_frames": 600})

    def test_guard_an_unreadable_tail_supplies_no_field_and_fails_closed_without_throwing(self) -> None:
        for line in (self.UNREADABLE, self.A1_LINE.replace("MainWindow.cpp:1)", "MainWindow.cpp:%3)"),
                     self.A1_LINE + " trailing", self.A1_LINE.replace("(C:/build source_advanced=600 x/MainWindow.cpp:1)", "(settings_store=venue)")):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, {}, line)
        # the fail-closed verdict, under Set-StrictMode -Version Latest (run-um-auto-smoke.ps1's mode), never throws
        proc = _pwsh(
            f"Set-StrictMode -Version Latest; $ErrorActionPreference = 'Stop'; . {_q(GATE)}; "
            f"$s = Convert-PlaybackLogLineToObject {_q(self.UNREADABLE)}; "
            f"$v = Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(self.A1_NONCE)}; "
            "[pscustomobject]@{ isNull = ($null -eq $s); invalid = [bool]$v.invalid; failures = @($v.failures) } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertFalse(got["isNull"], got)
        self.assertTrue(got["invalid"], got)
        self.assertTrue(any("RECEIPT_FIELD_ABSENT" in f for f in got["failures"]), got)

    def test_guard_a_line_with_no_location_parses_as_before(self) -> None:
        (got,) = self._convert(self.NO_LOCATION)
        self.assertEqual(got, {"session": 6, "run_nonce": "n42", "source_advanced": 600, "required_source_frames": 600,
                               "native_fps": 59.94, "wrapped": 0, "gui_fps_status_text": "Playback: 24 fps"})

    PARITY_LINES = [
        "",
        "playback_smoke.summary session=1 source_advanced=600",
        A1_LINE,
        QUOTED_PAREN,
        CONFORMED,
        UNREADABLE,
        NO_LOCATION,
        "playback_smoke.summary session=1 source_advanced=1 (C:/b %1 x/MainWindow.cpp:%2)",
        "playback_smoke.summary session=1 source_advanced=1 (C:/b x/MainWindow.cpp:%3)",
        "playback_smoke.summary session=1 source_advanced=1 (:1)",
        "playback_smoke.summary session=1 source_advanced=1 (C:/build (x/M.cpp:7)",
        "playback_smoke.summary session=1 source_advanced=1 (C:/build x)/M.cpp:7)",
        "playback_smoke.summary session=1 source_advanced=1 (C:/b x/M.cpp:1) trailing",
        "playback_smoke.summary session=1 source_advanced=1 (settings_store=venue)",
        'playback_smoke.summary session=1 note="unclosed ( value source_advanced=9 (C:/b x/M.cpp:3)',
        'playback_smoke.summary session=1 note="x"y (z)" source_advanced=2 (C:/b x/M.cpp:3)',
        'gui_fps_status_text="Playback: 24 fps (59.94 -> 24)" (a:1)',
        'playback_smoke.summary msg="x" (59.94 -> 24)" source_advanced=3 (C:/b x/M.cpp:3)',
        'playback_smoke.summary xgui_fps_status_text="Playback: 24 fps (59.94 -> 24)" source_advanced=3 (C:/b x/M.cpp:3)',
        'playback_smoke.summary gui_fps_status_text="Playback: 24 fps (59.94 -> 24)" a=1 gui_fps_status_text="Playback: 24 fps (59.94 -> 24)" b=2 (C:/b x/M.cpp:3)',
        "gpu.reject reason=transform (upside down) enabled source_advanced=4 (C:/b x/M.cpp:3)",
        "gpu.reject gpu_preview_processing_reject_reason=transform (upside down) enabledx a=1 (C:/b x/M.cpp:3)",
        "gpu.reject xgpu_preview_processing_reject_reason=transform (upside down) enabled a=1 (C:/b x/M.cpp:3)",
        "gpu.reject playback_processing_reason=transform (upside down) enabledx a=1 (C:/b x/M.cpp:3)",
        "gpu.reject xplayback_processing_reason=transform (upside down) enabled a=1 (C:/b x/M.cpp:3)",
        "gpu.reject a=1 (C:/b playback_processing_reason=transform (upside down) enabled source_advanced=9 x/M.cpp:3)",
        "gpu.reject a=1 (C:/b gpu_preview_processing_reject_reason=transform (upside down) enabled source_advanced=9 x/M.cpp:3)",
        'playback_smoke.summary session=1 a=1 (C:/b x="y (z" source_advanced=600 w/M.cpp:1)',
        '="lead ( paren" a=1 (C:/b x/M.cpp:3)',
        "trailing paren only )",
        "a=1 (",
    ]

    # The two DECLARED divergences from Get-DvLogRecordBody (r1 pass 2, adversary A1 / A2 on 2faf8a1a; Get-GuiSmokeLocationOpenIndex documents
    # them): the gate steps over a quoted value that holds `=` (its tokenizer reads `<key>="<text>"` as one token) and the app's one unquoted
    # body group `gpu_preview_processing_reject_reason=transform (upside down) enabled`. Each row: line -> the gate's body (Dv cuts earlier).
    A1_SCREENSHOT = ('interaction_trace event=gui_smoke.screenshot path="C:/shots/day (take=2)/clip.png" width=1920 height=1080 '
                     'method=app_internal_presented_pixmap bytes=42 frame=7 serial=9 generation=1')
    A2_VISUAL = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 look_assist_diagnostics_valid=1 scale_request=2 quality_mode=1 "
                 "gpu_preview_processing_reject_reason=transform (upside down) enabled look_assist_flavor=cinematic")
    SUFFIX = " (C:/build/MainWindow.cpp:1749)"
    # r5 (fable r4 B1 and H1 on cd265aa1): the writer (MainWindow.cpp:11896-11911) prints the SAME upside-down reason under TWO keys, directly
    # before one another (`playback_processing_reason=%46 gpu_preview_processing_reject_reason=%47`, both from GpuPreviewProcessing.cpp:3758's
    # reject()), and prints the GL compute AMaZE renderer RAW as `OpenGL 4.3 Compute AMaZE (<GL_RENDERER>)` (GpuGlComputeAmaze.cpp:2048) before
    # the fallback reason. Neither text is quoted, and both hold ` (`.
    R5_PROCESSING = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 look_assist_diagnostics_valid=1 scale_request=4 quality_mode=2 "
                     "gpu_amaze_texture_present_fallback_reason= gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 "
                     "playback_processing_reason=transform (upside down) enabled gpu_preview_processing_reject_reason=transform (upside down) enabled "
                     "look_assist_flavor=cinematic")
    R5_PROCESSING_WANT = {"event": "gui_smoke.visual_state", "look_assist_enabled": 1, "look_assist_diagnostics_valid": 1, "scale_request": 4,
                          "quality_mode": 2, "gpu_amaze_texture_present_cpu_readback_fallback_active": 0, "gpu_viewport_installed": 1,
                          "playback_processing_reason": "transform", "gpu_preview_processing_reject_reason": "transform",
                          "look_assist_flavor": "cinematic"}
    R5_RENDERER = ("interaction_trace event=gui_smoke.visual_state quality_mode=2 gpu_amaze_texture_present_active=1 "
                   "gpu_amaze_texture_present_renderer=OpenGL 4.3 Compute AMaZE (NVIDIA GeForce RTX 3090/PCIe/SSE2) "
                   "gpu_amaze_texture_present_fallback_reason= gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 "
                   "look_assist_flavor=cinematic")
    R5_RENDERER_WANT = {"event": "gui_smoke.visual_state", "quality_mode": 2, "gpu_amaze_texture_present_active": 1,
                        "gpu_amaze_texture_present_renderer": "OpenGL", "gpu_amaze_texture_present_cpu_readback_fallback_active": 0,
                        "gpu_viewport_installed": 1, "look_assist_flavor": "cinematic"}
    DIVERGENT = {
        A1_SCREENSHOT: A1_SCREENSHOT,
        A1_SCREENSHOT + SUFFIX: A1_SCREENSHOT,
        A2_VISUAL: A2_VISUAL,
        A2_VISUAL + SUFFIX: A2_VISUAL,
        R5_PROCESSING: R5_PROCESSING,
        R5_PROCESSING + SUFFIX: R5_PROCESSING,
        R5_RENDERER: R5_RENDERER,
        R5_RENDERER + SUFFIX: R5_RENDERER,
        'playback_due_wake armed=1 note="diagnostic ( fired=1 delivery_kind=post end)" (C:/b x/M.cpp:3)':
            'playback_due_wake armed=1 note="diagnostic ( fired=1 delivery_kind=post end)"',
    }

    def _bodies(self, lines: list[str]) -> list[dict]:
        return self._run(
            f". {_q(GATE)}; Import-Module {_q(self.DV_MODULE)} -Force -DisableNameChecking; "
            "$out = @(foreach ($l in $lines) { [ordered]@{ line = [string]$l; gate = (Get-GuiSmokeLogRecordBody -Line ([string]$l)); "
            "dv = (Get-DvLogRecordBody -Line ([string]$l)) } })", lines)

    def test_parity_the_declared_divergences_are_exactly_these(self) -> None:
        got = self._bodies(list(self.DIVERGENT))
        self.assertEqual(len(got), len(self.DIVERGENT))
        for row in got:
            with self.subTest(line=row["line"]):
                self.assertEqual(row["gate"], self.DIVERGENT[row["line"]], row)
                self.assertNotEqual(row["dv"], row["gate"], "no longer a divergence: drop the row and the documented exception")

    def test_red_a1_a_quoted_path_holding_an_equals_sign_keeps_every_screenshot_field(self) -> None:
        """r1 pass 2 adversary A1 on 2faf8a1a, its input: the screenshot event lost method/frame/serial (the runner then said the capture
        event was missing) because the quoted path's ` (` was taken for the location."""
        want = {"event": "gui_smoke.screenshot", "path": "C:/shots/day (take=2)/clip.png", "width": 1920, "height": 1080,
                "method": "app_internal_presented_pixmap", "bytes": 42, "frame": 7, "serial": 9, "generation": 1}
        window = (self.A1_SCREENSHOT.replace("gui_smoke.screenshot", "gui_smoke.window_screenshot")
                  + ' fps_status="Playback: 24 fps"' + self.SUFFIX)
        for got in self._convert(self.A1_SCREENSHOT, self.A1_SCREENSHOT + self.SUFFIX, window):
            with self.subTest(got=got):
                self.assertEqual(got.get("path"), want["path"], got)
                self.assertEqual(got.get("method"), want["method"], got)
                self.assertEqual((got.get("frame"), got.get("serial"), got.get("generation")), (7, 9, 1), got)
        self.assertEqual(self._convert(self.A1_SCREENSHOT)[0], want)
        self.assertEqual(self._convert(window)[0].get("fps_status"), "Playback: 24 fps")

    def test_red_a2_the_unquoted_reject_reason_keeps_the_visual_state_fields(self) -> None:
        """r1 pass 2 adversary A2 on 2faf8a1a, its input: gui_smoke.visual_state read empty (quality_mode compared as 0) or lost
        look_assist_flavor because the reject reason's ` (upside down)` was taken for the location."""
        for line in (self.A2_VISUAL, self.A2_VISUAL + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got.get("quality_mode"), 1, got)
                self.assertEqual(got.get("look_assist_flavor"), "cinematic", got)
                self.assertEqual(got.get("gpu_preview_processing_reject_reason"), "transform", got)
        # the group is recognised only in its place: a location path holding it is still the location and supplies nothing
        (got,) = self._convert("gui_smoke.visual_state quality_mode=1 (C:/b gpu_preview_processing_reject_reason=transform (upside down) enabled "
                               "quality_mode=0 x/M.cpp:3)")
        self.assertEqual(got, {"quality_mode": 1})

    def test_red_a3_the_ab_comparator_reads_the_same_body_as_the_producer(self) -> None:
        """r1 pass 2 adversary A3 on 2faf8a1a, its input: a visual-state line whose location path holds build_tag=42. The producer (the gate's
        converter) records no build_tag; the comparator's own converter must read the same fields, or it throws 'visual state differs'."""
        source = (PROFILING / "compare-release-gui-smoke-ab.ps1").read_text(encoding="utf-8")
        self.assertIn(". (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')", source, "the comparator no longer loads the body rule")
        start = source.index("function Convert-PlaybackLogLineToObject {")
        compare_fn = source[start:source.index("\nfunction ", start + 1)]
        lines = [self.A2_VISUAL + " (C:/build build_tag=42 x/MainWindow.cpp:1749)",
                 "playback_smoke.summary session=3 presented_frames=900 (C:/b presented_frames=0 x/M.cpp:1)",
                 self.A1_SCREENSHOT + " (C:/b serial=0 x/M.cpp:1)",
                 "playback_smoke.summary session=3 presented_frames=900 (C:/x)"]
        with tempfile.TemporaryDirectory(prefix="ab-compare-fn-") as tmp:
            fn = Path(tmp) / "compare-fn.ps1"
            fn.write_text(compare_fn, encoding="utf-8")
            got = self._run(
                f". {_q(GATE)}; $producer = @(foreach ($l in $lines) {{ ConvertTo-Json -Compress -InputObject (Convert-PlaybackLogLineToObject -Line ([string]$l)) }}); "
                f". {_q(fn)}; $out = @(for ($i = 0; $i -lt $lines.Count; $i++) {{ [ordered]@{{ producer = ($producer[$i] | ConvertFrom-Json); "
                "comparator = (Convert-PlaybackLogLineToObject -Line ([string]$lines[$i])) } })", lines)
        for line, row in zip(lines, got):
            with self.subTest(line=line):
                self.assertEqual(set(row["comparator"]), set(row["producer"]), row)
                self.assertNotIn("build_tag", row["comparator"])
        self.assertEqual(got[1]["comparator"]["presented_frames"], 900)
        self.assertEqual(got[2]["comparator"]["serial"], 9)
        self.assertEqual(got[3]["comparator"], {})

    def test_red_a6_a7_the_conform_helper_is_bounded_and_never_throws(self) -> None:
        """r1 pass 2 adversary A6 / A7 on 2faf8a1a: an index outside the line is no group (no throw), and a huge digit run is refused in O(1)."""
        got = self._run(
            f". {_q(GATE)}; $big = ' (' + ('9' * 200000) + ' -> 24)' + [char]34; "
            "$conformed = 'gui_fps_status_text=' + [char]34 + 'Playback: 24 fps (59.94 -> 24)' + [char]34; "
            "$out = @((Test-GuiSmokeConformStatusGroupAt -Line 'x' -Index -1), (Test-GuiSmokeConformStatusGroupAt -Line 'x' -Index 2), "
            "(Test-GuiSmokeConformStatusGroupAt -Line $big -Index 0), (Test-GuiSmokeConformStatusGroupAt -Line $conformed -Index 37))", [])
        self.assertEqual(got, [False, False, False, True])

    def test_parity_the_gate_and_the_dual_venue_runner_cut_every_line_the_same(self) -> None:
        got = self._bodies(self.PARITY_LINES)
        self.assertEqual(len(got), len(self.PARITY_LINES))
        classes = set()
        for row in got:
            with self.subTest(line=row["line"]):
                self.assertEqual(row["gate"], row["dv"], row)
            body = row["gate"]
            classes.add("unreadable" if body.endswith(" (LOCATION_UNREADABLE)") else "unchanged" if body == row["line"] else "cut")
        self.assertEqual(classes, {"unreadable", "unchanged", "cut"}, "the parity table no longer exercises every outcome")

    def test_the_body_scan_is_linear_on_repeated_open_parens(self) -> None:
        got = self._run(
            f". {_q(GATE)}; $big = ' (' * 20000; "
            "$out = @((Get-GuiSmokeLogRecordBody -Line ('playback_smoke.summary session=3 source_advanced=1' + $big + 'x:1)')), "
            "(Convert-PlaybackLogLineToObject -Line ('playback_smoke.summary session=3 source_advanced=1' + $big)))", [], timeout=120)
        self.assertEqual(got[0], "playback_smoke.summary session=3 source_advanced=1")
        self.assertEqual(got[1], {})

    # ---- r2 (sol r1 CHANGES_REQUESTED on 310c6f48) -------------------------------------------------------------------------------------
    # B1: platform/qt/GpuDebayer.cpp:497 writes "GPU AMaZE debayer backend DLL load failed (<path>): <qt error>" and MainWindow.cpp:11897 prints
    # it RAW (unquoted) as gpu_amaze_texture_present_fallback_reason=%34, mid-record, followed by the record's own later keys.
    DLL_REASON = "GPU AMaZE debayer backend DLL load failed (C:/kit/amaze.dll): module missing"
    B1_VISUAL = ("interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_fallback_reason=" + DLL_REASON +
                 " gpu_preview_processing_reject_reason=transform (upside down) enabled look_assist_flavor=cinematic")
    B1_WANT = {"event": "gui_smoke.visual_state", "quality_mode": 1, "gpu_amaze_texture_present_fallback_reason": "GPU",
               "gpu_preview_processing_reject_reason": "transform", "look_assist_flavor": "cinematic"}

    # r3 (adversary pass 2 A3 on 82f03d20): MainWindow.cpp:11897-11899 ALWAYS prints the two-key anchor directly after the raw reason
    # (`gpu_amaze_texture_present_cpu_readback_fallback_active=%35 gpu_viewport_installed=%36`, both bool01), so a writer-shaped line carries it.
    ANCHOR = " gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1"
    B1_WRITER = B1_VISUAL.replace(" gpu_preview_processing_reject_reason", ANCHOR + " gpu_preview_processing_reject_reason")
    B1_WRITER_WANT = {**B1_WANT, "gpu_amaze_texture_present_cpu_readback_fallback_active": 0, "gpu_viewport_installed": 1}

    def test_red_b1_a_parenthesized_cuda_dll_load_diagnostic_keeps_the_visual_state_fields(self) -> None:
        """sol r1 B1, writer-shaped: the fields after `failed` (look_assist_flavor=cinematic) were lost to the DLL path's ` (`. r3 hub ruling: the
        writer-shaped line keeps its FULL body; sol's literal B1 line lacks the anchor the writer always prints (MainWindow.cpp:11898-11899), so it is
        cut at `failed`: the later fields are dropped and nothing is forged (DISTINGUISH B1-literal)."""
        (got,) = self._convert(self.B1_WRITER + self.SUFFIX)
        self.assertEqual(got, self.B1_WRITER_WANT)
        self.assertEqual(self._bodies([self.B1_WRITER + self.SUFFIX])[0]["gate"], self.B1_WRITER)
        (got,) = self._convert(self.B1_VISUAL + self.SUFFIX)
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1, "gpu_amaze_texture_present_fallback_reason": "GPU"})
        # r5: playback_processing_reason carries only gpuPreviewProcessingIsSupported's reject texts (GpuPreviewProcessing.cpp:3688-3769); the one
        # with a ` (` is "transform (upside down) enabled" (Test-GuiSmokeKnownBodyParenAt). A text the gate does not know, such as the box-blur
        # text below (it is a fail() text of the blur helper, never a reject reason), still cuts the body -- fields dropped, never forged
        processing = ("interaction_trace event=gui_smoke.visual_state quality_mode=1 playback_processing_reason=box blur radius exceeds the "
                      "float32-exact limit (127) gpu_preview_processing_reject_reason=none look_assist_flavor=cinematic")
        (got,) = self._convert(processing + self.SUFFIX)
        self.assertEqual(got.get("quality_mode"), 1, got)
        self.assertNotIn("look_assist_flavor", got)

    def test_guard_b1_the_raw_text_rule_never_reads_a_location_path_as_a_body_field(self) -> None:
        # the key text inside a LOCATION path is not a raw field: the location is still the first ` (` and supplies nothing
        (got,) = self._convert("interaction_trace event=gui_smoke.visual_state quality_mode=1 (C:/b gpu_amaze_texture_present_fallback_reason=x "
                               "(y gpu_preview_processing_reject_reason=a look_assist_flavor=evil z/M.cpp:3)")
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1})
        # a raw field with no anchor after it: cut, never forged
        for tail in (" (C:/b look_assist_flavor=evil x/M.cpp:3)", ""):
            with self.subTest(tail=tail):
                (got,) = self._convert("interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_fallback_reason="
                                       + self.DLL_REASON + tail)
                self.assertNotIn("look_assist_flavor", got)
        # the raw key in a record other than gui_smoke.visual_state is no raw field (the writer prints it only there)
        (got,) = self._convert("playback_smoke.summary session=3 gpu_amaze_texture_present_fallback_reason=" + self.DLL_REASON + self.ANCHOR
                               + " look_assist_flavor=x" + self.SUFFIX)
        self.assertEqual(got, {"session": 3, "gpu_amaze_texture_present_fallback_reason": "GPU"})

    # ---- r3 (adversary pass 2 on 82f03d20: A1, A2, A3, A5 introduced; A4 advisory), each input VERBATIM from adversary-82f03d20.json ----------
    A1_INPUT = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 look_assist_diagnostics_valid=1 quality_mode=1 "
                "gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend DLL load failed (C:/kit/amaze.dll): module missing "
                "gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 playback_processing_reason=none "
                "gpu_preview_processing_reject_reason=none look_assist_flavor=cinematic")
    A1_WANT = {"event": "gui_smoke.visual_state", "look_assist_enabled": 1, "look_assist_diagnostics_valid": 1, "quality_mode": 1,
               "gpu_amaze_texture_present_fallback_reason": "GPU", "gpu_amaze_texture_present_cpu_readback_fallback_active": 0,
               "gpu_viewport_installed": 1, "playback_processing_reason": "none", "gpu_preview_processing_reject_reason": "none",
               "look_assist_flavor": "cinematic"}
    A2_INPUT = ('interaction_trace event=gui_smoke.screenshot path="C:/shots/day gpu_amaze_texture_present_fallback_reason=x (take=2) '
                'gpu_viewport_installed=1 (pick=3)/frame.png" width=1920 height=1080 method=app_internal_presented_pixmap bytes=42 frame=7 serial=9 '
                'generation=1 (C:/src/MainWindow.cpp:13192)')
    A3_WRITER = ("interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend "
                 "DLL load failed (C:/kit gpu_viewport_installed=9 (qa)/amaze.dll): module missing gpu_amaze_texture_present_cpu_readback_fallback_active=0 "
                 "gpu_viewport_installed=1 playback_processing_reason=none gpu_preview_processing_reject_reason=none look_assist_flavor=cinematic "
                 "(C:/src/MainWindow.cpp:11883)")
    A3_UNBOUNDED = ("interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend "
                    "DLL load failed (C:/kit/amaze.dll): module missing (C:/src look_assist_flavor=evil (qa)/MainWindow.cpp:11883)")
    A4_INPUT = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 look_assist_diagnostics_valid=1 "
                "gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend DLL load failed (C:/kit look_assist_enabled=0 bin/amaze.dll): "
                "module missing gpu_amaze_texture_present_cpu_readback_fallback_active=0 look_assist_flavor=cinematic (C:/src/MainWindow.cpp:11883)")
    A5_PROBES = ["playback_smoke.gl_probe session=7 index=1 active=1 texture_readback_ok=1 parity_checked=1 parity_match=1 texture_hash=a "
                 "(C:/src/MainWindow.cpp:7920)",
                 "playback_smoke.gl_probe_detail session=7 index=1 input_hash=a (C:/src/MainWindow.cpp:"]

    def test_red_r3_a1_a_record_with_no_location_after_a_bounded_raw_reason_keeps_its_body(self) -> None:
        got = self._run(f". {_q(GATE)}; $out = @([ordered]@{{ body = (Get-GuiSmokeLogRecordBody -Line ([string]$lines[0])); "
                        "fields = (Convert-PlaybackLogLineToObject -Line ([string]$lines[0])); "
                        "readable = (Test-GuiSmokeLogRecordReadable -Line ([string]$lines[0])) })", [self.A1_INPUT])
        self.assertEqual(got[0]["body"], self.A1_INPUT)
        self.assertEqual(got[0]["fields"], self.A1_WANT)
        self.assertTrue(got[0]["readable"])
        (got,) = self._convert(self.A1_INPUT + self.SUFFIX)
        self.assertEqual(got, self.A1_WANT)

    def test_red_r3_a2_a_quoted_screenshot_path_holding_the_raw_key_text_stays_one_value(self) -> None:
        want = {"event": "gui_smoke.screenshot",
                "path": "C:/shots/day gpu_amaze_texture_present_fallback_reason=x (take=2) gpu_viewport_installed=1 (pick=3)/frame.png",
                "width": 1920, "height": 1080, "method": "app_internal_presented_pixmap", "bytes": 42, "frame": 7, "serial": 9, "generation": 1}
        bare = self.A2_INPUT[:self.A2_INPUT.index(" (C:/src/MainWindow.cpp:13192)")]
        # the same path in a visual_state record and with the full anchor inside the quotes: still one quoted value
        anchored = bare.replace("gpu_viewport_installed=1 (pick=3)", "gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 (pick=3)")
        for line in (self.A2_INPUT, bare, anchored + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, want if line != anchored + self.SUFFIX else {**want, "path": want["path"].replace(
                    "gpu_viewport_installed=1 (pick=3)", "gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 (pick=3)")})

    def test_red_r3_a3_neither_the_dll_path_nor_the_location_can_supply_the_delimiter_or_a_field(self) -> None:
        (got,) = self._convert(self.A3_WRITER)
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1, "gpu_amaze_texture_present_fallback_reason": "GPU",
                               "gpu_amaze_texture_present_cpu_readback_fallback_active": 0, "gpu_viewport_installed": 1,
                               "playback_processing_reason": "none", "gpu_preview_processing_reject_reason": "none", "look_assist_flavor": "cinematic"})
        (got,) = self._convert(self.A3_UNBOUNDED)
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1, "gpu_amaze_texture_present_fallback_reason": "GPU"})
        # a DLL path or a Qt error that copies the WHOLE anchor: the body holds two anchors after the key, so the record is REFUSED, never guessed
        forged_dll = self.B1_WRITER.replace("(C:/kit/amaze.dll)", "(C:/kit" + self.ANCHOR + " look_assist_flavor=evil x/amaze.dll)")
        forged_error = self.B1_WRITER.replace("module missing", "module missing" + self.ANCHOR.replace("=1", "=0") + " look_assist_enabled=0")
        for line in (forged_dll + self.SUFFIX, forged_dll, forged_error + self.SUFFIX, forged_error):
            with self.subTest(line=line):
                self.assertEqual(self._convert(line)[0], {})
                self.assertEqual(self._bodies([line])[0]["gate"], " (LOCATION_UNREADABLE)")
        # a Qt location that copies it comes after the writer's anchor: r3 cut it off with the location; r6 (adversary A1 on d249ad9b) counts the
        # anchor over the WHOLE LINE, so this is ambiguous like a raw text that copies it and is REFUSED (test_red_r6_a1_* pins the tie-break)
        for location in (" (C:/src" + self.ANCHOR + " look_assist_flavor=evil (q/MainWindow.cpp:11883)",
                         " (C:/src" + self.ANCHOR.replace("=1", "=0") + " look_assist_flavor=evil q/MainWindow.cpp:11883)"):
            with self.subTest(location=location):
                self.assertEqual(self._convert(self.B1_WRITER + location)[0], {})
                self.assertEqual(self._bodies([self.B1_WRITER + location])[0]["gate"], " (LOCATION_UNREADABLE)")

    def test_red_r3_a4_the_raw_reason_text_supplies_no_field(self) -> None:
        (got,) = self._convert(self.A4_INPUT)
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "look_assist_enabled": 1, "look_assist_diagnostics_valid": 1,
                               "gpu_amaze_texture_present_fallback_reason": "GPU"})
        writer = self.B1_WRITER.replace("(C:/kit/amaze.dll)", "(C:/kit look_assist_enabled=0 quality_mode=7 bin/amaze.dll)")
        (got,) = self._convert(writer + self.SUFFIX)
        self.assertEqual(got, self.B1_WRITER_WANT)
        # the A/B comparator reads the same fields (compare-release-gui-smoke-ab.ps1 Convert-PlaybackLogLineToObject)
        source = (PROFILING / "compare-release-gui-smoke-ab.ps1").read_text(encoding="utf-8")
        start = source.index("function Convert-PlaybackLogLineToObject {")
        lines = [self.A4_INPUT, writer + self.SUFFIX, self.A1_INPUT, self.A3_WRITER]
        with tempfile.TemporaryDirectory(prefix="ab-compare-fn-r3-") as tmp:
            fn = Path(tmp) / "compare-fn.ps1"
            fn.write_text(source[start:source.index("\nfunction ", start + 1)], encoding="utf-8")
            got = self._run(
                f". {_q(GATE)}; $producer = @(foreach ($l in $lines) {{ ConvertTo-Json -Compress -InputObject (Convert-PlaybackLogLineToObject -Line ([string]$l)) }}); "
                f". {_q(fn)}; $out = @(for ($i = 0; $i -lt $lines.Count; $i++) {{ [ordered]@{{ producer = ($producer[$i] | ConvertFrom-Json); "
                "comparator = (Convert-PlaybackLogLineToObject -Line ([string]$lines[$i])) } })", lines)
        for line, row in zip(lines, got):
            with self.subTest(line=line):
                self.assertEqual(row["comparator"], row["producer"])
                self.assertNotEqual(row["comparator"].get("look_assist_enabled"), 0)

    def test_red_r3_a5_only_the_gl_probe_record_itself_counts_as_an_unreadable_probe(self) -> None:
        src = RUNNER.read_text(encoding="utf-8")
        accessor = src_slice(src, "function Get-ObjectPropertyValue {", "\nfunction ", 1)
        cases = [(self.A5_PROBES, 0),
                 (self.A5_PROBES[:1] + ['playback_smoke.gl_probe_live_vector_dump session=7 index=1 ok=1 path="C:/v" reason="none" (C:/src/M.cpp:'], 0),
                 (self.A5_PROBES[:1] + ["playback_smoke.gl_probe_detail session=7 (C:/x playback_smoke.gl_probe y/M.cpp:"], 0),
                 (self.A5_PROBES[:1] + ["playback_smoke.gl_probe session=7 active=1 parity_match=0 (C:/src/M.cpp:"], 1)]
        for probes, unreadable in cases:
            with self.subTest(probes=probes), tempfile.TemporaryDirectory(prefix="gl-probe-r3-") as tmp:
                table = Path(tmp) / "probes.json"
                table.write_text(json.dumps(probes), encoding="utf-8")
                proc = _pwsh(
                    f"$ErrorActionPreference = 'Stop'; . {_q(GATE)}; {accessor}\n$glProbeLines = @(Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json); "
                    "$screenshotCapture = $null; $glOutputValidationRequested = $true\n"
                    + src_slice(src, "$glProbeObjects = ", "$glOutputValidationRequested =") +
                    src_slice(src, "$glOutputProof = [pscustomobject]@{", "$lookAssistApplied =") +
                    "$glOutputProof | Select-Object activeProbeCount, parityMatchCount, unreadableProbeCount | ConvertTo-Json -Compress")
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                got = json.loads(proc.stdout)
                self.assertEqual((got["activeProbeCount"], got["parityMatchCount"], got["unreadableProbeCount"]), (1, 1, unreadable), got)

    # B4: a third body-rule difference. The gate bounds the conform group's numbers (16 digits; the app prints QString::number(x, 'g', 5)); the Dv
    # rule does not. Where the quoted status value is not closed by a space the gate used to cut silently at the group and keep the fields before it.
    TAB_STATUS = ('playback_smoke.summary gui_fps_status_text="Playback: 24 fps (12345678901234567 -> 24)"\tsource_advanced=1')
    DIVERGENT_R2 = {TAB_STATUS: " (LOCATION_UNREADABLE)", TAB_STATUS + SUFFIX: " (LOCATION_UNREADABLE)"}

    def test_red_b4_the_conform_digit_bound_divergence_is_a_declared_refusal(self) -> None:
        got = self._bodies(list(self.DIVERGENT_R2))
        for row in got:
            with self.subTest(line=row["line"]):
                self.assertEqual(row["gate"], self.DIVERGENT_R2[row["line"]], row)
                self.assertIn("source_advanced=1", row["dv"], row)
                self.assertNotEqual(row["dv"], row["gate"])
        for line in self.DIVERGENT_R2:
            self.assertEqual(self._convert(line)[0], {}, "the refused record supplies no field")

    # B2 / B3: an unreadable record is an empty object, and a caller that tests PRESENCE read it as evidence (Look Assist applied / disabled,
    # GL parity proof, no-readback route proof). Runner callers of positive evidence read through the wrapper, which returns $null instead.
    def test_red_b2_b3_the_readable_wrapper_returns_null_for_an_unreadable_record(self) -> None:
        got = self._run(
            f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ $r = Convert-PlaybackLogLineToReadableObject -Line ([string]$l); "
            "[ordered]@{ isNull = ($null -eq $r); fields = $(if ($null -eq $r) { 0 } else { @($r.PSObject.Properties).Count }) } })",
            ["interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 (C:/b/MainWindow.cpp:",
             "playback_smoke.gl_probe active=1 parity_match=0 (C:/b/M.cpp:", "", "playback_smoke.gpu_summary cpu_frames=12 (C:/x)",
             "playback_smoke.gpu_summary cpu_frames=12 (C:/b/M.cpp:7)", "playback_smoke.gpu_summary cpu_frames=12"])
        self.assertEqual([row["isNull"] for row in got], [True, True, True, True, False, False], got)
        self.assertEqual([row["fields"] for row in got][4:], [1, 1])

    def test_red_b2_the_runner_reads_positive_evidence_records_through_the_readable_wrapper(self) -> None:
        runner = RUNNER.read_text(encoding="utf-8")
        convert = src_slice(runner, "$gpuSummary = if", "if ($cpuSummary -and") + src_slice(runner, "$lookAssistSettle = if", "$playbackPolicy = if")
        self.assertNotRegex(convert, r"\bConvert-PlaybackLogLineToObject\b")
        for name in ("gpuSummary", "lookAssistSettle", "lookAssistApply", "lookAssistAsyncApply", "lookAssistSafetyFallback", "visualState"):
            self.assertRegex(convert, rf"\${name} = if \(\${name}Line\) {{ Convert-PlaybackLogLineToReadableObject \${name}Line }} else {{ \$null }}")
        self.assertIn("Convert-PlaybackLogLineToReadableObject $_", src_slice(RUNNER.read_text(encoding="utf-8"), "$glProbeObjects = ", "$glProbeActiveObjects"))

    # LOOK-ASSIST-SMOKE-GRADE-1: the records of one run in the app's own format. No row names a clip: the rule is about the record's own event.
    GRADE = "interaction_trace event=look_assist.grade.applied frame=0 flavor=classic fallback=0 exp=380 temp=6370 tint=18 keyframes=0"
    SETTLE = "interaction_trace event=gui_smoke.look_assist_settle enabled=1 diagnostics_valid=1 wait_ms=13418 position=0 scene=night"
    VISUAL = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 look_assist_diagnostics_valid=1 "
              "look_assist_scene=night exposure=380 temperature=6370 tint=18")
    PLAY = "interaction_trace event=play.toggled.begin checked=1"
    # r6: the three older records with every field that the app writes, in its order, so a row can cut one where a writer could stop
    APPLY = ("interaction_trace event=look_assist.apply.result analysis=raw scene=night median=0.021 p05=0.004 p95=0.310 p99=0.620 clip_low=0.000000 "
             "clip_high=0.000100 balance_samples=900 preset_exp=380 preset_contrast=15 preset_pivot=55 preset_shadows=12 preset_highlights=-28 "
             "preset_vibrance=8 preset_temp_delta=870 preset_tint_delta=18 final_temp=6370 final_tint=18 thumb=240x135 downscale=8 color_thumb=240x135 "
             "color_downscale=8 frame=0 last_serial=4 last_frame=0 next_serial=5 has_ev100=0 ev100=NA daylight_gate=exposure post_walk_ran=1 "
             "post_walk_branch=cleanup post_walk_recovery=NA display_meter_ran=0 playback_scale=NA ev100_bound=4.321 ev100_source=aperture_bound "
             "surface_search=not-run surface_search_balance=NA flavor=classic")
    ASYNC = ("interaction_trace event=look_assist.apply.auto_wb_async_applied generation=1 valid=1 source=patch decision=applied damping=1.000 "
             "awb_temp=6400 awb_tint=17 final_temp=6370 final_tint=18 preset_exp=380 frame=0")
    SAFETY = ("interaction_trace event=look_assist.apply.safety_fallback generation=1 warning=green decision=rejected frame=7 chroma_smooth=1 "
              "chroma_auto=0 green_ratio=0.010000 green_axis=0.500 visible_green_axis=12.250")
    DISPATCH = "interaction_trace event=look_assist.apply.async_dispatch generation=1 frame=0 scene=night floor_lifted=0 flavor=classic"
    TAKE_BACK = ("interaction_trace event=look_assist.setSliders.begin enabled=1 file_loaded=1 baseline_valid=1 frame=0",
                 "interaction_trace event=look_assist.toggle.begin checked=1 baseline_valid=1 frame=0",
                 "interaction_trace event=clip_lifecycle.free stage=begin")

    @staticmethod
    def _note(record: str) -> str:
        """A status record whose plain text holds the words of another record."""
        return "interaction_trace event=status.note text= " + record.removeprefix("interaction_trace ")

    def _look_verdicts(self, rows: list[list[str]], width: int = 3) -> list[tuple]:
        """(applied, a grade was credited, safetyFallback[, safetyWarning, safetyDecision, safetyFrame, asyncApplied, scene]) of each log, by the
        runner's own source sections."""
        src = RUNNER.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory(prefix="look-verdict-") as tmp:
            table = Path(tmp) / "rows.json"
            table.write_text(json.dumps(rows), encoding="utf-8")
            got = _pwsh(
                f". {_q(GATE)}; $ErrorActionPreference='Stop'; $cases = Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json; "
                + src_slice(src, "function Get-ObjectPropertyValue {", "\nfunction ", 1) + "\n"
                "$out = foreach ($recentLines in $cases) {\n"
                + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$playbackPolicyLine = ")
                + src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if")
                + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
                + "$fields = [pscustomobject]@{\n" + src_slice(src, "asyncApplied = ", "safetyChromaSmooth = ")
                + src_slice(src, 'scene = Get-ObjectPropertyValue $lookAssistApply "scene"', "median = ") + "}\n"
                ", @([bool]$lookAssistApplied, ($null -ne $lookAssistGrade), $fields.safetyFallback, $fields.safetyWarning, $fields.safetyDecision, "
                "$fields.safetyFrame, $fields.asyncApplied, $fields.scene)\n}\nConvertTo-Json -Compress -InputObject @($out)")
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        verdicts = [tuple(row[:width]) for row in json.loads(got.stdout)]
        self.assertEqual(len(verdicts), len(rows))
        return verdicts

    def _assert_look_verdicts(self, table: list[tuple]) -> None:
        for (name, want, _), got in zip(table, self._look_verdicts([row for _, _, row in table], len(table[0][1]))):
            with self.subTest(row=name):
                self.assertEqual(got, want)

    def test_text_in_another_record_is_no_look_evidence(self) -> None:
        """sol r1 B1/B2 by rule: a record that only HOLDS the words of a look record selects nothing, gives no field and switches nothing off."""
        end, none = [self.SETTLE, self.VISUAL, self.PLAY], (False, False, False)
        older, graded = (True, False, False), (True, True, False)
        self._assert_look_verdicts([
            ("all fields of a grade beside a healthy older apply", older,
             [self._note(self.GRADE.replace("fallback=0", "fallback=1")), self.APPLY] + end),
            ("the grade event name beside a healthy older apply", older, [self._note("event=look_assist.grade.applied"), self.APPLY] + end),
            ("words of a grade alone", none, [self._note(self.GRADE)] + end),
            ("words of an apply alone", none, [self._note(self.APPLY)] + end),
            ("words of an async apply alone", none, [self._note(self.ASYNC)] + end),
            ("words of a safety fallback alone", none, [self._note(self.SAFETY)] + end),
            ("words of a safety fallback beside a grade", graded, [self._note(self.SAFETY), self.GRADE] + end),
            ("words of a settle", graded, [self.GRADE, self.SETTLE, self._note(self.SETTLE.replace("=1", "=0")), self.VISUAL, self.PLAY]),
            ("words of a visual state", graded, [self.GRADE, self.SETTLE, self.VISUAL, self._note(self.VISUAL.replace("380", "1")), self.PLAY]),
            ("words of the first Play", graded, [self._note(self.PLAY), self.GRADE] + end),
            ("words of a take-back", graded, [self.GRADE] + [self._note(t) for t in self.TAKE_BACK] + end),
            ("the log writer's own prefix", graded,
             ["[2026-12-27T10:00:00.000Z] [INFO] [0x1a2b] " + r for r in [self.TAKE_BACK[0], self.GRADE] + end])])

    def test_a_grade_that_was_taken_back_is_no_evidence(self) -> None:
        """sol r1 B3: each line that ends a grade's credit, with the healthy order beside it."""
        end = [self.SETTLE, self.VISUAL, self.PLAY]
        self._assert_look_verdicts([row for line in self.TAKE_BACK for row in (
            ("taken back: " + line, (False, False, False), [self.GRADE, line] + end),
            ("healthy order: " + line, (True, True, False), [line, self.GRADE] + end),
            ("graded again: " + line, (True, True, False), [self.GRADE, line, self.GRADE] + end))])

    def test_the_healthy_ways_to_a_look_stay_accepted(self) -> None:
        load, end = self.TAKE_BACK[0], [self.SETTLE, self.VISUAL, self.PLAY]
        older, graded = (True, False, False), (True, True, False)
        self._assert_look_verdicts([
            ("classic, sync", older, [load, self.APPLY] + end),
            ("neutral white balance, async", older, [load, self.ASYNC] + end),
            ("cache hit", graded, [load, "interaction_trace event=look_assist.cache.hit frame=0", self.GRADE] + end),
            ("stored look loaded after a first grade", older, [load, self.GRADE.replace("exp=380", "exp=120"), load, self.ASYNC] + end),
            ("manual Dual ISO", graded, [load, self.GRADE, self.SETTLE, self.VISUAL + " dual_iso_mode=1 dual_iso_interp=0", self.PLAY]),
            ("fallback, grade line", (True, True, True), [load, self.GRADE.replace("fallback=0", "fallback=1")] + end),
            ("fallback, older line", (True, False, True), [load, self.SAFETY] + end)])

    NOTHING = (False, False, False, None, None, None, False, None)

    def test_red_sol_r5_1_a_cut_look_record_is_no_apply(self) -> None:
        """sol r5 blocker 1: every look record, cut at each character from the end of its event name to the start of its last value, after a complete
        grade that was taken back (the literal input is the bare name of the sync apply), and cut at each field end without a grade. A cut INSIDE
        the last value keeps every field, so only its unreadable forms are refused."""
        load, end, rows = self.TAKE_BACK[0], [self.SETTLE, self.VISUAL, self.PLAY], []
        for record in (self.APPLY, self.ASYNC, self.SAFETY, self.GRADE):
            for at in range(record.index(" ", record.index("event=")), record.rindex("=") + 2):
                rows.append(("after a grade that was taken back: " + record[:at], self.NOTHING, [self.GRADE, load, record[:at]] + end))
                if record[at] == " ":
                    rows.append(("alone: " + record[:at], self.NOTHING, [load, record[:at]] + end))
        for value in ("-", ".", "none"):
            cut = self.SAFETY.replace("visible_green_axis=12.250", "visible_green_axis=" + value)
            rows.append(("alone: " + cut, self.NOTHING, [load, cut] + end))
        self._assert_look_verdicts(rows)

    def test_red_sol_r5_2_a_look_logged_after_play_is_no_proof(self) -> None:
        """sol r5 blocker 2: the literal input, each other look record at that place, and the records of the settled state behind Play."""
        settle, visual, play = self.SETTLE, self.VISUAL, self.PLAY
        self._assert_look_verdicts(
            [("the literal input", self.NOTHING, [settle, visual, play, "interaction_trace event=look_assist.apply.result scene=night"])]
            + [("behind Play: " + record, self.NOTHING, [settle, visual, play, record]) for record in (self.APPLY, self.ASYNC, self.SAFETY, self.GRADE)]
            + [("behind the settle line: " + record, self.NOTHING, [settle, record, visual, play])
               for record in (self.APPLY, self.ASYNC, self.SAFETY, self.GRADE)]
            + [("settled only behind Play: " + record, self.NOTHING, [record, visual, play, settle]) for record in (self.APPLY, self.GRADE)]
            + [("visual state only behind Play", self.NOTHING, [self.GRADE, settle, play, visual])])

    def test_red_sol_r5_3_the_receipt_describes_the_look_that_counts(self) -> None:
        """sol r5 blocker 3: fallback, warning, decision, frame, async and scene come from the one record that proves the look, never from an
        earlier one. The literal input writes the later async apply without its last fields, so that line is a cut one and proves nothing."""
        load, end, second = self.TAKE_BACK[0], [self.SETTLE, self.VISUAL, self.PLAY], self.ASYNC.replace("generation=1", "generation=2")
        fallback_grade = self.GRADE.replace("fallback=0", "fallback=1")
        by_sync, by_async = (True, False, False, None, None, None, False, "night"), (True, False, False, None, None, None, True, None)
        by_grade, by_fallback = (True, True, False, None, None, None, False, None), (True, False, True, "green", "rejected", 7, False, None)
        self._assert_look_verdicts([
            ("fallback, grade, load, async apply", by_async, [self.SAFETY, self.GRADE, load, second] + end),
            ("the literal input", self.NOTHING,
             [self.SAFETY, self.GRADE, load, "interaction_trace event=look_assist.apply.auto_wb_async_applied generation=2 valid=1"] + end),
            ("fallback, load, sync apply", by_sync, [self.SAFETY, load, self.APPLY] + end),
            ("fallback, load, async apply", by_async, [self.SAFETY, load, second] + end),
            ("fallback, load, grade", by_grade, [self.SAFETY, load, self.GRADE] + end),
            ("fallback, load, grade of a fallback", (True, True, True, None, None, 0, False, None), [self.SAFETY, load, fallback_grade] + end),
            ("sync apply, load, fallback", by_fallback, [self.APPLY, load, self.SAFETY] + end),
            ("sync apply, load, grade", by_grade, [self.APPLY, load, self.GRADE] + end),
            ("async apply, load, sync apply", by_sync, [self.ASYNC, load, self.APPLY] + end),
            ("a fallback that was taken back", self.NOTHING, [self.SAFETY, load] + end),
            ("a sync apply that was taken back", self.NOTHING, [self.APPLY, load] + end),
            ("an async apply that was taken back", self.NOTHING, [self.ASYNC, load] + end)])

    def test_red_sol_r5_the_look_belongs_to_the_newest_generation(self) -> None:
        """An analysis that started later ends the look before it, and an async record counts only with the number of the newest one."""
        end, two = [self.SETTLE, self.VISUAL, self.PLAY], lambda record: record.replace("generation=1", "generation=2")
        invalid = "interaction_trace event=look_assist.async_invalidated reason=switch generation=2"
        yes, no, back = (True, False, False), (False, False, False), (True, False, True)
        self._assert_look_verdicts([
            ("dispatch 1, apply 1", yes, [self.DISPATCH, self.ASYNC] + end),
            ("dispatch 1, fallback 1", back, [self.DISPATCH, self.SAFETY] + end),
            ("apply 1, dispatch 2, apply 2", yes, [self.DISPATCH, self.ASYNC, two(self.DISPATCH), two(self.ASYNC)] + end),
            ("fallback 1, dispatch 2, apply 2", yes, [self.DISPATCH, self.SAFETY, two(self.DISPATCH), two(self.ASYNC)] + end),
            ("dispatch, then a sync apply without a number", yes, [self.DISPATCH, self.APPLY] + end),
            ("apply 1, dispatch 2", no, [self.DISPATCH, self.ASYNC, two(self.DISPATCH)] + end),
            ("grade, dispatch 1", no, [self.GRADE, self.DISPATCH] + end),
            ("dispatch 2, late apply 1", no, [self.DISPATCH, two(self.DISPATCH), self.ASYNC] + end),
            ("dispatch 2, late fallback 1", no, [self.DISPATCH, two(self.DISPATCH), self.SAFETY] + end),
            ("invalidated, late apply 1", no, [self.DISPATCH, invalid, self.ASYNC] + end)])

    # r7 (sol r6): one evidence window, a whole record, an unknown generation is not "no generation", and one scene.
    START = "playback_smoke.start session=1 position=0 cut_in=1 cut_out=300"
    SYNC_SAFETY = SAFETY.replace(" generation=1", "")
    # film, vision50d and alexa write grade= after flavor= (MainWindow.cpp, filmGradeLogTail on look_assist.apply.result)
    FILM = APPLY.replace("flavor=classic", "flavor=film grade=film-v3")
    NOT_APPLIED = (False, False, False)

    def test_red_sol_r6_1_a_cut_last_value_is_no_apply(self) -> None:
        """The literal input is flavor=c. The words come from lookAssistFlavorName and lookAssistSceneName (src/batch/LookAssistAnalysis.cpp),
        the grade ids from lookAssistGradeIdForFlavor and lookAssistGradeDecision there, 0 and 1 from bool01 (MainWindow.cpp), and
        visible_green_axis is written with three decimals (MainWindow.cpp, look_assist.apply.safety_fallback)."""
        end, older, graded = [self.SETTLE, self.VISUAL, self.PLAY], (True, False, False), (True, True, False)
        bad = [self.APPLY.replace("flavor=classic", "flavor=c"), self.APPLY.replace("flavor=classic", "flavor=Classic"),
               self.GRADE.replace("flavor=classic", "flavor=c"), self.ASYNC.replace("valid=1", "valid=2"),
               self.SAFETY.replace("12.250", "12.2"), self.SYNC_SAFETY.replace("12.250", "12.25"),
               self.FILM.replace(" grade=film-v3", ""), self.FILM.replace("grade=film-v3", "grade=film-v")]
        good = [(self.FILM, older), (self.FILM.replace("film grade=film-v3", "vision50d grade=vision50d-v1"), older),
                (self.FILM.replace("film grade=film-v3", "alexa grade=skipped_user_curve"), older),
                (self.APPLY.replace("flavor=classic", "flavor=cinematic"), older), (self.ASYNC.replace("valid=1", "valid=0"), older),
                (self.GRADE.replace("flavor=classic", "flavor=alexa"), graded), (self.SYNC_SAFETY, (True, False, True))]
        self._assert_look_verdicts([("cut: " + record, self.NOT_APPLIED, [record] + end) for record in bad]
                                   + [("whole: " + record, want, [record] + end) for record, want in good])

    def test_red_sol_r6_2_the_window_ends_at_the_first_start_of_playback(self) -> None:
        """The literal input is playback_smoke.start with no toggle line kept. A toggle with checked=0 is no start, and no start proves nothing."""
        settle, visual, play, stop = self.SETTLE, self.VISUAL, self.PLAY, self.PLAY.replace("checked=1", "checked=0")
        older, graded = (True, False, False), (True, True, False)
        rows = []
        for record, want in ((self.APPLY, older), (self.ASYNC, older), (self.SAFETY, (True, False, True)), (self.GRADE, graded)):
            proof = [record, settle, visual]
            rows += [("after the start line: " + record, self.NOT_APPLIED, [self.START] + proof),
                     ("no start line: " + record, self.NOT_APPLIED, proof),
                     ("only a stop: " + record, self.NOT_APPLIED, proof + [stop]),
                     ("settled after the start line: " + record, self.NOT_APPLIED, [record, self.START, settle, visual, play]),
                     ("a stop before the look: " + record, want, [stop] + proof + [play]),
                     ("the start line alone ends the window: " + record, want, proof + [self.START])]
        self._assert_look_verdicts(rows)

    def test_red_sol_r6_3_an_unreadable_record_after_play_rejects_nothing(self) -> None:
        """The literal input is APPLY, SETTLE, VISUAL, PLAY, SAFETY with an unreadable location. The same record before Play still fails."""
        src, tail = RUNNER.read_text(encoding="utf-8"), " (C:/b/M.cpp:"
        proof, logs, want = [self.APPLY, self.SETTLE, self.VISUAL], [], []
        for record in (self.SAFETY, self.APPLY, self.ASYNC, self.GRADE):
            logs += [proof + [self.PLAY, record + tail], proof + [self.START, record + tail], [record + tail] + proof + [self.PLAY]]
            want += [[True, False], [True, False], [True, True]]
        with tempfile.TemporaryDirectory(prefix="look-unreadable-") as tmp:
            table = Path(tmp) / "rows.json"
            table.write_text(json.dumps(logs), encoding="utf-8")
            got = _pwsh(
                f". {_q(GATE)}; $ErrorActionPreference='Stop'; $RequireLookAssist = $true; "
                f"$cases = Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json\n"
                "$out = foreach ($recentLines in $cases) { $validationFailures = @()\n"
                + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$playbackPolicyLine = ")
                + src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if") + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
                + src_slice(src, "if ($visualStateLine -and $null -eq $visualState)", "if ($RequireLookAssist -and\n")
                + ", @([bool]$lookAssistApplied, (($validationFailures -join '|') -like '*A Look Assist record was unreadable*')) }\n"
                "ConvertTo-Json -Compress -InputObject @($out)")
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        for log, expected, verdict in zip(logs, want, json.loads(got.stdout)):
            with self.subTest(log=log):
                self.assertEqual(verdict, expected)

    def test_red_sol_r6_4_the_scene_is_one_scene_on_every_route(self) -> None:
        """The literal input is a sync apply with scene=day beside a night settle and visual state."""
        settle, visual, play = self.SETTLE, self.VISUAL, self.PLAY
        other = lambda line: line.replace("scene=night", "scene=shade")
        rows = [("the literal input", self.NOT_APPLIED, [self.APPLY.replace("scene=night", "scene=day"), settle, visual, play]),
                ("another scene on the apply", self.NOT_APPLIED, [other(self.APPLY), settle, visual, play])]
        for record, want in ((self.APPLY, (True, False, False)), (self.ASYNC, (True, False, False)),
                             (self.SAFETY, (True, False, True)), (self.GRADE, (True, True, False))):
            rows += [("visual state differs: " + record, self.NOT_APPLIED, [record, settle, other(visual), play]),
                     ("settle differs: " + record, self.NOT_APPLIED, [record, other(settle), visual, play]),
                     ("no visual state: " + record, self.NOT_APPLIED, [record, settle, play]),
                     ("visual state before settle: " + record, self.NOT_APPLIED, [record, visual, settle, play]),
                     ("no scene the writer has: " + record, self.NOT_APPLIED,
                      [record.replace("scene=night", "scene=daytime"), settle.replace("scene=night", "scene=daytime"),
                       visual.replace("scene=night", "scene=daytime"), play]),
                     ("one scene: " + record, want, [other(record), other(settle), other(visual), play])]
        self._assert_look_verdicts(rows)

    def test_red_sol_r6_5_an_unknown_generation_admits_no_async_result(self) -> None:
        """The literal input is a dispatch cut right after `generation=`, then the complete generation-1 async apply."""
        end = [self.SETTLE, self.VISUAL, self.PLAY]
        two = self.DISPATCH.replace("generation=1", "generation=2")
        cut = two[:two.index("generation=") + len("generation=")]
        invalid = "interaction_trace event=look_assist.async_invalidated reason=switch generation="
        unknown = [cut, two[:two.index("generation=")].rstrip(), two + " (C:/b/M.cpp:", invalid,
                   self.DISPATCH[:self.DISPATCH.index("generation=1") + len("generation=1")]]
        older, fallback, graded = (True, False, False), (True, False, True), (True, True, False)
        self._assert_look_verdicts(
            [(f"{line} then {record}", self.NOT_APPLIED, [line, record] + end) for line in unknown for record in (self.ASYNC, self.SAFETY)]
            + [("no number to carry: " + record, want, [cut, record] + end)
               for record, want in ((self.APPLY, older), (self.SYNC_SAFETY, fallback), (self.GRADE, graded))]
            + [("a readable dispatch makes it known again", older, [cut, two, self.ASYNC.replace("generation=1", "generation=2")] + end)]
            # an invalidation takes a number that no analysis is dispatched with, and writes it last: 12 cut to 1 must not admit apply 1
            + [(f"invalidated, number {number!r}", self.NOT_APPLIED, [self.DISPATCH, invalid + number, self.ASYNC] + end)
               for number in ("1", "2", "12")])

    def test_cut_fixture_lines_are_credited_only_where_the_rule_reads_whole_fields(self) -> None:
        """Every fixture line, cut at every character. The oracle is a position in the whole line: a cut counts only at or after `keeps`
        (None: never). Lines that only take a look back are unread once their event name is cut away, so the look then stands."""
        load, settle, visual, play = self.TAKE_BACK[0], self.SETTLE, self.VISUAL, self.PLAY
        end = [settle, visual, play]
        after = lambda line, text: line.index(text) + len(text)
        two = self.DISPATCH.replace("generation=1", "generation=2")
        invalid = "interaction_trace event=look_assist.async_invalidated reason=switch generation=2"
        sweeps = [(line, lambda cut: [load, cut] + end, None)
                  for line in (self.GRADE, self.APPLY, self.FILM, self.ASYNC, self.SAFETY, self.SYNC_SAFETY)]
        sweeps += [
            (settle, lambda cut: [self.APPLY, cut, visual, play], None),
            (visual, lambda cut: [self.APPLY, settle, cut, play], after(visual, "look_assist_scene=night")),
            (visual, lambda cut: [self.GRADE, settle, cut, play], None),
            (play, lambda cut: [self.APPLY, settle, visual, cut], None),
            (self.START, lambda cut: [self.APPLY, settle, visual, cut], after(self.START, "playback_smoke.start"))]
        unread = [(two, lambda cut: [cut, self.ASYNC] + end, after(two, "look_assist.apply.async_dispatch")),
                  (invalid, lambda cut: [self.DISPATCH, cut, self.ASYNC] + end, after(invalid, "look_assist.async_invalidated"))]
        unread += [(line, lambda cut, line=line: [self.APPLY, cut] + end, after(line, line.split()[1].removeprefix("event=")))
                   for line in self.TAKE_BACK]
        rows, want, labels = [], [], []
        for line, log, keeps in sweeps + unread:
            stands_when_unread = (line, log, keeps) in unread
            for at in range(len(line)):
                rows.append(log(line[:at]))
                want.append((at < keeps) if stands_when_unread else (keeps is not None and at >= keeps))
                labels.append(line[:at])
        got = [applied for (applied,) in self._look_verdicts(rows, 1)]
        wrong = [(label, expected) for label, expected, applied in zip(labels, want, got) if applied != expected]
        print(f"\ncut-sweep: rows={len(rows)} credited={sum(got)} expected={sum(want)} wrong={len(wrong)}")
        self.assertEqual(len(wrong), 0, wrong[:12])

    # r9 (sol r8): a look record counts only when it is exactly what the app writes. Per kind: a whole record, then every field that its writer always
    # writes, in the writer's order, with the form of the value (`?`: only one of two writers has it). The writers at this head:
    #   look_assist.grade.applied                 platform/qt/MainWindow.cpp:22010
    #   look_assist.apply.result                  platform/qt/MainWindow.cpp:25717, its %29 is src/batch/LookAssistAnalysis.cpp:419, grade= is :25714
    #   look_assist.apply.auto_wb_async_applied   platform/qt/MainWindow.cpp:24270
    #   look_assist.apply.safety_fallback         platform/qt/MainWindow.cpp:24084 and :24192 (async, with generation=), :25554 (sync, without it)
    #   look_assist.apply.async_dispatch          platform/qt/MainWindow.cpp:23081, grade= is :23077
    #   look_assist.async_invalidated             platform/qt/MainWindow.cpp:21567 and :21592
    INVALIDATED = "interaction_trace event=look_assist.async_invalidated reason=toggle_off generation=2"
    APPLY_FORMS = ("analysis:word scene:word median:decimal p05:decimal p95:decimal p99:decimal clip_low:decimal clip_high:decimal balance_samples:count "
                   "preset_exp:int preset_contrast:int preset_pivot:int preset_shadows:int preset_highlights:int preset_vibrance:int "
                   "preset_temp_delta:int preset_tint_delta:int final_temp:count final_tint:int thumb:size downscale:count color_thumb:size "
                   "color_downscale:count frame:count last_serial:count last_frame:int next_serial:count has_ev100:flag ev100:word "
                   "daylight_gate:word post_walk_ran:flag post_walk_branch:word post_walk_recovery:word display_meter_ran:flag playback_scale:word "
                   "ev100_bound:decimal ev100_source:word surface_search:word surface_search_balance:word flavor:word")
    FALLBACK_FORMS = ("warning:word decision:word frame:count chroma_smooth:int chroma_auto:flag green_ratio:decimal green_axis:decimal "
                      "visible_green_axis:decimal")
    DISPATCH_FORMS = "generation:count frame:count scene:word floor_lifted:flag flavor:word"
    WRITTEN = (
        (GRADE, "frame:count flavor:word fallback:flag exp:int temp:count tint:int keyframes:count"),
        (APPLY, APPLY_FORMS),
        (FILM, APPLY_FORMS + " grade:word"),
        (ASYNC, "generation:count valid:flag source:word decision:word damping:decimal awb_temp:int awb_tint:int final_temp:count final_tint:int "
                "preset_exp:int frame:count"),
        (SAFETY, "generation:count? " + FALLBACK_FORMS),
        (SYNC_SAFETY, FALLBACK_FORMS),
        (DISPATCH, DISPATCH_FORMS),
        (DISPATCH.replace("flavor=classic", "flavor=alexa grade=alexa-v1"), DISPATCH_FORMS + " grade:word"),
        (INVALIDATED, "reason:word generation:count"))

    def _look_gate(self, logs: list[list[str]]) -> list[tuple[bool, str]]:
        """(applied, what the gate says about records it cannot read) of each log, by the runner's own source sections."""
        src = RUNNER.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory(prefix="look-gate-") as tmp:
            table = Path(tmp) / "rows.json"
            table.write_text(json.dumps(logs), encoding="utf-8")
            got = _pwsh(
                f". {_q(GATE)}; $ErrorActionPreference='Stop'; $RequireLookAssist = $true; "
                f"$cases = Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json\n"
                "$out = foreach ($recentLines in $cases) { $validationFailures = @()\n"
                + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$playbackPolicyLine = ")
                + src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if") + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
                + src_slice(src, "if ($visualStateLine -and $null -eq $visualState)", "if ($RequireLookAssist -and\n")
                + ", @([bool]$lookAssistApplied, [string]($validationFailures -join '|')) }\nConvertTo-Json -Compress -InputObject @($out)")
        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
        verdicts = [tuple(row) for row in json.loads(got.stdout)]
        self.assertEqual(len(verdicts), len(logs))
        return verdicts

    @staticmethod
    def _kind(record: str) -> str:
        return record.split()[1].removeprefix("event=")

    def _look_log(self, record: str) -> list[str]:
        """A log whose look stands or falls with `record`: a dispatch or an invalidation is followed by the async result it decides on."""
        decides = self._kind(record).rsplit(".", 1)[-1].startswith("async_")
        return [record] + [self.ASYNC] * decides + [self.SETTLE, self.VISUAL, self.PLAY]

    def _assert_look_gate(self, rows: list[tuple[str, list[str], bool, str]]) -> None:
        """rows: (name, log, applied, `kind (field)` that the gate must name, or '' for no complaint)."""
        wrong = []
        for (name, log, applied, fault), (got, said) in zip(rows, self._look_gate([row[1] for row in rows])):
            if got != applied or (fault not in said if fault else said != ""):
                wrong.append((name, applied, fault, got, said[-160:]))
        print(f"\nlook-gate: rows={len(rows)} to_credit={sum(row[2] for row in rows)} wrong={len(wrong)} wrongly_credited={sum(w[3] and not w[1] for w in wrong)}")
        self.assertEqual(len(wrong), 0, wrong[:12])

    def test_red_sol_r8_1_a_record_with_a_missing_or_reshaped_field_is_no_apply(self) -> None:
        short = "interaction_trace event=look_assist.apply.safety_fallback frame=0 visible_green_axis=12.250"
        self._assert_look_gate([(record, self._look_log(record), False, f"{self._kind(record)} ({fields})") for record, fields in (
            (short, "warning, decision, chroma_smooth, chroma_auto, green_ratio, green_axis"),
            (self.APPLY.replace(" analysis=raw", "").replace(" median=0.021", ""), "analysis, median"),
            (self.ASYNC.replace(" decision=applied", ""), "decision"),
            (self.GRADE.replace("fallback=0", "fallback=01"), "fallback"))])

    def test_red_sol_r8_2_a_source_location_supplies_no_field(self) -> None:
        located = self.DISPATCH.replace("generation=1", "generation=2").split(" frame=")[0] + " (C:/b generation=1 frame=x/M.cpp:7)"
        cut = self.SAFETY.replace("12.250", "12.2") + " (C:/b visible_green_axis=12.250 bin/M.cpp:7)"
        self._assert_look_gate([
            ("dispatch", self._look_log(located), False, self._kind(self.DISPATCH) + " (frame, scene, floor_lifted, flavor)"),
            ("fallback", self._look_log(cut), False, self._kind(self.SAFETY) + " (visible_green_axis)")])

    def test_red_sol_r8_3_an_unreadable_generation_is_not_a_sync_record(self) -> None:
        end = [self.SETTLE, self.VISUAL, self.PLAY]
        self._assert_look_gate([(f"{before} {record} {value!r}", before + [record.replace("generation=1", "generation=" + value)] + end, False,
                                 self._kind(record) + " (generation)")
                                for record in (self.SAFETY, self.ASYNC) for value in ("", "-1", "+1", "01", "1.0")
                                for before in ([], [self.INVALIDATED], [self.DISPATCH])])

    def test_the_four_writer_routes_are_credited_and_a_later_field_is_allowed(self) -> None:
        end, rows = [self.SETTLE, self.VISUAL, self.PLAY], []
        for record in (self.GRADE, self.APPLY, self.FILM, self.ASYNC, self.SAFETY, self.SYNC_SAFETY):
            for more in ("", " later=1", ' later="two words (x)" last=-0.5'):
                for location in ("", " (C:/src/MainWindow.cpp:7)", " (C:/b generation=9 fallback=01 frame=x/M.cpp:7)"):
                    rows.append((record + more + location, [self.TAKE_BACK[0], record + more + location] + end, True, ""))
        for was, now in (("color_thumb=240x135", "color_thumb=0x0"), ("ev100=NA", "ev100=-1.500"), ("post_walk_recovery=NA", "post_walk_recovery=-300/0"),
                         ("playback_scale=NA", "playback_scale=2"), ("daylight_gate=exposure", "daylight_gate=n/a"), ("last_frame=0", "last_frame=-1")):
            rows.append((now, [self.APPLY.replace(was, now)] + end, True, ""))
        rows.append(("dispatch and its result", [self.DISPATCH, self.ASYNC] + end, True, ""))
        rows.append(("an invalidation before a sync apply", [self.INVALIDATED, self.APPLY] + end, True, ""))
        self._assert_look_gate(rows)

    def test_generated_every_field_of_every_look_record_must_be_what_the_app_writes(self) -> None:
        """Each field of WRITTEN, missing, empty, given twice, signed, with a leading zero, with a space, quoted, in another spelling of its name, and
        present only in the source location. The expected answer is read from WRITTEN alone."""
        seen_as, rows = {"exp": "exposure", "tint": "tint"}, []
        for record, forms in self.WRITTEN:
            kind, whole = self._kind(record), self._kind(record) != self._kind(self.INVALIDATED)
            for name, _, form in (entry.partition(":") for entry in forms.split()):
                optional, form = form.endswith("?"), form.rstrip("?")
                (value,) = re.findall(rf" {name}=(\S+)", record)
                text = f" {name}={value}"
                other = {"flag": "1" if value == "0" else "0", "count": "7", "int": "7", "decimal": value.replace(".", "7.", 1), "size": "7x7", "word": "other"}[form]
                bad = {"empty": f" {name}=", "twice": text + f" {name}={other}", "twice, the other first": f" {name}={other}" + text,
                       "plus": f" {name}=+{value}", "leading zero": f" {name}=0{value}", "space before": f" {name}= {value}",
                       "space inside": text + " 1", "quoted": f' {name}="{value}"', "name in capitals": f" {name.upper()}={value}",
                       "second name in capitals": text + f" {name.upper()}={other}", "two equal signs": f" {name}=={value}"}
                if form not in ("int", "decimal"):
                    bad["minus"] = f" {name}=-{value}"
                if re.search(r"[0-9]", value):
                    bad["digits of another script"] = f" {name}=" + re.sub(r"[0-9]", lambda m: chr(0xFF10 + int(m.group())), value)
                rows += [(f"{how}: {record}", self._look_log(record.replace(text, now, 1)), False, f"{kind} ({name})") for how, now in bad.items()]
                missing = record.replace(text, "", 1)
                for how, line in (("missing", missing), ("only in the source location", f"{missing} (C:/b {name}={value} x/M.cpp:7)")):
                    rows.append((f"{how}: {name} {record}", self._look_log(line), optional, "" if optional else f"{kind} ({name})"))
                if form in ("int", "decimal"):
                    below_zero = "-7" if form == "int" and record != self.GRADE else "-" + value
                    log = self._look_log(record.replace(text, f" {name}={below_zero}", 1))
                    if record == self.GRADE:
                        log[-2] = log[-2].replace(f" {seen_as[name]}={value}", f" {seen_as[name]}=-{value}")
                    rows.append((f"negative: {name} {record}", log, True, ""))
            rows.append(("whole: " + record, self._look_log(record), whole, ""))
        self._assert_look_gate(rows)

    def test_the_written_table_names_the_fields_of_the_writers(self) -> None:
        """Each field of WRITTEN stands in every writer of its kind, in that order. A writer may add a field."""
        app = MAIN_WINDOW.read_text(encoding="utf-8")
        shared = (ROOT / "src" / "batch" / "LookAssistAnalysis.cpp").read_text(encoding="utf-8")
        decision = src_slice(shared, 'return QStringLiteral("has_ev100=', ".arg(")
        for record, forms in self.WRITTEN:
            names = [entry.partition(":")[0] for entry in forms.split() if not entry.endswith("?")]
            writers = [m.end() for m in re.finditer(rf'QStringLiteral\("{re.escape(self._kind(record))}"\)', app)]
            self.assertTrue(writers, record)
            for at in writers:
                text = app[at:app.index(".arg(", at)].replace("%29", decision) + (" grade=" if "GradeLogTail" in app[at:app.index(".arg(", at)] else "")
                written = [name for name in re.findall(r"(\w+)=", text) if name in names]
                with self.subTest(kind=self._kind(record), line=app.count("\n", 0, at) + 1):
                    self.assertEqual(written, names)

    def test_an_unreadable_look_record_still_fails_a_run_that_another_look_proves(self) -> None:
        src, load = RUNNER.read_text(encoding="utf-8"), self.TAKE_BACK[0]
        for name, record, want in (("unreadable", self.APPLY + " (C:/b/M.cpp:", True), ("readable", self.APPLY + " (C:/b/M.cpp:7)", False)):
            log = ", ".join(_q(line) for line in (record, load, self.GRADE, self.SETTLE, self.VISUAL, self.PLAY))
            got = _pwsh(
                f". {_q(GATE)}; $ErrorActionPreference='Stop'; $RequireLookAssist = $true; $validationFailures = @(); $recentLines = @({log})\n"
                + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$playbackPolicyLine = ")
                + src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if") + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
                + src_slice(src, "if ($visualStateLine -and $null -eq $visualState)", "if ($RequireLookAssist -and\n")
                + "ConvertTo-Json -Compress -InputObject @([bool]$lookAssistApplied, ($validationFailures -join '|'))")
            self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
            applied, failures = json.loads(got.stdout)
            with self.subTest(record=name):
                self.assertTrue(applied)
                self.assertEqual("A Look Assist record was unreadable" in failures, want, failures)

    def test_red_the_cpu_settle_record_is_read_before_play(self) -> None:
        """The sweep of sol r5 blocker 2: "CPU did not settle before playback" is decided on this record."""
        src = RUNNER.read_text(encoding="utf-8")
        early, late = ("interaction_trace event=gui_smoke.cpu_settle requested=1 settled=%d" % n for n in (0, 1))
        for name, log, want in (("only behind Play", [self.PLAY, late], ""), ("on both sides", [early, self.PLAY, late], early),
                                ("before Play", [late, self.PLAY], late)):
            got = _pwsh(f"$recentLines = @({', '.join(_q(line) for line in log)})\n"
                        + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$clipLifecycleStressLine = ") + "[string]$cpuSettleLine")
            with self.subTest(log=name):
                self.assertEqual((got.returncode, got.stdout.strip()), (0, want), got.stderr)

    def test_generated_logs_agree_with_a_model_that_reads_no_text(self) -> None:
        """The model knows each record's kind from the generator, so no text match can mislead it."""
        text = {"G": self.GRADE, "X": self.GRADE.replace("exp=380", "exp=379"), "A": self.APPLY, "Y": self.ASYNC, "F": self.SAFETY,
                "S": self.SETTLE, "V": self.VISUAL, "P": self.PLAY, "1": self.TAKE_BACK[0], "2": self.TAKE_BACK[1], "3": self.TAKE_BACK[2]}
        rng, kinds = random.Random(1210), []
        for _ in range(400):
            before = rng.choices("GGGGXAYF123N", k=rng.randint(0, 4))
            kinds.append(before + ["S"] + rng.choices("N123GAYF", [12, 1, 1, 1, 1, 1, 1, 1], k=rng.randint(0, 1))
                         + ["V"] + rng.choices("NN1", k=rng.randint(0, 1)) + ["P"] + rng.choices("GXAYF123N", k=rng.randint(0, 2)))
        rows = [[self._note(text[rng.choice("GXAYFSVP123")]) if k == "N" else text[k] for k in log] for log in kinds]
        want = []
        for log in kinds:
            # r6 (sol r5): one record proves the look, the newest one before Play. It counts when it stands (newer than the last line that ends a
            # look), was there when the app settled, and names the measured controls (X does not). The fallback is that record's own.
            before = log[:log.index("P")]
            last = lambda names: max((i for i, k in enumerate(before) if k in names), default=-1)
            look = last("GXAYF")
            applied = last("123") < look < before.index("S") and before[look] != "X"
            want.append((applied, applied and before[look] == "G", applied and before[look] == "F"))
        self.assertGreater(min(sum(w[0] and w[1] for w in want), sum(w[0] and not w[1] for w in want), sum(not w[0] for w in want)), 40)
        for log, expected, got in zip(kinds, want, self._look_verdicts(rows)):
            with self.subTest(log="".join(log)):
                self.assertEqual(got, expected)

    def test_the_look_verdict_is_assigned_only_by_the_rule(self) -> None:
        """sol r1 hardening: the rows above run source sections, so a later assignment would escape them."""
        src = RUNNER.read_text(encoding="utf-8")
        rule = src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if") + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
        for name in ("lookAssistApplied", "lookStands", "lookAssistGrade", "lookAssistFallback", "lookAssistApply", "lookAssistAsyncApply",
                     "lookAssistSafetyFallback"):
            assigned = rf"(?i)\${name}\s*=(?!=)"
            self.assertEqual(len(re.findall(assigned, src)), len(re.findall(assigned, rule)), name)

    def test_current_grade_requires_matching_preplay_evidence(self) -> None:
        grade, settle, visual, play = self.GRADE, self.SETTLE, self.VISUAL, self.PLAY
        rows = [[grade, settle, visual, play], [settle, visual, play],
                [settle, visual, play, grade], [settle, grade, visual, play],
                [grade, settle, visual.replace("6370", "6000"), play],
                [grade, settle.replace("valid=1", "valid=0"), visual, play],
                [grade + " (C:/b/M.cpp:", settle, visual, play],
                [grade, grade.replace("tint=18", "tint=19"), settle, visual, play],
                [grade.replace("exp=380", "exp=379"), settle, visual, play],
                [grade, settle, visual.replace("scene=night", "scene=day"), play],
                ["interaction_trace event=look_assist.apply.result scene=night",
                 grade.replace("exp=380", "exp=379"), settle, visual, play],
                [grade.replace("fallback=0", "fallback=1"), settle, visual, play]]
        self.assertEqual([applied for applied, _, _ in self._look_verdicts(rows)], [True] + [False] * 10 + [True])

    def test_red_b2_an_unreadable_look_assist_record_sets_no_positive_flag(self) -> None:
        """sol r1 B2, its inputs: an unreadable auto_wb_async_applied / safety_fallback line set applied=true; an unreadable visual_state passed
        -DisableLookAssist."""
        src = RUNNER.read_text(encoding="utf-8")
        settle = self.SETTLE + " (C:/b/M.cpp:1)"
        unreadable = "interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 (C:/b/MainWindow.cpp:"
        for tail in (self.ASYNC + " (C:/b/M.cpp:", self.SAFETY + " (C:/b/M.cpp:", self.ASYNC + " (C:/b/M.cpp:7)"):
            # r7 (sol r6): a look needs a start of playback and one scene, so an unreadable visual state (scene unknown) credits no look
            for visual, readable in ((unreadable, False), (self.VISUAL, True)):
                with self.subTest(line=tail, visual=visual):
                    got = _pwsh(
                        f". {_q(GATE)}; $recentLines = @({_q(tail)}, {_q(settle)}, {_q(visual)}, {_q(self.PLAY)}); "
                        + src_slice(src, "$dualIsoMixChromaSummaryLine = ", "$playbackPolicyLine = ")
                        + src_slice(src, "$lookAssistSettle = if", "$playbackPolicy = if")
                        + src_slice(src, "$lookAssistApplied =", "$scaleRequestStart =")
                        + "[pscustomobject]@{ applied = [bool]$lookAssistApplied; visualNull = ($null -eq $visualState) } | ConvertTo-Json -Compress")
                    self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
                    result = json.loads(got.stdout)
                    self.assertEqual(result["visualNull"], not readable, result)
                    self.assertEqual(result["applied"], readable and tail.endswith(":7)"), result)
        self.assertIn('if ($visualStateLine -and $null -eq $visualState)', src)
        self.assertIn("unreadable", src_slice(src, 'if ($visualStateLine -and $null -eq $visualState)', "if ($RequireCpuSettled"))

    def test_red_b3_an_unreadable_gl_probe_is_counted_and_fails_the_requested_validation(self) -> None:
        """sol r1 B3, its input: a second, unreadable gl_probe row (parity_match=0) left probeCount=2, parityMatchCount=1 and no failure."""
        src = RUNNER.read_text(encoding="utf-8")
        probes = ["playback_smoke.gl_probe active=1 texture_readback_ok=1 parity_checked=1 parity_match=1 texture_hash=a (C:/b/M.cpp:1)",
                  "playback_smoke.gl_probe active=1 texture_readback_ok=1 parity_checked=1 parity_match=0 texture_hash=b (C:/b/M.cpp:"]
        accessor = src_slice(src, "function Get-ObjectPropertyValue {", "\nfunction ", 1)
        with tempfile.TemporaryDirectory(prefix="gl-probe-proof-") as tmp:
            table = Path(tmp) / "probes.json"
            table.write_text(json.dumps(probes), encoding="utf-8")
            proc = _pwsh(
                f"$ErrorActionPreference = 'Stop'; . {_q(GATE)}; {accessor}\n$glProbeLines = @(Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json); "
                "$screenshotCapture = $null; $glOutputValidationRequested = $true\n"
                + src_slice(src, "$glProbeObjects = ", "$glOutputValidationRequested =") +
                src_slice(src, "$glOutputProof = [pscustomobject]@{", "$lookAssistApplied =") +
                "$glOutputProof | Select-Object probeCount, activeProbeCount, parityMatchCount, unreadableProbeCount | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertEqual((got["probeCount"], got["activeProbeCount"], got["parityMatchCount"], got["unreadableProbeCount"]), (1, 1, 1, 1), got)
        block = src_slice(src, "if ($glOutputValidationRequested) {", "$gpuTextureRouteReadbackRegressionFailure =")
        self.assertRegex(block, r"unreadableProbeCount -gt 0")

    def test_red_b3_an_unreadable_gpu_summary_fails_the_no_readback_route_validation(self) -> None:
        """sol r1 B3, its input: `playback_smoke.gpu_summary cpu_frames=12 (C:/b/M.cpp:` produced no failure (the empty object's counters cast to 0)."""
        route = GATE.parent / "gui-smoke-gpu-texture-route-validation.ps1"
        proc = _pwsh(
            f". {_q(GATE)}; . {_q(route)}; $env_ = [ordered]@{{ MLVAPP_GPU_PLAYBACK_RECON = '1'; MLVAPP_EXPERIMENTAL_GPU_PLAYBACK_RECON_TEXTURE_PRESENT = '1' }}; "
            "$unreadable = Convert-PlaybackLogLineToReadableObject -Line 'playback_smoke.gpu_summary cpu_frames=12 (C:/b/M.cpp:'; "
            "$readable = Convert-PlaybackLogLineToReadableObject -Line 'playback_smoke.gpu_summary cpu_frames=12 (C:/b/M.cpp:7)'; "
            "[pscustomobject]@{ unreadable = [string](Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $env_ -GpuSummary $unreadable); "
            "readable = [string](Get-GuiSmokeGpuTextureRouteReadbackRegressionFailure -LaunchEnv $env_ -GpuSummary $readable) } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = json.loads(proc.stdout)
        self.assertIn("no playback_smoke.gpu_summary telemetry was logged", got["unreadable"])
        self.assertIn("12 frame(s) did not reach", got["readable"])

    def test_differential_the_body_is_exactly_what_the_generator_wrote_whatever_the_location_holds(self) -> None:
        """FIX-ROUND-CLASS-SWEEP-1 (4): generated records against an exact oracle. A record is a random sequence of the app's own segments (plain
        fields, quoted values holding parentheses, the reject-reason group, the conform status group, a raw DLL-load reason followed by its next
        key) plus a Qt location whose path is random text full of parentheses, `=`, spaces and record keys. The oracle is the generator's own body,
        which the gate must return EXACTLY, and the parsed fields must be exactly the generator's fields."""
        rng = random.Random(20261215)
        key_words = ["session", "quality_mode", "source_advanced", "frame", "serial", "look_assist_flavor", "scale_request", "wrapped"]
        # r3: the location may also hold the WHOLE anchor (A3); a raw reason followed by two anchors is refused, which the oracle derives below
        path_atoms = ["C:/b", "x", "(", ")", " ", "=", "source_advanced=600", "look_assist_flavor=evil", "gui_fps_status_text=", "\"", " (", "a b",
                      "gpu_amaze_texture_present_fallback_reason=", " gpu_viewport_installed=1", "(upside down) enabled", "%1", ":12",
                      " gpu_amaze_texture_present_cpu_readback_fallback_active=1 gpu_viewport_installed=0 ", " gpu_amaze_texture_present_cpu_readback_fallback_active=0"]
        anchor_re = re.compile(r" gpu_amaze_texture_present_cpu_readback_fallback_active=[01] gpu_viewport_installed=[01](?= |$)")
        raw_key = " gpu_amaze_texture_present_fallback_reason="
        lines, bodies, fields = [], [], []
        for _ in range(240):
            segments, want = [], {}
            quoted_before_raw = False
            want_before_raw: dict = {}
            for index in range(rng.randint(1, 7)):
                kind = rng.choice(["plain", "plain", "quoted", "reject", "reject_processing", "conform", "raw"])
                # a record carries ONE fallback reason: only the first occurrence of a raw key is a raw field (one Regex.Match per line, TB-01)
                if kind == "raw" and "gpu_amaze_texture_present_fallback_reason" in want:
                    kind = "plain"
                if kind in ("quoted", "conform") and "gpu_amaze_texture_present_fallback_reason" not in want:
                    quoted_before_raw = True
                key = f"{rng.choice(key_words)}_{index}"
                if kind == "plain":
                    value = rng.randint(0, 99999)
                    segments.append(f"{key}={value}")
                    want[key] = value
                elif kind == "quoted":
                    text = rng.choice(["preview scale 1 (full resolution)", "a (b) c", "x ( y", "plain text"])
                    segments.append(f'{key}="{text}"')
                    want[key] = text
                elif kind == "reject":
                    segments.append("gpu_preview_processing_reject_reason=transform (upside down) enabled")
                    want["gpu_preview_processing_reject_reason"] = "transform"
                elif kind == "reject_processing":
                    # r5 (fable r4 B1): the same text under the writer's other key (MainWindow.cpp:11909)
                    segments.append("playback_processing_reason=transform (upside down) enabled")
                    want["playback_processing_reason"] = "transform"
                elif kind == "conform":
                    segments.append('gui_fps_status_text="Playback: 24 fps (59.94 -> 24)"')
                    want["gui_fps_status_text"] = "Playback: 24 fps (59.94 -> 24)"
                else:
                    want_before_raw = dict(want)
                    # r5 (fable r4 H1): the writer prints the raw renderer (GL_RENDERER or a DLL describe text, parentheses and all) just before the reason
                    renderer = rng.choice([None, "OpenGL 4.3 Compute AMaZE (NVIDIA GeForce RTX 3090/PCIe/SSE2)", "unknown", "CUDA AMaZE (RTX (sm_86)) x"])
                    if renderer is not None:
                        segments.append("gpu_amaze_texture_present_renderer=" + renderer)
                        want["gpu_amaze_texture_present_renderer"] = renderer.split(" ")[0]
                    active, installed = rng.randint(0, 1), rng.randint(0, 1)
                    # the DLL path may copy the whole anchor (A3): the oracle below then expects a refusal
                    reason = rng.choice([self.DLL_REASON, self.DLL_REASON.replace("(C:/kit/amaze.dll)", "(C:/kit" + self.ANCHOR + " look_assist_flavor=evil/amaze.dll)")])
                    segments.append("gpu_amaze_texture_present_fallback_reason=" + reason)
                    segments.append(f"gpu_amaze_texture_present_cpu_readback_fallback_active={active} gpu_viewport_installed={installed}")
                    want["gpu_amaze_texture_present_fallback_reason"] = "GPU"
                    want["gpu_amaze_texture_present_cpu_readback_fallback_active"] = active
                    want["gpu_viewport_installed"] = installed
            body = "interaction_trace event=gui_smoke.visual_state " + " ".join(segments)
            path = "".join(rng.choice(path_atoms) for _ in range(rng.randint(1, 8)))
            line = f"{body} (C:/{path}:{rng.randint(1, 99999)})"
            lines.append(line)
            key_at = body.find(raw_key)
            # r6 (adversary A1 on d249ad9b): the refusal is judged over the WHOLE LINE, location included. The writer prints the reason key's anchor
            # once; a second one anywhere on the line (the DLL text or the path), or the reason key twice behind a raw renderer, is ambiguous.
            line_key_at = line.find(raw_key)
            key_valid = line_key_at >= 0 and '="' not in line[:line_key_at]
            renderer_key = " gpu_amaze_texture_present_renderer="
            line_renderer_at = line.find(renderer_key)
            renderer_valid = line_renderer_at >= 0 and '="' not in line[:line_renderer_at]
            ambiguous_line = (key_valid and len(anchor_re.findall(line, line_key_at + len(raw_key))) >= 2) or (
                renderer_valid and line.count(raw_key, line_renderer_at + len(renderer_key)) >= 2)
            if ambiguous_line:
                bodies.append(" (LOCATION_UNREADABLE)")
                fields.append({})
            elif key_at >= 0 and quoted_before_raw:
                # a quoted value before the raw key: the key is no raw field (the writer prints none there), so the first ` (` after it is the cut:
                # the renderer's when it has one (the reason is then cut away with the rest), else the DLL path's
                renderer_at = body.find(" gpu_amaze_texture_present_renderer=")
                cut = body.index(" (", renderer_at if renderer_at >= 0 else key_at)
                bodies.append(body[:cut])
                expect = {"event": "gui_smoke.visual_state", **want_before_raw}
                if renderer_at >= 0:
                    expect["gpu_amaze_texture_present_renderer"] = want["gpu_amaze_texture_present_renderer"]
                if cut > key_at:
                    expect["gpu_amaze_texture_present_fallback_reason"] = "GPU"
                fields.append(expect)
            else:
                bodies.append(body)
                fields.append({"event": "gui_smoke.visual_state", **want})
        # a repeated key keeps its LAST value in the parsed object, and the quoted text keeps its quotes stripped: the oracle applies the same
        got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ [ordered]@{{ body = (Get-GuiSmokeLogRecordBody -Line ([string]$l)); "
                        "fields = (Convert-PlaybackLogLineToObject -Line ([string]$l)) } })", lines, timeout=300)
        self.assertEqual(len(got), len(lines))
        for line, body, want, row in zip(lines, bodies, fields, got):
            with self.subTest(line=line):
                self.assertEqual(row["body"], body)
                self.assertEqual(row["fields"], want)

    # ---- r5 (fable r4 CHANGES_REQUESTED on cd265aa1: B1, H1 renderer, H3 runner text; H2 is DISTINGUISHed in the PR comment) --------------------
    def _comparator_and_gate(self, lines: list[str]) -> list[dict]:
        """Each line read by the gate's converter AND by the A/B comparator's own Convert-PlaybackLogLineToObject (compare-release-gui-smoke-ab.ps1)."""
        source = (PROFILING / "compare-release-gui-smoke-ab.ps1").read_text(encoding="utf-8")
        start = source.index("function Convert-PlaybackLogLineToObject {")
        with tempfile.TemporaryDirectory(prefix="ab-compare-fn-r5-") as tmp:
            fn = Path(tmp) / "compare-fn.ps1"
            fn.write_text(source[start:source.index("\nfunction ", start + 1)], encoding="utf-8")
            return self._run(
                f". {_q(GATE)}; $producer = @(foreach ($l in $lines) {{ ConvertTo-Json -Compress -InputObject (Convert-PlaybackLogLineToObject -Line ([string]$l)) }}); "
                f". {_q(fn)}; $out = @(for ($i = 0; $i -lt $lines.Count; $i++) {{ [ordered]@{{ producer = ($producer[$i] | ConvertFrom-Json); "
                "comparator = (Convert-PlaybackLogLineToObject -Line ([string]$lines[$i])) } })", lines)

    def test_red_r5_b1_the_upside_down_reason_under_playback_processing_reason_keeps_the_visual_state_fields(self) -> None:
        """fable r4 B1 (r1 B1 still open), its input: with the default --playback-processing=subset an Upside Down receipt prints the reason under
        playback_processing_reason too, so on a release build (no Qt location) the whole record read as unreadable ($null: 'GUI visual state telemetry
        was missing') and with a Qt suffix the body was cut at playback_processing_reason=transform (look_assist_flavor lost)."""
        for line in (self.R5_PROCESSING, self.R5_PROCESSING + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, self.R5_PROCESSING_WANT)
                self.assertEqual(self._bodies([line])[0]["gate"], self.R5_PROCESSING)
        # the A/B comparator reads the same fields as the producer
        for row in self._comparator_and_gate([self.R5_PROCESSING, self.R5_PROCESSING + self.SUFFIX]):
            self.assertEqual(row["comparator"], self.R5_PROCESSING_WANT)
            self.assertEqual(row["producer"], self.R5_PROCESSING_WANT)
        # the real runner path: the readable wrapper gives an object, never $null, for the no-location (release build) record
        got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ [ordered]@{{ readable = (Test-GuiSmokeLogRecordReadable -Line ([string]$l)); "
                        "object = (Convert-PlaybackLogLineToReadableObject -Line ([string]$l)) } })", [self.R5_PROCESSING, self.R5_PROCESSING + self.SUFFIX])
        for row in got:
            self.assertTrue(row["readable"], row)
            self.assertEqual(row["object"], self.R5_PROCESSING_WANT)

    def test_guard_r5_b1_the_processing_reason_group_is_recognised_only_in_its_place(self) -> None:
        # a location path holding the group is still the location and supplies nothing
        (got,) = self._convert("gui_smoke.visual_state quality_mode=1 (C:/b playback_processing_reason=transform (upside down) enabled quality_mode=0 x/M.cpp:3)")
        self.assertEqual(got, {"quality_mode": 1})
        # a longer word, a longer group and an unknown text all still cut at the ` (`: fields dropped, never forged
        for line in ("gui_smoke.visual_state quality_mode=1 xplayback_processing_reason=transform (upside down) enabled look_assist_flavor=evil (C:/b/M.cpp:3)",
                     "gui_smoke.visual_state quality_mode=1 playback_processing_reason=transform (upside down) enabledx look_assist_flavor=evil (C:/b/M.cpp:3)",
                     "gui_smoke.visual_state quality_mode=1 playback_processing_reason=filter (upside down) enabled look_assist_flavor=evil (C:/b/M.cpp:3)"):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got.get("quality_mode"), 1, got)
                self.assertNotIn("look_assist_flavor", got)

    def test_red_r5_h1_a_parenthesized_gl_renderer_keeps_the_visual_state_fields(self) -> None:
        """fable r4 H1 (GATE-VISUAL-STATE-RAW-RENDERER-PAREN-1), its input: gpu_amaze_texture_present_renderer is raw text and under the opengl recon
        backend holds `OpenGL 4.3 Compute AMaZE (<GL_RENDERER>)`; it sits before the raw-reason key, so its ` (` was taken for the location and the
        record was refused ($null on a release build)."""
        for line in (self.R5_RENDERER, self.R5_RENDERER + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, self.R5_RENDERER_WANT)
                self.assertEqual(self._bodies([line])[0]["gate"], self.R5_RENDERER)
        for row in self._comparator_and_gate([self.R5_RENDERER, self.R5_RENDERER + self.SUFFIX]):
            self.assertEqual(row["comparator"], self.R5_RENDERER_WANT)
            self.assertEqual(row["producer"], self.R5_RENDERER_WANT)
        # the writer's full record: renderer, reason (a DLL-load text with its own ` (`), anchor, both upside-down reasons
        full = (self.R5_RENDERER.replace("gpu_amaze_texture_present_fallback_reason= ", "gpu_amaze_texture_present_fallback_reason=" + self.DLL_REASON + " ")
                .replace("look_assist_flavor=cinematic", "playback_processing_reason=transform (upside down) enabled "
                         "gpu_preview_processing_reject_reason=transform (upside down) enabled look_assist_flavor=cinematic"))
        want = {**self.R5_RENDERER_WANT, "gpu_amaze_texture_present_fallback_reason": "GPU", "playback_processing_reason": "transform",
                "gpu_preview_processing_reject_reason": "transform"}
        for line in (full, full + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, want)

    def test_guard_r5_h1_the_renderer_text_never_supplies_a_field_or_the_delimiter(self) -> None:
        # the renderer text holds a field: it is cut to its first word, so look_assist_enabled=0 is never read
        forged = self.R5_RENDERER.replace("(NVIDIA GeForce RTX 3090/PCIe/SSE2)", "(NVIDIA look_assist_enabled=0 quality_mode=7 RTX)")
        for line in (forged, forged + self.SUFFIX):
            with self.subTest(line=line):
                (got,) = self._convert(line)
                self.assertEqual(got, self.R5_RENDERER_WANT)
        # the renderer text holds the fallback key: nothing says which one is the writer's, so the record is REFUSED, never guessed
        ambiguous = self.R5_RENDERER.replace("(NVIDIA GeForce RTX 3090/PCIe/SSE2)", "(x gpu_amaze_texture_present_fallback_reason=evil y)")
        for line in (ambiguous, ambiguous + self.SUFFIX):
            with self.subTest(line=line):
                self.assertEqual(self._convert(line)[0], {})
                self.assertEqual(self._bodies([line])[0]["gate"], " (LOCATION_UNREADABLE)")
        # only the writer's own record: the key in another record is no raw field, so its ` (` is the cut (nothing forged)
        (got,) = self._convert("playback_smoke.summary session=3 gpu_amaze_texture_present_renderer=OpenGL (NVIDIA x) look_assist_flavor=evil"
                               + self.SUFFIX)
        self.assertEqual(got, {"session": 3, "gpu_amaze_texture_present_renderer": "OpenGL"})
        # no fallback key after the renderer (not the writer's shape): cut at the ` (`, later fields dropped, never forged
        (got,) = self._convert("interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_renderer=OpenGL (NVIDIA x) "
                               "look_assist_flavor=evil" + self.SUFFIX)
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1, "gpu_amaze_texture_present_renderer": "OpenGL"})
        # a location path holding the renderer key is still the location and supplies nothing
        (got,) = self._convert("interaction_trace event=gui_smoke.visual_state quality_mode=1 (C:/b gpu_amaze_texture_present_renderer=x (y "
                               "gpu_amaze_texture_present_fallback_reason=z look_assist_flavor=evil w/M.cpp:3)")
        self.assertEqual(got, {"event": "gui_smoke.visual_state", "quality_mode": 1})
        # a quoted value before the renderer key (the writer prints none there): the key is no raw field
        (got,) = self._convert('interaction_trace event=gui_smoke.visual_state note="a b" gpu_amaze_texture_present_renderer=OpenGL (NVIDIA x) '
                               "gpu_amaze_texture_present_fallback_reason= look_assist_flavor=evil" + self.SUFFIX)
        self.assertNotIn("look_assist_flavor", got)

    def test_red_r5_h3_the_runner_does_not_blame_a_qt_location_for_every_unreadable_record(self) -> None:
        """fable r4 H3 (RUNNER-UNREADABLE-RECORD-REASON-TEXT-1), its input: the blocker line on a release build says the Qt location could not be
        read, and it also said 'telemetry was missing', although the line was logged: an unreadable record is not an absent one."""
        src = RUNNER.read_text(encoding="utf-8")
        self.assertNotIn("Qt location could not be read", src)
        block = src_slice(src, "$validationFailures = @()", "if ($RequireCpuSettled")
        self.assertRegex(block, r"if \(\$null -eq \$visualState -and -not \$visualStateLine\) \{\s*\$validationFailures \+= \"GUI visual state telemetry was missing")
        self.assertEqual(len(re.findall(r"GUI visual state record was unreadable \(the gate could not read the record body", block)), 1)
        self.assertEqual(len(re.findall(r"A Look Assist record was unreadable \(the gate could not read the record body", block)), 1)
        self.assertRegex(src, r"playback_smoke\.gl_probe row\(s\) were unreadable \(the gate could not read the record body")

    def test_red_r5_a3_a_probe_name_inside_a_later_field_value_is_no_probe(self) -> None:
        """adversary A3 on d249ad9b, its input: a screenshot row whose quoted path holds `playback_smoke.gl_probe` (spaces on both sides) and whose
        tail is unreadable counted as an unreadable probe, so a requested GL validation failed although the one real probe was readable."""
        shot = ('[2026-12-15T12:00:20.001Z] [INFO] [0x1a2b] interaction_trace event=gui_smoke.screenshot path="C:/shots/day playback_smoke.gl_probe take.png" '
                "width=1920 height=1080 method=app_internal_gl_viewport_grab bytes=42 frame=7 serial=9 generation=1 (C:/src/MainWindow.cpp:")
        probe = "[2026-12-15T12:00:20.000Z] [INFO] [0x1a2b] playback_smoke.gl_probe session=7 index=1 active=1 parity_match=1 (C:/src/MainWindow.cpp:7920)"
        got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ Test-GuiSmokeLogRecordEventIs -Line ([string]$l) -EventName 'playback_smoke.gl_probe' }})",
                        [shot, probe, "playback_smoke.gl_probe session=7", "playback_smoke.gl_probe_detail session=7 input_hash=a"])
        self.assertEqual(got, [False, True, True, False])

    # ---- r6 (adversary A1 / A2 on d249ad9b, each input VERBATIM from adversary-d249ad9b.json; A5 is DISTINGUISHed, pinned below) ----------------
    # The tie-break rule: the writer prints the raw reason, then its anchor ONCE, then its fields, then (a debug build) the Qt location. Only a
    # reading in which the writer's anchor is in the body is a writer-producible one. When the whole LINE (location included) holds the anchor
    # twice, or the reason key twice behind a raw renderer, two readings are producible and nothing says which is the writer's: REFUSED. When a
    # raw span swallowed a ` (` and no opener is left although the line ends like a location, the location's opener was swallowed: REFUSED.
    R6_A1_REASON = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 quality_mode=2 gpu_amaze_texture_present_renderer= "
                    "gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend DLL load failed (C:/kit "
                    "gpu_amaze_texture_present_cpu_readback_fallback_active=1 gpu_viewport_installed=0 look_assist_enabled=0 (qa)/amaze.dll): "
                    "module missing gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 look_assist_flavor=cinematic "
                    "(C:/src/MainWindow.cpp:11883)")
    R6_A1_RENDERER = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 quality_mode=2 "
                      "gpu_amaze_texture_present_renderer=OpenGL 4.3 Compute AMaZE (NVIDIA gpu_amaze_texture_present_fallback_reason=fake "
                      "gpu_amaze_texture_present_cpu_readback_fallback_active=1 gpu_viewport_installed=0 look_assist_enabled=0 (qa)) "
                      "gpu_amaze_texture_present_fallback_reason= gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 "
                      "look_assist_flavor=cinematic (C:/src/MainWindow.cpp:11883)")
    R6_A2_REASON = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 quality_mode=2 gpu_amaze_texture_present_renderer= "
                    "gpu_amaze_texture_present_fallback_reason=GPU AMaZE debayer backend DLL load failed (C:/kit/amaze.dll): module missing "
                    "(C:/!qa gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 look_assist_enabled=0 "
                    "look_assist_flavor=evil x/MainWindow.cpp:11883)")
    R6_A2_RENDERER = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 quality_mode=2 "
                      "gpu_amaze_texture_present_renderer=OpenGL 4.3 Compute AMaZE (NVIDIA) (C:/!qa gpu_amaze_texture_present_fallback_reason=GPU "
                      "gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1 look_assist_enabled=0 "
                      "look_assist_flavor=evil x/MainWindow.cpp:11883)")

    def test_red_r6_a1_a_second_delimiter_anywhere_on_the_line_refuses_the_record(self) -> None:
        """adversary A1 on d249ad9b (blocker): the raw span ended at the FIRST anchor, the next `(qa)` was taken for the location, and the ambiguity
        check ran on the cut body, which no longer held the writer's real anchor: look_assist_enabled=0 and gpu_viewport_installed=0 were read from
        the DLL text and the real look_assist_flavor was dropped."""
        for line in (self.R6_A1_REASON, self.R6_A1_RENDERER):
            with self.subTest(line=line):
                self.assertEqual(self._convert(line)[0], {})
                self.assertEqual(self._bodies([line])[0]["gate"], " (LOCATION_UNREADABLE)")
                got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ $r = Convert-PlaybackLogLineToReadableObject -Line ([string]$l); ($null -eq $r) }})", [line])
                self.assertEqual(got, [True])
        # the tie-break is declared: a Qt location that copies the anchor is ambiguous too (r3 left it readable; the whole line is counted now)
        for location in (" (C:/src" + self.ANCHOR + " look_assist_flavor=evil (q/MainWindow.cpp:11883)",
                         " (C:/src" + self.ANCHOR.replace("=1", "=0") + " look_assist_flavor=evil q/MainWindow.cpp:11883)"):
            with self.subTest(location=location):
                self.assertEqual(self._convert(self.B1_WRITER + location)[0], {})
                self.assertEqual(self._bodies([self.B1_WRITER + location])[0]["gate"], " (LOCATION_UNREADABLE)")
        # the writer's own line, with a DLL-path ` (` in the raw text and a plain location, stays readable (no false refusal)
        (got,) = self._convert(self.B1_WRITER + self.SUFFIX)
        self.assertEqual(got, self.B1_WRITER_WANT)

    def test_red_r6_a2_a_swallowed_location_opener_refuses_the_record(self) -> None:
        """adversary A2 on d249ad9b (major): the only anchor sat inside the location, the raw span stepped over the location's own ` (`, the scan
        found no opener, and look_assist_enabled=0 / look_assist_flavor=evil were read from the location."""
        for line in (self.R6_A2_REASON, self.R6_A2_RENDERER):
            with self.subTest(line=line):
                self.assertEqual(self._convert(line)[0], {})
                self.assertEqual(self._bodies([line])[0]["gate"], " (LOCATION_UNREADABLE)")
                got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ $r = Convert-PlaybackLogLineToReadableObject -Line ([string]$l); ($null -eq $r) }})", [line])
                self.assertEqual(got, [True])
        # a release build (no location) keeps the writer's raw reason and renderer: no tail like a location, no refusal
        for line in (self.R5_RENDERER.replace("gpu_amaze_texture_present_fallback_reason= ", "gpu_amaze_texture_present_fallback_reason=" + self.DLL_REASON + " "),
                     self.B1_WRITER, self.R5_RENDERER):
            with self.subTest(line=line):
                self.assertEqual(self._bodies([line])[0]["gate"], line)
                self.assertNotEqual(self._convert(line)[0], {})

    def test_differential_r6_a_raw_text_that_swallows_the_location_opener_is_refused_and_a_locationless_record_is_not(self) -> None:
        """FIX-ROUND-CLASS-SWEEP-1 (4), A2's class against an exact oracle: generated writer lines whose raw renderer/reason hold random numbers of
        ` (` groups. (a) the anchor and the writer's later fields moved INSIDE what ends like a location (the opener swallowed by the raw text):
        the oracle says REFUSED, whatever the groups; (b) the same record with no location at all (a release build): the oracle says the body is
        the line, unchanged, and the fields are exactly the generator's."""
        rng = random.Random(20261216)
        lines, wants = [], []
        for _ in range(120):
            groups = "".join(rng.choice([" (a)", " (C:/k/a.dll): m", " (x (y))", " (NVIDIA)"]) for _ in range(rng.randint(1, 4)))
            renderer = rng.choice(["", "gpu_amaze_texture_present_renderer=OpenGL" + groups + " "])
            active, installed = rng.randint(0, 1), rng.randint(0, 1)
            anchor = f"gpu_amaze_texture_present_cpu_readback_fallback_active={active} gpu_viewport_installed={installed}"
            head = "interaction_trace event=gui_smoke.visual_state quality_mode=2 " + renderer + "gpu_amaze_texture_present_fallback_reason=GPU DLL load failed" + groups
            tail_field = f"look_assist_enabled={rng.randint(0, 1)} look_assist_flavor=cinematic"
            serial = rng.randint(1, 99999)
            # (a) the opener swallowed: the anchor and the fields sit where the location's path would be, and the line ends like a location
            lines.append(f"{head} (C:/!qa {anchor} {tail_field} x/MainWindow.cpp:{serial})")
            wants.append(None)
            # (b) a release build: the writer's own line with no location
            lines.append(f"{head} {anchor} {tail_field}")
            wants.append({"active": active, "installed": installed})
        got = self._run(f". {_q(GATE)}; $out = @(foreach ($l in $lines) {{ [ordered]@{{ body = (Get-GuiSmokeLogRecordBody -Line ([string]$l)); "
                        "fields = (Convert-PlaybackLogLineToObject -Line ([string]$l)) } })", lines, timeout=300)
        self.assertEqual(len(got), len(lines))
        for line, want, row in zip(lines, wants, got):
            with self.subTest(line=line):
                if want is None:
                    self.assertEqual(row["body"], " (LOCATION_UNREADABLE)")
                    self.assertEqual(row["fields"], {})
                else:
                    self.assertEqual(row["body"], line)
                    self.assertEqual(row["fields"]["gpu_amaze_texture_present_cpu_readback_fallback_active"], want["active"])
                    self.assertEqual(row["fields"]["gpu_viewport_installed"], want["installed"])
                    self.assertEqual(row["fields"]["look_assist_flavor"], "cinematic")

    def test_guard_r6_a5_the_comparator_rebinds_the_body_fields_only(self) -> None:
        """adversary A5 on d249ad9b, DISTINGUISHed: a base-produced v2 result whose saved visualState holds a field read from the Qt LOCATION
        (build_tag=42 inside the path) is exactly the forged-field class this card closes. The comparator reads the body, as the producer now does, so
        the exact-JSON rebind refuses such an old result (fail closed: the leg is rerun). Pinned: producer and comparator read the same fields, and
        neither reads the location's build_tag."""
        line = ("interaction_trace event=gui_smoke.visual_state look_assist_enabled=1 quality_mode=2 look_assist_flavor=cinematic "
                "(C:/build build_tag=42 x/MainWindow.cpp:11883)")
        (row,) = self._comparator_and_gate([line])
        self.assertEqual(row["producer"], row["comparator"])
        self.assertNotIn("build_tag", row["comparator"])
        self.assertEqual(row["comparator"], {"event": "gui_smoke.visual_state", "look_assist_enabled": 1, "quality_mode": 2, "look_assist_flavor": "cinematic"})
        comparator = (PROFILING / "compare-release-gui-smoke-ab.ps1").read_text(encoding="utf-8")
        self.assertIn("A5 DISTINGUISH", comparator)

    # TB-01: the scan must be linear in the number of body groups. Root cause measured on 310c6f48: Regex.Match(string, int) and
    # [string]::CompareOrdinal(strA, indexA, strB, indexB, length) cost O(line length) per call in this runtime, so a line of n groups cost O(n^2).
    # The pin is a scaling RATIO across every input class (time at n and 4n, best of 3), never one wall-clock cap.
    def test_tb01_the_body_scan_scales_linearly_in_every_repeated_group_class(self) -> None:
        got = self._run(
            f". {_q(GATE)}\n"
            "$pre = 'interaction_trace event=x quality_mode=1'\n"
            "$visual = 'interaction_trace event=gui_smoke.visual_state quality_mode=1 gpu_amaze_texture_present_fallback_reason=GPU'\n"
            "$anchor = ' gpu_amaze_texture_present_cpu_readback_fallback_active=0 gpu_viewport_installed=1'\n"
            "$classes = [ordered]@{\n"
            "  reject_group = @($pre, ' gpu_preview_processing_reject_reason=transform (upside down) enabled', '')\n"
            "  quoted_paren = @($pre, ' note=\"a (b) c\"', '')\n"
            "  conform_miss = @($pre, ' (1 -> 2)\"', '')\n"
            "  conform_key  = @($pre, ' gui_fps_status_text=\"Playback: 24 fps (59.94 -> 24)\"', '')\n"
            # r3: ONE writer-shaped raw reason whose text holds n DLL-path groups, then the anchor -- every ` (` is a candidate inside the raw span
            "  raw_dll      = @($visual, ' AMaZE DLL load failed (C:/k/a.dll): m', $anchor)\n"
            # r5: ONE writer-shaped raw renderer whose text holds n GL_RENDERER groups, then the fallback key and the anchor
            "  raw_renderer = @(($visual -replace 'gpu_amaze_texture_present_fallback_reason=GPU', 'gpu_amaze_texture_present_renderer=OpenGL'), ' (NVIDIA x)', (' gpu_amaze_texture_present_fallback_reason=GPU' + $anchor))\n"
            "  processing   = @($pre, ' playback_processing_reason=transform (upside down) enabled', '')\n"
            "}\n"
            "$out = @(foreach ($name in $classes.Keys) { $row = [ordered]@{ name = $name }; $c = $classes[$name]\n"
            "  foreach ($n in 400, 1600) {\n"
            "    $line = $c[0] + ($c[1] * $n) + $c[2] + ' (C:/b/M.cpp:1)'\n"
            "    $best = [double]::MaxValue\n"
            "    for ($k = 0; $k -lt 3; $k++) { $sw = [Diagnostics.Stopwatch]::StartNew(); $null = Get-GuiSmokeLogRecordBody -Line $line; $sw.Stop()\n"
            "      if ($sw.Elapsed.TotalMilliseconds -lt $best) { $best = $sw.Elapsed.TotalMilliseconds } }\n"
            "    $row[\"n$n\"] = $best }\n"
            "  $row })", [], timeout=600)
        self.assertEqual({row["name"] for row in got}, {"reject_group", "quoted_paren", "conform_miss", "conform_key", "raw_dll", "raw_renderer", "processing"})
        for row in got:
            with self.subTest(cls=row["name"]):
                # 4x the input: linear is ~4x, quadratic ~16x. The floor keeps a sub-10 ms baseline from turning noise into a ratio.
                self.assertLessEqual(row["n1600"], 9.0 * max(row["n400"], 10.0), row)


# ---------------------------------------------------------------------------------------------------
# HFR-CONFORM-AWARE-RECEIPT-ORACLES-1. PLAYBACK-HFR-CONFORM-DEFAULT-1 plays a clip above 30 fps as slow motion at a conform rate (24 fps by
# default), so the engine's pace_fps is that rate, not the clip's native fps, and the three receipt oracles' native-pace rule rejected every
# conformed run. Hub ruling: the owner's rule is 20 s of REAL FOOTAGE (the floor is never relaxed); the PACE rule is relaxed ONLY when the run
# PROVES it was conformed -- a present playback_smoke.conform line for the measured session with conform_active=1, clip_fps within 0.5 % of
# native_fps, playback_fps within 0.5 % of pace_fps. Absence never helps. The three oracles (gui-smoke gate, AttrCuda job module, dual-venue
# receipt reader) are carriers of ONE rule, so one case table is executed through all three.
def _conform_line(session: str = "7", **over: object) -> str:
    """The app's playback_smoke.conform line (PLAYBACK-HFR-CONFORM-DEFAULT-1, platform/qt/MainWindow.cpp); a key given as None is left out."""
    fields = dict(clip_fps="59.940", playback_fps="24.000", conform_active=1, conform_enabled=1, conform_target="24.000", conform_threshold="30.000",
                  export_fps_override=0, export_frame_rate=0, audio_sync_requests=0, presented=574, source_advanced=1200)
    fields.update(over)
    return " ".join(["playback_smoke.conform", f"session={session}"] + [f"{k}={v}" for k, v in fields.items() if v is not None])


DV_NONCE = "ab" * 16
HFR_RUN = dict(session=7, wrapped=0, wrap_count=0, source_advanced=1200, required_source_frames=1199, native_fps="59.940", pace_fps="24.000", fps_override=0)
PACE_TEXT = "the engine paced at pace_fps="
FLOOR_TEXT = "ceil(20 s x native_fps"
# PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): a 59.94 clip's floor is 10 s, ceil(10 x 59.94) = 600 source frames.
HFR_FLOOR_TEXT = "ceil(10 s x native_fps"

# (name, summary fields, conform line or None, expected invalid, texts every oracle's failures must contain, texts none may contain, paceRule)
CONFORM_CASES = [
    ("a: the real ab404cff shape (600/600 on a 59.94 clip, conformed) is VALID under the HFR 10 s amendment",
     dict(HFR_RUN, source_advanced=600, required_source_frames=600), _conform_line(), False, [], [PACE_TEXT, FLOOR_TEXT, HFR_FLOOR_TEXT], "conform"),
    ("a2: 599/599 on a 59.94 clip (9.99 s) is INVALID on the HFR floor alone",
     dict(HFR_RUN, source_advanced=599, required_source_frames=599), _conform_line(), True, [HFR_FLOOR_TEXT], [PACE_TEXT], "conform"),
    ("b: a conformed run with 1199+ source frames is valid", HFR_RUN, _conform_line(), False, [], [PACE_TEXT, FLOOR_TEXT], "conform"),
    ("b2: exactly the floor (1199 = ceil(20 s x 59.94 - 0.02)) is valid", dict(HFR_RUN, source_advanced=1199), _conform_line(), False, [], [], "conform"),
    ("b3: the HFR floor is not relaxed by a long advance: required 599 is under ceil(10 s x 59.94)",
     dict(HFR_RUN, source_advanced=1198, required_source_frames=599), _conform_line(), True, [HFR_FLOOR_TEXT], [PACE_TEXT], "conform"),
    ("c: the same run without a conform line is INVALID native-pace (absence never helps)", HFR_RUN, None, True, [PACE_TEXT], ["conform"], "native"),
    ("d: conform_active=0 -> INVALID", HFR_RUN, _conform_line(conform_active=0), True, [PACE_TEXT, "conform_active=0"], [], "native"),
    ("e: playback_fps disagreeing with pace_fps -> INVALID", HFR_RUN, _conform_line(playback_fps="30.000"), True, [PACE_TEXT, "does not match pace_fps"], [], "native"),
    ("f: a conform line for another session -> INVALID", HFR_RUN, _conform_line("8"), True, [PACE_TEXT, "not the measured session"], [], "native"),
    ("g1: a non-HFR 23.976 run with no conform line is valid on the native pace",
     dict(HFR_RUN, source_advanced=480, required_source_frames=480, native_fps="23.976", pace_fps="23.976"), None, False, [], [], "native"),
    ("g2: a non-HFR 23.976 run paced at 30 with no conform line is INVALID native-pace",
     dict(HFR_RUN, source_advanced=480, required_source_frames=480, native_fps="23.976", pace_fps="30.000"), None, True, [PACE_TEXT + "30"], ["conform"], "native"),
    ("h1: a malformed conform line (no playback_fps) -> INVALID", HFR_RUN, _conform_line(playback_fps=None), True, [PACE_TEXT, "malformed"], [], "native"),
    ("h2: conform clip_fps off the native fps -> INVALID", HFR_RUN, _conform_line(clip_fps="29.970"), True, [PACE_TEXT, "does not match native_fps"], [], "native"),
    ("h3: conform never speeds a clip up (playback above clip) -> INVALID",
     dict(HFR_RUN, source_advanced=480, required_source_frames=480, native_fps="23.976", pace_fps="30.000"),
     _conform_line(clip_fps="23.976", playback_fps="30.000"), True, [PACE_TEXT, "never speeds"], [], "native"),
    ("h4: an fps override is still INVALID under a proven conform", dict(HFR_RUN, fps_override=1), _conform_line(), True, ["override"], [PACE_TEXT], "conform"),
    # MERGE-MASTER r4 (Grok G1 / adversary A3): NaN and Infinity parse as doubles and fail every ordered comparison, so before r4 the gui-smoke
    # and AttrCuda oracles PROVED a conform line carrying them (and accepted a NaN summary pace); every oracle now rejects them first.
    ("i1: conform playback_fps=NaN -> INVALID", HFR_RUN, _conform_line(playback_fps="NaN"), True, [PACE_TEXT, "conform relaxation not applied"], [], "native"),
    ("i2: conform playback_fps=Infinity -> INVALID", HFR_RUN, _conform_line(playback_fps="Infinity"), True, [PACE_TEXT, "conform relaxation not applied"], [], "native"),
    ("i3: conform playback_fps=-Infinity -> INVALID", HFR_RUN, _conform_line(playback_fps="-Infinity"), True, [PACE_TEXT, "conform relaxation not applied"], [], "native"),
    ("i4: conform clip_fps=NaN -> INVALID", HFR_RUN, _conform_line(clip_fps="NaN"), True, [PACE_TEXT, "conform relaxation not applied"], [], "native"),
    ("i5: conform clip_fps=Infinity -> INVALID", HFR_RUN, _conform_line(clip_fps="Infinity"), True, [PACE_TEXT, "conform relaxation not applied"], [], "native"),
    ("i6: summary pace_fps=NaN under a sound conform line -> INVALID", dict(HFR_RUN, pace_fps="NaN"), _conform_line(), True,
     ["pace_fps=NaN", "present engine pace that is not positive"], [], "native"),
    ("i7: summary pace_fps=NaN with no conform line -> INVALID", dict(HFR_RUN, pace_fps="NaN"), None, True, ["pace_fps=NaN", "present engine pace that is not positive"], [], "native"),
    ("i8: summary pace_fps=Infinity -> INVALID", dict(HFR_RUN, pace_fps="Infinity"), _conform_line(), True, ["present engine pace that is not positive"], [], "native"),
    ("i9: summary native_fps=NaN -> INVALID", dict(HFR_RUN, native_fps="NaN"), _conform_line(), True, ["native_fps=NaN", "native frame rate is unknown"], [], "native"),
    ("i10: summary native_fps=Infinity -> INVALID", dict(HFR_RUN, native_fps="Infinity"), _conform_line(), True, ["native frame rate is unknown"], [], "native"),
    # MERGE-MASTER r7 (sol r6 B1, Dot ask 6545453593): sol's literal row. conform_active=1 with clip = playback = native = pace = 59.94 (target 24, threshold
    # 30 logged) is native-rate playback: no conform happened, so no oracle may PROVE a conform from it (paceRule native). Before r7 all three proved it.
    # The source frames here are native-paced and enough, so the source-frame verdict itself is valid; a REQUESTED conform-on arm is INVALID
    # (ConformAwareReceiptOracleTests.test_a_requested_conform_arm_at_the_native_rate_is_never_honoured).
    ("j1: sol r6 B1 -- conform_active=1 at the native rate (clip = playback = native = pace = 59.94) proves no conform",
     dict(HFR_RUN, session=3, source_advanced=1499, required_source_frames=1499, native_fps="59.940", pace_fps="59.940"),
     _conform_line("3", clip_fps="59.940", playback_fps="59.940", conform_env_override=1), False, [], [PACE_TEXT], "native"),
    ("j2: a sound conform well inside the clip rate (59.94 clip played at 50) stays proven",
     dict(HFR_RUN, pace_fps="50.000"), _conform_line(playback_fps="50.000", conform_target="50.000"), False, [], [PACE_TEXT], "conform"),
    ("j3: a 23.976 clip whose conform line claims active=1 at 23.976 proves no conform (the native rule judges it)",
     dict(HFR_RUN, source_advanced=480, required_source_frames=480, native_fps="23.976", pace_fps="23.976"),
     _conform_line(clip_fps="23.976", playback_fps="23.976"), False, [], [], "native"),
    # MERGE-MASTER r8 (sol r7 B1, issuecomment-6549349607): sol's literal row. native = pace = 59.94, clip 60, playback 59.69, conform_active=1. Each tolerance
    # passed on its own (clip/native 0.06, playback/pace 0.25, 59.69 < 60 x 0.995), so before r8 all three oracles PROVED a conform from native engine pace.
    # Now the clip must equal native at print precision and the engine pace must sit below native by more than the margin: no proof, the native rule judges.
    ("k1: sol r7 B1 -- stacked tolerances: native = pace = 59.94, clip 60, playback 59.69, active=1 proves no conform",
     dict(HFR_RUN, session=3, source_advanced=1499, required_source_frames=1499, native_fps="59.940", pace_fps="59.940"),
     _conform_line("3", clip_fps="60.000", playback_fps="59.690", conform_env_override=1), False, [], [PACE_TEXT], "native"),
    # key3 CONFORM-PROOF-CLIP-NATIVE-EXACT-1: clip_fps and native_fps print one value to 3 decimals; a real 24-fps conform whose clip is off native by even one
    # print unit is not proven (before r8 the 0.5 % tolerance proved it), so the native rule judges pace 24 against 59.94.
    ("k2: clip_fps 60.000 vs native 59.940 under a real 24-fps conform proves no conform",
     HFR_RUN, _conform_line(clip_fps="60.000"), True, [PACE_TEXT, "does not match native_fps"], [], "native"),
    ("k3: clip_fps one print unit off native (59.941 vs 59.940) proves no conform",
     HFR_RUN, _conform_line(clip_fps="59.941"), True, [PACE_TEXT, "does not match native_fps"], [], "native"),
    # The engine-pace check alone: clip = native = 59.94, playback 59.63 (below 59.94 x 0.995 = 59.6403) agrees with pace 59.90 (|0.27| <= 0.2995), but the
    # engine paced within 0.5 % of native. Before r8 this proved a conform; now no proof, and the native rule passes it (pace 59.90 vs native 59.94).
    ("k4: engine pace within 0.5 % of native (59.90 vs 59.94) proves no conform even with playback 59.63 below the clip margin",
     dict(HFR_RUN, pace_fps="59.900"), _conform_line(playback_fps="59.630"), False, [], [PACE_TEXT], "native"),
    # The r7 playback/clip check alone (the engine-pace check would pass it): playback 59.65 is within 0.5 % of clip 59.94, the engine paced at 59.40
    # (|0.25| <= 0.297). No proof, so the native rule judges pace 59.40 against 59.94 and names why the relaxation was refused.
    ("k5: playback within 0.5 % of the clip rate proves no conform even with the engine pace below the native margin",
     dict(HFR_RUN, pace_fps="59.400"), _conform_line(playback_fps="59.650"), True, [PACE_TEXT, "indistinguishable from native pace"], [], "native"),
]


def _run_oracle_table(script_body: str, cases: list[dict]) -> list[dict]:
    with tempfile.TemporaryDirectory(prefix="conform-oracle-") as tmp:
        table = Path(tmp) / "cases.json"
        table.write_text(json.dumps(cases), encoding="utf-8")
        proc = _pwsh(f"$cases = @(Get-Content -Raw -LiteralPath {_q(table)} | ConvertFrom-Json)\n{script_body}\n"
                     "ConvertTo-Json -Compress -Depth 4 -InputObject @($out)")
    return _decoded(proc)


def _dv_block(summary: dict, conform: str | None) -> dict:
    """The receipt `playback` block Get-DvPlaybackEvidence would record from these run-log lines (the conform fields mirror the log line).
    A non-finite rate stays its log text ('NaN', 'Infinity'): JSON has no NaN, and ConvertTo-DvDouble parses the text to the same double."""
    def rate(v: object) -> float | str:
        x = float(v)  # type: ignore[arg-type]
        return x if math.isfinite(x) else str(v)
    block = dict(sourceAdvanced=int(summary["source_advanced"]), requiredSourceFrames=int(summary["required_source_frames"]),
                 nativeFps=rate(summary["native_fps"]), paceFps=rate(summary["pace_fps"]), fpsOverride=int(summary["fps_override"]),
                 wrapped=False, wrapCount=0, expectedRunNonce=DV_NONCE, observedRunNonce=DV_NONCE, manifestRunNonce=DV_NONCE,
                 logShaBound=True, settingsIsolated=True, jobFailures=[], fixtureRehearsal=False, clipId="CLIP",
                 summarySession=str(summary["session"]), conformLinePresent=conform is not None)
    if conform is not None:
        f = dict(re.findall(r"(\w+)=(\S+)", conform))
        block.update(conformSession=f.get("session"), conformActive=int(f["conform_active"]) if "conform_active" in f else None,
                     conformClipFps=rate(f["clip_fps"]) if "clip_fps" in f else None,
                     conformPlaybackFps=rate(f["playback_fps"]) if "playback_fps" in f else None)
    return block


@requires_pwsh
class ConformAwareReceiptOracleTests(_RowCase):
    """HFR-CONFORM-AWARE-RECEIPT-ORACLES-1: one case table, executed through all three receipt oracles."""

    MODULE = SourceFramesOracleParityTests.MODULE
    DV_MODULE = PROFILING / "dual-venue" / "DualVenueRunner.psm1"

    @classmethod
    def setUpClass(cls) -> None:
        rows = [{"summary": _summary_line(**summary), "conform": conform, "block": _dv_block(summary, conform)} for _n, summary, conform, *_r in CONFORM_CASES]
        cls.gate = _run_oracle_table(
            f". {_q(GATE)}\n$out = foreach ($c in $cases) {{ $s = Convert-PlaybackLogLineToObject $c.summary; "
            f"$v = Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} -ConformLine $c.conform; "
            "[pscustomobject]@{ invalid = [bool]$v.invalid; failures = @($v.failures); paceRule = $v.paceRule } }", rows)
        cls.attr = _run_oracle_table(
            f"Import-Module {_q(cls.MODULE)} -Force -DisableNameChecking\n$out = foreach ($c in $cases) {{ "
            f"$v = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine $c.summary -ExpectedRunNonce {_q(RUN_NONCE)} -ConformLine $c.conform; "
            "[pscustomobject]@{ invalid = [bool]$v.invalid; failures = @($v.failures); paceRule = $v.paceRule } }", rows)
        cls.dv = _run_oracle_table(
            f"Import-Module {_q(cls.DV_MODULE)} -Force -DisableNameChecking\n$out = foreach ($c in $cases) {{ "
            "$p = @(Get-DvPlaybackProblems -Playback $c.block -ExpectedClipId 'CLIP'); $proof = Get-DvConformPaceProof -Playback $c.block; "
            "[pscustomobject]@{ invalid = ($p.Count -gt 0); failures = $p; paceRule = $(if ($proof.proven) { 'conform' } else { 'native' }) } }", rows)

    def test_every_case_is_judged_as_the_hub_ruling_says_by_each_of_the_three_oracles(self) -> None:
        for index, (name, _summary, _conform, invalid, must, must_not, _rule) in enumerate(CONFORM_CASES):
            for carrier, results in (("gui-smoke gate", self.gate), ("AttrCuda module", self.attr), ("dual-venue reader", self.dv)):
                with self.subTest(case=name, oracle=carrier):
                    got = results[index]
                    text = " | ".join(got["failures"])
                    self.assertEqual(got["invalid"], invalid, text)
                    for needle in must:
                        self.assertIn(needle, text)
                    for needle in must_not:
                        self.assertNotIn(needle, text)

    def test_parity_the_three_oracles_agree_on_valid_invalid_and_the_pace_rule_in_every_case(self) -> None:
        for index, (name, *_rest, rule) in enumerate(CONFORM_CASES):
            with self.subTest(case=name):
                got = [r[index] for r in (self.gate, self.attr, self.dv)]
                self.assertEqual({g["invalid"] for g in got}, {CONFORM_CASES[index][3]}, got)
                self.assertEqual([g["paceRule"] for g in got], [rule] * 3, got)

    def test_the_real_ab404cff_receipt_is_valid_under_the_hfr_amendment(self) -> None:
        """The receipt PLAYBACK-HFR-CONFORM-DEFAULT-1's Bachelor leg wrote: 600/600, native 59.94, pace 24, conformed. Before the owner's
        2026-10-15 amendment its one remaining reason was the 20 s floor (reason two, the pace, went with the conform proof); 600 source
        frames ARE 10 s of 59.94 footage, so PLAYBACK-CLIP-LENGTH-HFR-10S-1 clears reason one too -- and one frame less is still INVALID."""
        for results in (self.gate, self.attr, self.dv):
            self.assertEqual(results[0]["failures"], [], results[0])
            self.assertFalse(results[0]["invalid"], results[0])
            self.assertEqual(len(results[1]["failures"]), 1, results[1])
            self.assertIn("required_source_frames=599 is under ceil(10 s x native_fps=59.94)", results[1]["failures"][0])

    def test_an_unproven_conform_line_says_why_the_relaxation_was_not_applied(self) -> None:
        for results in (self.gate, self.attr, self.dv):
            self.assertIn("conform relaxation not applied", " | ".join(results[6]["failures"]))      # d: inactive
            self.assertNotIn("conform relaxation", " | ".join(results[5]["failures"]))               # c: no line at all keeps the native text unchanged

    def test_a_requested_conform_arm_at_the_native_rate_is_never_honoured(self) -> None:
        """MERGE-MASTER r7 (sol r6 B1, Dot ask 6545453593): sol's literal repro through the dual-venue arm verdict and the playback block with
        playbackConform=on: session=3, sourceAdvanced=requiredSourceFrames=1499, native=pace=clip=playback=59.94, conformActive=1,
        conformEnvOverride=1. Before r7: proven=true, honoured=true, valid=true. Now: not proven (no conform happened), not honoured, INVALID.
        Controls: the sound 24-fps conform stays proven/honoured/valid, and the conform-OFF native arm stays honoured."""
        sol = dict(conformLinePresent=True, summarySession="3", conformSession="3", conformActive=1, conformEnvOverride=1, conformClipFps=59.94,
                   conformPlaybackFps=59.94, nativeFps=59.94, paceFps=59.94, sourceAdvanced=1499, requiredSourceFrames=1499, fpsOverride=0, wrapped=False,
                   wrapCount=0, expectedRunNonce=DV_NONCE, observedRunNonce=DV_NONCE, manifestRunNonce=DV_NONCE, logShaBound=True, settingsIsolated=True,
                   jobFailures=[], fixtureRehearsal=False, clipId="CLIP")
        # MERGE-MASTER r8 (sol r7 B1): sol's stacked-tolerance repro (clip 60 / playback 59.69 / native = pace = 59.94), the engine-pace-only shape,
        # and key3's near-native reason (CONFORM-PROOF-NEAR-NATIVE-REASON-1: clip 30.1 played at 30 is indistinguishable from native pace, not "no conform").
        rows = [("sol-on", "on", sol), ("sound-on", "on", dict(sol, conformPlaybackFps=24.0, paceFps=24.0)),
                ("native-off", "off", dict(sol, conformActive=0, conformEnvOverride=0)),
                ("sol-r7-on", "on", dict(sol, conformClipFps=60.0, conformPlaybackFps=59.69)),
                ("pace-native-on", "on", dict(sol, conformPlaybackFps=59.63, paceFps=59.90)),
                ("near-native-on", "on", dict(sol, conformClipFps=30.1, nativeFps=30.1, conformPlaybackFps=30.0, paceFps=30.0, requiredSourceFrames=602,
                                              sourceAdvanced=602))]
        got = {r["name"]: r for r in _run_oracle_table(
            f"Import-Module {_q(self.DV_MODULE)} -Force -DisableNameChecking\n$out = foreach ($c in $cases) {{ "
            "$spec = [pscustomobject]@{ generatorArgs = [pscustomobject]@{ playbackConform = $c.arm } }; $proof = Get-DvConformPaceProof -Playback $c.block; "
            "$arm = Get-DvConformArmVerdict -Spec $spec -Playback $c.block; "
            "$p = @(Get-DvPlaybackProblems -Playback $c.block -ExpectedClipId 'CLIP' -RequestedConform $c.arm); "
            "[pscustomobject]@{ name = $c.name; proven = [bool]$proof.proven; why = [string]$proof.reason; honoured = [bool]$arm.honoured; "
            "blocks = [bool]$arm.blocks; armReason = [string]$arm.reason; valid = ($p.Count -eq 0); problems = @($p) } }",
            [{"name": n, "arm": a, "block": b} for n, a, b in rows])}
        s = got["sol-on"]
        self.assertEqual((s["proven"], s["honoured"], s["blocks"], s["valid"]), (False, False, True, False), s)
        self.assertIn("no conform is proven", s["why"])
        self.assertIn("indistinguishable from native pace", s["armReason"])
        self.assertTrue(any("CONFORM_PACE_NOT_PROVEN" in p and "no conform is proven" in p for p in s["problems"]), s["problems"])
        self.assertEqual((got["sound-on"]["proven"], got["sound-on"]["honoured"], got["sound-on"]["valid"]), (True, True, True), got["sound-on"])
        self.assertEqual((got["native-off"]["honoured"], got["native-off"]["valid"]), (True, True), got["native-off"])
        # r8: sol's r7 repro -- before r8 proven=true, honoured=true, blocks=false, valid=true.
        r7 = got["sol-r7-on"]
        self.assertEqual((r7["proven"], r7["honoured"], r7["blocks"], r7["valid"]), (False, False, True, False), r7)
        self.assertIn("clip_fps=60 does not match native_fps=59.94", r7["why"])
        self.assertTrue(any("CONFORM_PACE_NOT_PROVEN" in p for p in r7["problems"]), r7["problems"])
        pn = got["pace-native-on"]
        self.assertEqual((pn["proven"], pn["honoured"], pn["blocks"], pn["valid"]), (False, False, True, False), pn)
        self.assertIn("pace_fps=59.9 is within 0.5 % of native_fps=59.94: the engine ran at native pace", pn["why"])
        nn = got["near-native-on"]
        self.assertEqual((nn["proven"], nn["honoured"]), (False, False), nn)
        self.assertIn("is within 0.5 % of clip_fps=30.1: indistinguishable from native pace, so no conform is proven", nn["why"])
        self.assertNotIn("no conform happened", nn["why"])

    def test_the_three_conform_proofs_share_one_reduction_margin_and_one_print_tolerance(self) -> None:
        """MERGE-MASTER r8 (sol r7 B1): the 'measurably below native' margin and the clip/native print tolerance are named constants mirrored in the three
        siblings; this pins them equal, single-assigned, and used by every check that needs them (a sibling that drifts or inlines a literal goes red)."""
        uses = {"$conformReductionMargin": 3, "$conformPrintTolerance": 2}
        values: dict[str, set[str]] = {name: set() for name in uses}
        proofs = ((GATE, "Get-GuiSmokeConformPaceProof"), (self.MODULE, "Get-AttrCudaConformAwareSourceFramesVerdict"), (self.DV_MODULE, "Get-DvConformPaceProof"))
        for path, function in proofs:
            whole = path.read_text(encoding="utf-8")
            start = whole.index(f"function {function} {{")
            end = whole.find("\nfunction ", start + 1)
            text = whole[start:] if end < 0 else whole[start:end]
            for name, min_count in uses.items():
                with self.subTest(file=path.name, constant=name):
                    assigned = re.findall(re.escape(name) + r" = ([0-9.]+)\b", text)
                    self.assertEqual(len(assigned), 1, f"{name} must be assigned exactly once in {path.name}: {assigned}")
                    values[name].add(assigned[0])
                    self.assertGreaterEqual(text.count(name), min_count, f"{name} is assigned but not used by every check in {path.name}")
            for literal in ("0.995", "(0.005 * $native)"):
                self.assertNotIn(literal, text, f"{path.name} inlines a conform-proof margin instead of the named constant")
        self.assertEqual(values, {"$conformReductionMargin": {"0.005"}, "$conformPrintTolerance": {"0.0005"}})

    def test_a_non_boolean_conform_line_flag_is_absent_never_present_and_never_a_throw(self) -> None:
        """MERGE-MASTER r8 (fable r7 hardening / producer adversary A3): conformLinePresent that is not a real boolean (an array, a string) is ABSENT to both the
        proof and the requested-arm verdict -- never a throw at [int]$present and never a present line that proves a conform."""
        sound = dict(conformLinePresent=True, summarySession="3", conformSession="3", conformActive=1, conformEnvOverride=1, conformClipFps=59.94,
                     conformPlaybackFps=24.0, nativeFps=59.94, paceFps=24.0)
        rows = [("bool", True), ("empty-array", []), ("array-false", [False]), ("array-true", [True]), ("string", "true")]
        got = {r["name"]: r for r in _run_oracle_table(
            f"Import-Module {_q(self.DV_MODULE)} -Force -DisableNameChecking\n$spec = [pscustomobject]@{{ generatorArgs = [pscustomobject]@{{ playbackConform = 'on' }} }}\n"
            "$out = foreach ($c in $cases) { try { $proof = Get-DvConformPaceProof -Playback $c.block; $arm = Get-DvConformArmVerdict -Spec $spec -Playback $c.block; "
            "[pscustomobject]@{ name = $c.name; proven = [bool]$proof.proven; present = [bool]$proof.present; blocks = [bool]$arm.blocks; err = '' } } "
            "catch { [pscustomobject]@{ name = $c.name; proven = $null; present = $null; blocks = $null; err = [string]$_ } } }",
            [{"name": n, "block": dict(sound, conformLinePresent=v)} for n, v in rows])}
        self.assertEqual((got["bool"]["proven"], got["bool"]["blocks"]), (True, False), got["bool"])
        for name, _value in rows[1:]:
            with self.subTest(name):
                self.assertEqual(got[name]["err"], "", got[name])
                self.assertEqual((got[name]["proven"], got[name]["present"], got[name]["blocks"]), (False, False, True), got[name])

    def test_the_dual_venue_evidence_block_records_the_conform_fields_and_which_rule_judged_the_pace(self) -> None:
        """Get-DvPlaybackEvidence end to end, from the run log: the conform line's values and paceRule land on the block and a key can re-derive them."""
        import hashlib

        def evidence(log_lines: list[str]) -> dict:
            log = "\n".join(log_lines) + "\n"
            result = {"evidence": {"runNonce": DV_NONCE, "runLogSnapshot": {"sha256": hashlib.sha256(log.encode()).hexdigest()}}}
            proc = _pwsh(
                f"Import-Module {_q(self.DV_MODULE)} -Force -DisableNameChecking\n"
                f"$res = {_q(json.dumps(result))} | ConvertFrom-Json\n"
                f"$sum = [pscustomobject]@{{ clipId = 'CLIP'; fixtureRehearsal = $false }}\n"
                f"Get-DvPlaybackEvidence -Summary $sum -EvidenceManifest $null -ResultJson $res -LogText {_q(log)} "
                f"-LogSha256 {_q(hashlib.sha256(log.encode()).hexdigest())} -ExpectedClipId 'CLIP' | ConvertTo-Json -Compress -Depth 6")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return json.loads(proc.stdout)

        summary = _summary_line(**dict(HFR_RUN, run_nonce=DV_NONCE))
        base = ["playback_smoke.measured_session id=7", "interaction_trace event=automation.pacing_isolated settings_store=run_scoped", summary]
        conformed = evidence(base + [_conform_line("7"), _conform_line("8", conform_active=0)])
        self.assertTrue(conformed["valid"], conformed["invalidReasons"])
        self.assertEqual((conformed["paceRule"], conformed["conformPlaybackFps"], conformed["conformClipFps"], conformed["conformActive"],
                          conformed["conformSession"], conformed["summarySession"]), ("conform", 24.0, 59.94, 1, "7", "7"))
        bare = evidence(base)
        self.assertFalse(bare["valid"])
        self.assertEqual((bare["paceRule"], bare["conformLinePresent"]), ("native", False))
        self.assertTrue(any(PACE_TEXT in r for r in bare["invalidReasons"]), bare["invalidReasons"])
        # PLAYBACK-CLIP-LENGTH-HFR-10S-1: the ab404cff shape (600/600) is 10 s of 59.94 footage, valid end to end; one frame less is the
        # HFR floor's one reason.
        hfr10 = evidence([base[0], base[1], _summary_line(**dict(HFR_RUN, run_nonce=DV_NONCE, source_advanced=600, required_source_frames=600)), _conform_line("7")])
        self.assertTrue(hfr10["valid"], hfr10["invalidReasons"])
        short = evidence([base[0], base[1], _summary_line(**dict(HFR_RUN, run_nonce=DV_NONCE, source_advanced=599, required_source_frames=599)), _conform_line("7")])
        self.assertEqual(len(short["invalidReasons"]), 1, short["invalidReasons"])
        self.assertIn(HFR_FLOOR_TEXT, short["invalidReasons"][0])

    def test_mutation_a_conform_blind_pace_rule_or_a_relaxed_floor_is_caught(self) -> None:
        """Each oracle's relaxation switch is mutated; the case table must flag it (a green mutant means the table does not pin that arm)."""
        mutants = {
            "gate: conform never relaxes": (GATE, "if ($conformProof.proven) {", "if ($false) {"),
            "gate: conform always relaxes": (GATE, "if ($conformProof.proven) {", "if ($true) {"),
            "gate: inactive line accepted": (GATE, "} elseif ($active -ne 1) {", "} elseif ($false) {"),
            "gate: session not checked": (GATE, "$out.session -cne [string]$SummarySession", "$false"),
            "attr: conform never relaxes": (self.MODULE, "if ($conformProven) { $judged =", "if ($false) { $judged ="),
            "attr: inactive line accepted": (self.MODULE, "} elseif ($cn['conform_active'] -ne 1) {", "} elseif ($false) {"),
            "dv: conform never relaxes": (self.DV_MODULE, "if ($conformProof.proven) {\n            $conformPlayback", "if ($false) {\n            $conformPlayback"),
            "dv: inactive line accepted": (self.DV_MODULE, "if ($active -ne 1) {", "if ($false) {"),
            "attr: session not checked": (self.MODULE, "[string]$cf['session'] -cne $summarySession", "$false"),
            "dv: session not checked": (self.DV_MODULE, "$conformSession -cne $summarySession", "$false"),
            # MERGE-MASTER r7 (sol r6 B1): drop the 'no conform happened' check and row j1 proves a conform again.
            "gate: native-rate conform accepted": (GATE, "} elseif ($play -ge ($clip * (1 - $conformReductionMargin))) {", "} elseif ($false) {"),
            "attr: native-rate conform accepted": (self.MODULE, "} elseif ($conformPlaybackFps -ge ($conformSourceFps * (1 - $conformReductionMargin))) {", "} elseif ($false) {"),
            "dv: native-rate conform accepted": (self.DV_MODULE, "if ($play -ge ($clip * (1 - $conformReductionMargin))) {", "if ($false) {"),
            # MERGE-MASTER r8 (sol r7 B1): drop the engine-pace check and k1 / k4 prove a conform again; relax the clip/native match back to the 0.5 %
            # tolerance (key3 CONFORM-PROOF-CLIP-NATIVE-EXACT-1) and k2 / k3 prove a conform again.
            "gate: native engine pace accepted": (GATE, "} elseif ($pace -ge ($native * (1 - $conformReductionMargin))) {", "} elseif ($false) {"),
            "attr: native engine pace accepted": (self.MODULE, "} elseif ($pace -ge ($native * (1 - $conformReductionMargin))) {", "} elseif ($false) {"),
            "dv: native engine pace accepted": (self.DV_MODULE, "if ($pace -ge ($native * (1 - $conformReductionMargin))) {", "if ($false) {"),
            "gate: clip off native tolerated": (GATE, "[Math]::Abs($clip - $native) -gt $conformPrintTolerance", "[Math]::Abs($clip - $native) -gt (0.005 * $native)"),
            "attr: source off native tolerated": (self.MODULE, "[Math]::Abs($conformSourceFps - $native) -gt $conformPrintTolerance",
                                                  "[Math]::Abs($conformSourceFps - $native) -gt (0.005 * $native)"),
            "dv: clip off native tolerated": (self.DV_MODULE, "[Math]::Abs($clip - $native) -gt $conformPrintTolerance", "[Math]::Abs($clip - $native) -gt (0.005 * $native)"),
        }
        rows = [{"summary": _summary_line(**summary), "conform": conform, "block": _dv_block(summary, conform)} for _n, summary, conform, *_r in CONFORM_CASES]
        with tempfile.TemporaryDirectory(prefix="conform-mutant-") as tmp:
            for name, (path, needle, replacement) in mutants.items():
                with self.subTest(name):
                    text = path.read_text(encoding="utf-8").replace("\r\n", "\n")
                    self.assertIn(needle, text, f"mutation anchor vanished: {name}")
                    mutant = Path(tmp) / f"{abs(hash(name))}{path.suffix}"
                    mutant.write_text(text.replace(needle, replacement, 1), encoding="utf-8")
                    if name.startswith("gate"):
                        body = (f". {_q(mutant)}\n$out = foreach ($c in $cases) {{ $s = Convert-PlaybackLogLineToObject $c.summary; "
                                f"$v = Get-GuiSmokeSourceFramesVerdict -Summary $s -ExpectedRunNonce {_q(RUN_NONCE)} -ConformLine $c.conform; "
                                "[pscustomobject]@{ invalid = [bool]$v.invalid; paceRule = $v.paceRule } }")
                    elif name.startswith("attr"):
                        body = (f"Import-Module {_q(mutant)} -Force -DisableNameChecking\n$out = foreach ($c in $cases) {{ "
                                f"$v = Get-AttrCudaConformAwareSourceFramesVerdict -SummaryLine $c.summary -ExpectedRunNonce {_q(RUN_NONCE)} -ConformLine $c.conform; "
                                "[pscustomobject]@{ invalid = [bool]$v.invalid; paceRule = $v.paceRule } }")
                    else:
                        body = (f"Import-Module {_q(mutant)} -Force -DisableNameChecking\n$out = foreach ($c in $cases) {{ "
                                "$p = @(Get-DvPlaybackProblems -Playback $c.block -ExpectedClipId 'CLIP'); $proof = Get-DvConformPaceProof -Playback $c.block; "
                                "[pscustomobject]@{ invalid = ($p.Count -gt 0); paceRule = $(if ($proof.proven) { 'conform' } else { 'native' }) } }")
                    got = _run_oracle_table(body, rows)
                    wanted = [(c[3], c[6]) for c in CONFORM_CASES]
                    self.assertNotEqual([(g["invalid"], g["paceRule"]) for g in got], wanted, f"mutant '{name}' survived the case table")


class JobGeneratorContractTests(_RowCase):
    """4. The job generator passes the play window through and never hard-codes 40."""

    def test_the_emitted_command_uses_the_play_window_not_a_literal(self) -> None:
        text = JOB_GENERATOR.read_text(encoding="utf-8")
        self.assertNotRegex(text, r"-Seconds\s+40\b")
        self.assertIn("-Seconds $PlaySeconds", text)
        self.assertIn("[int]$PlaySeconds = 25", text)
        self.assertIn("$PlaySeconds = __PLAY_SECONDS__", text)

    def test_the_play_window_floor_is_the_owner_minimum(self) -> None:
        text = JOB_GENERATOR.read_text(encoding="utf-8")
        # PLAYBACK-CLIP-LENGTH-HFR-10S-1: the generator never opens an owner clip, so it admits the lowest floor (an HFR clip's 10 s);
        # the runner applies the clip's own floor from its header at the venue.
        self.assertRegex(text, r"\[ValidateRange\(10, 3600\)\]\s*\[int\]\$PlaySeconds")

    def test_a_fixture_id_is_refused_at_generation_with_the_shared_verdict(self) -> None:
        text = JOB_GENERATOR.read_text(encoding="utf-8")
        self.assertIn("gui-smoke-length-gate.ps1", text)
        self.assertIn("PLAYBACK_ATTR3_$($fixtureLengthGate.message)", text)


# ---- 4b. the option classes: the app's own option tables vs the gate's policy -----------------------

MAIN_CPP = ROOT / "platform" / "qt" / "main.cpp"
_OPTION = re.compile(
    r'QCommandLineOption(?:\s+\w+)?\(\s*(?:QStringList\(\)\s*<<\s*)?QStringLiteral\("([^"]+)"\)'
    r'(?:\s*<<\s*QStringLiteral\("([^"]+)"\))?')


def _declared_options(function_signature: str) -> set[str]:
    """Every option name (long and short) the named parser function in main.cpp declares."""
    text = MAIN_CPP.read_text(encoding="utf-8")
    start = text.index(function_signature)
    end = text.index("parser.process(app);", start)
    names: set[str] = set()
    for match in _OPTION.finditer(text[start:end]):
        names.update(group for group in match.groups() if group)
    return names


# What the class test PINS (independent of the gate's own tables): which app options a pass-through
# argument may never carry. Changing this set is a decision a reviewer reads.
SMOKE_REFUSED = {
    "gui-smoke-playback", "i", "input", "seconds", "start-frame", "presented-frames", "loop", "launch-only",
    "exercise-clip-lifecycle-stress", "stress-switch-input", "stress-switch-at-ms", "stress-seek-frame",
}
PROFILE_PLAY = {"exercise-play-action", "exercise-look-assist-toggle", "exercise-look-assist-settle"}
PROFILE_REFUSED = {"profile-playback", "i", "input"}


def _policy(name: str) -> dict:
    proc = _pwsh(f". {_q(GATE)}; ${name} | ConvertTo-Json -Compress")
    return _decoded(proc)


def _pass_through(arguments: list[str], context: str = "gui-smoke") -> dict:
    array = "@(" + ",".join(_q(a) for a in arguments) + ")" if arguments else "@()"
    proc = _pwsh(
        f". {_q(GATE)}; Test-GuiSmokePassThroughArguments -Arguments {array} -Context {context} "
        "| ConvertTo-Json -Compress")
    return _decoded(proc)


@requires_pwsh
class AppOptionClassTests(_RowCase):
    """The class: enumerate EVERY option the app's playback parsers accept and pin which are refused."""

    def test_the_smoke_policy_classifies_exactly_the_options_the_app_declares(self) -> None:
        declared = _declared_options("static int runGuiPlaybackSmoke(")
        self.assertIn("loop", declared)
        self.assertIn("launch-only", declared)
        policy = _policy("script:GuiSmokeOptionPolicy")
        self.assertEqual(
            sorted(declared - set(policy)), [],
            "the app declares gui-smoke options the gate's policy does not classify; add each to "
            "$script:GuiSmokeOptionPolicy in gui-smoke-length-gate.ps1 (refuse unless it cannot change "
            "what is played or for how long)")
        self.assertEqual(sorted(set(policy) - declared), [], "the policy names options the app no longer declares")

    def test_the_seek_frame_list_is_allowed_because_it_never_plays(self) -> None:
        # CONTACT-SHEET-SEEK-FRAME-LIST-APP-1: the list only picks which frames the seek capture AFTER the
        # stop lands on; it never plays and never changes what is played or for how long.
        self.assertIn("contact-sheet-seek-frames", _declared_options("static int runGuiPlaybackSmoke("))
        policy = _policy("script:GuiSmokeOptionPolicy")
        self.assertEqual(policy.get("contact-sheet-seek-frames"), "allow")
        ok = _pass_through(["--contact-sheet-seek-frames", "50,150"])
        self.assertEqual(ok["verdict"], "OK", ok)

    def test_the_smoke_refused_set_is_pinned(self) -> None:
        policy = _policy("script:GuiSmokeOptionPolicy")
        self.assertEqual({k for k, v in policy.items() if v == "refuse"}, SMOKE_REFUSED)
        self.assertEqual({v for v in policy.values()}, {"refuse", "allow"})

    def test_the_profile_policy_classifies_exactly_the_options_the_app_declares(self) -> None:
        declared = _declared_options("static int runPlaybackProfile(")
        policy = _policy("script:PlaybackProfileOptionPolicy")
        self.assertEqual(sorted(declared - set(policy)), [], "unclassified --profile-playback options")
        self.assertEqual(sorted(set(policy) - declared), [], "stale profile policy entries")
        self.assertEqual({k for k, v in policy.items() if v == "play"}, PROFILE_PLAY)
        self.assertEqual({k for k, v in policy.items() if v == "refuse"}, PROFILE_REFUSED)

    def test_every_pinned_option_is_refused_by_the_real_function_in_every_spelling(self) -> None:
        for name in sorted(SMOKE_REFUSED):
            for spelling in (f"--{name}", f"-{name}", f"--{name.upper()}", f"/{name}", f"--{name}=1"):
                with self.subTest(option=name, spelling=spelling):
                    verdict = _pass_through([spelling])
                    self.assertEqual(verdict["verdict"], "PASS_THROUGH_REFUSED", verdict)
                    self.assertEqual(verdict["option"], name)

    def test_loop_is_refused_in_the_profile_context_too_and_values_are_not_options(self) -> None:
        self.assertEqual(_pass_through(["--loop"], "profile")["verdict"], "PASS_THROUGH_REFUSED")
        ok = _pass_through(["--scope", "none", "C:\\some\\path\\clip", "--no-zebras"])
        self.assertEqual(ok["verdict"], "OK", ok)

    def test_the_refusal_message_never_names_a_path(self) -> None:
        verdict = _pass_through(["--input=C:\\owner\\distinctive_name_xyz"])
        self.assertEqual(verdict["verdict"], "PASS_THROUGH_REFUSED")
        self.assertNotIn("distinctive_name_xyz", verdict["message"])

    def test_the_wrap_branches_of_the_engine_are_counted_where_the_position_wraps(self) -> None:
        # sol B4, wiring half: playbackHandling's loop branch AND the drop-frame tick count a wrap; the
        # decision itself is executed by tests/console/test_playback_frame_range.cpp.
        text = MAIN_WINDOW.read_text(encoding="utf-8")
        handling = text[text.index("void MainWindow::playbackHandling(int timeDiff)"):]
        handling = handling[:handling.index("void MainWindow::showPerformanceProfilingDialog")]
        self.assertGreaterEqual(handling.count("m_playbackWrapRecorder.noteEngineWrap("), 2, handling[:200])
        # ... and the summary/gate lines print the recorder (engine count + heuristic), not the flag.
        self.assertEqual(text.count(".arg( bool01( m_playbackWrapRecorder.wrapped() ) )"), 2)
        # ENFORCE-2: wrap_count is engine wraps + jump-to-first + restarts (a replay of any kind), with the
        # two new counters printed beside it.
        self.assertEqual(text.count(".arg( m_playbackWrapRecorder.replayCount() )"), 2)
        self.assertEqual(text.count(".arg( m_playbackWrapRecorder.jumpToFirstCount )"), 2)
        self.assertEqual(text.count(".arg( m_playbackWrapRecorder.restartCount )"), 2)
        self.assertIn("m_playbackWrapRecorder.noteJumpToFirst();", text)
        self.assertIn("m_playbackWrapRecorder.noteRestart()", text)


# ---- 4c. the profile wrapper (sol B3) --------------------------------------------------------------

PROFILE_WRAPPER = PROFILING / "run-release-playback-profile.ps1"


@requires_pwsh
@requires_windows
class ProfileWrapperGateTests(_TmpCase):
    """run-release-playback-profile.ps1 (-ShowWindow, --exercise-play-action ...) goes through the gate."""

    def setUp(self) -> None:
        super().setUp()
        bin_dir = self.tmp / "bin"
        (bin_dir / "platforms").mkdir(parents=True)
        (bin_dir / "platforms" / "qwindows.dll").write_bytes(b"stand-in")
        self.exe = bin_dir / "MLVApp.exe"
        self.exe.write_bytes(b"MZ stand-in, never launched")

    def run_wrapper(self, clip: Path, tail_ps: str = "") -> subprocess.CompletedProcess:
        script = (
            f"& {_q(PROFILE_WRAPPER)} -RepoRoot {_q(ROOT)} -ExePath {_q(self.exe)} -Input {_q(clip)} "
            f"-Output {_q(self.tmp / 'profile.json')} -DryRun {tail_ps}; exit $LASTEXITCODE")
        return _run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script],
            timeout=180)

    def test_sol_b3_exercise_play_action_on_the_tracked_fixture_is_refused(self) -> None:
        # Sol's exact repro: -Input tracked large_dual_iso -Frames 3 -ShowWindow -AdditionalArgs @('--exercise-play-action').
        self.assertTrue(TRACKED_LARGE_FIXTURE.is_file())
        proc = self.run_wrapper(TRACKED_LARGE_FIXTURE, "-Frames 3 -ShowWindow -AdditionalArgs @('--exercise-play-action')")
        self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT", proc.stderr)

    def test_every_play_capable_option_in_every_spelling_is_length_gated(self) -> None:
        short = self.clip("sixteen", FRAMES_SHORT_FIXTURE)
        for option in sorted(PROFILE_PLAY):
            for spelling in (f"--{option}", f"-{option}", f"--{option.upper()}", f"--{option}=1"):
                with self.subTest(spelling):
                    proc = self.run_wrapper(short, f"-AdditionalArgs @({_q(spelling)})")
                    self.assertEqual(proc.returncode, EXIT_TOO_SHORT, proc.stdout + proc.stderr)

    def test_an_unreadable_clip_is_refused_length_unknown(self) -> None:
        proc = self.run_wrapper(self.clip("zero", 0), "-AdditionalArgs @('--exercise-play-action')")
        self.assertEqual(proc.returncode, EXIT_UNKNOWN, proc.stdout + proc.stderr)

    def test_a_long_clip_passes_the_gate_for_a_play_action(self) -> None:
        proc = self.run_wrapper(self.clip("thirty", FRAMES_30S_AT_23976), "-AdditionalArgs @('--exercise-play-action')")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        report = json.loads(proc.stdout)
        self.assertEqual(report["clipLengthGate"], "OK")
        self.assertTrue(report["playCapable"])

    def test_a_decode_only_profile_of_a_short_clip_is_not_playback_and_is_not_gated(self) -> None:
        proc = self.run_wrapper(self.clip("sixteen", FRAMES_SHORT_FIXTURE), "-Frames 3 -ShowWindow")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        report = json.loads(proc.stdout)
        self.assertFalse(report["playCapable"])
        self.assertEqual(report["clipLengthGate"], "NOT_PLAYING")

    def test_loop_mode_changes_clip_changes_and_the_autoplay_hook_are_refused(self) -> None:
        clip = self.clip("thirty", FRAMES_30S_AT_23976)
        for tail in ("-AdditionalArgs @('--loop')", "-AdditionalArgs @('--gui-smoke-playback')",
                     "-AdditionalArgs @('--profile-playback')", "-AdditionalArgs @('-i','other')",
                     "-AdditionalArgs @('--some-new-flag')", "-ExtraEnvironment @('MLVAPP_AUTOPLAY_LOOP=1')"):
            with self.subTest(tail):
                proc = self.run_wrapper(clip, tail)
                self.assertEqual(proc.returncode, EXIT_PASS_THROUGH, proc.stdout + proc.stderr)
                self.assertIn("PASS_THROUGH_REFUSED", proc.stderr)


# ---- 5. the scan: no launcher may play the app without the gate --------------------------------------
# Files under tools/ that launch the app WITHOUT going through the gate. Every entry carries its reason;
# adding one is a decision a reviewer reads, not a default. NONE of these may pass --loop, forward
# arbitrary arguments, or name a play-capable option (asserted below, so the "decode only" claim is
# checked, not trusted).
PLAYBACK_LAUNCH_ALLOWLIST: dict[str, str] = {
    "tools/profiling/run-release-gui-smoke.ps1":
        "THE choke point: it dot-sources the gate and applies it before any launch (asserted below).",
    "tools/profiling/gui-smoke-length-gate.ps1":
        "the gate itself: it NAMES every play token in order to refuse them and never launches the app.",
    "tools/profiling/bachelor/AttrCudaArtifacts.psm1":
        "spells `--gui-smoke-playback --help` only (the feature probe text); it never launches a playback.",
    "tools/profiling/run-local-gpu-capability.ps1":
        "decode-only `--profile-playback` benchmark with a FIXED argument list: no pass-through, no Play action.",
    "tools/profiling/run-ultra-magnus-profile.ps1":
        "decode-only `--profile-playback` benchmark with a FIXED argument list: no pass-through, no Play action.",
    "tools/profiling/ssh-gpu-probe.ps1":
        "decode-only `--profile-playback` probe with a FIXED argument list: no pass-through, no Play action.",
    "tools/profiling/test-app-play-gate-offscreen.ps1":
        "ENFORCE-2 proof script: launches ONLY the tracked 16-frame fixture through every programmatic Play "
        "entry, deliberately bypassing the tool-side gates, and asserts the APP refuses before Play (exit 14 / 2).",
}
DECODE_ONLY = {rel for rel in PLAYBACK_LAUNCH_ALLOWLIST if rel.endswith(("capability.ps1", "magnus-profile.ps1", "probe.ps1"))}

# The length gate, or the pass-through gate that leaves a launcher unable to carry a play mode at all.
GATE_CALL = re.compile(r"Test-GuiSmokeClipLength\b|Test-GuiSmokePassThroughArguments\b")
GATE_SOURCE = re.compile(r"gui-smoke-length-gate\.ps1")
# Every way a script can make the app PLAY. `--gui-smoke-playback --help` is the feature probe (answered
# by the app without playing) and a comment mentions the words freely.
PLAY_TOKENS = [
    re.compile(r"--gui-smoke-playback(?!\s+--help)"),
    re.compile(r"--profile-playback(?!\s+--help)"),
    re.compile(r"--exercise-play-action"),
    re.compile(r"--exercise-look-assist-(?:toggle|settle)"),
    re.compile(r"MLVAPP_AUTOPLAY_", re.I),
]
LAUNCH_TOKEN = PLAY_TOKENS[0]
# A loop argument in ANY form: quoted, bare on a native command line, or inside a longer string.
LOOP_TOKEN = re.compile(r"(?<![\w-])--loop\b")
# A DIRECT launch of the exe that forwards caller-supplied arguments: whatever the caller passes decides
# what plays, so such a script needs the gate even if it spells no play token itself.
DIRECT_LAUNCH = re.compile(
    r"(?:&\s*\$(?:exe|Executable|ExePath)\b|\.FileName\s*=\s*\$(?:exe|Executable|ExePath)\b|"
    r"Start-Process\b[^\n]*\$(?:exe|Executable|ExePath)\b)", re.I)
PASS_THROUGH = re.compile(r"\$AdditionalArgs\b|@AdditionalArgs\b|\$ExtraArgs\b|@ExtraArgs\b", re.I)
SCANNED_SUFFIXES = {".ps1", ".psm1", ".py", ".bat", ".cmd", ".sh", ".mjs", ".js", ".yml", ".yaml"}
SCAN_ROOTS = ("tools", ".github")


def _tool_files() -> list[Path]:
    files = []
    for root in SCAN_ROOTS:
        base = ROOT / root
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix.lower() not in SCANNED_SUFFIXES or not path.is_file() or "__pycache__" in path.parts:
                continue
            # ONLY python unit-test modules (and this test's support code) are exempt: they NAME these
            # tokens as strings. A test-*.ps1 or test_* script that LAUNCHES the app is scanned like any other.
            if path.suffix.lower() == ".py" and (path.name.lower().startswith("test_") or path.name in ("synthetic_mlv.py", "app_play_scan.py")):
                continue
            files.append(path)
    return files


def _strip_comments(text: str) -> str:
    return "\n".join(
        raw for raw in text.splitlines() if not raw.strip().startswith(("#", "//")))


def _code_lines(path: Path) -> list[str]:
    return _strip_comments(path.read_text(encoding="utf-8", errors="replace")).splitlines()


_QUOTED_CONCAT = re.compile(r"""(['"])([^'"\n]*)\1\s*\+\s*(['"])([^'"\n]*)\3""")
_FORMAT_OP = re.compile(r"""(['"])([^'"\n]*)\1\s+-f\s+((?:['"][^'"\n]*['"]\s*,\s*)*['"][^'"\n]*['"])""", re.IGNORECASE)
_JOIN_OP = re.compile(r"""@\(\s*((?:['"][^'"\n]*['"]\s*,\s*)*['"][^'"\n]*['"])\s*\)\s*-join\s*(['"])([^'"\n]*)\2""", re.IGNORECASE)


def _literal_list(text: str) -> list[str]:
    return [m.group(2) for m in re.finditer(r"""(['"])([^'"\n]*)\1""", text)]


def compose_literals(code: str) -> str:
    """ENFORCE-2 (fable r1 evasion (e)): resolve the ways a script can COMPOSE a play verb out of string
    literals -- 'a' + 'b', "{0}{1}" -f 'a','b', @('a','b') -join '' -- and drop PowerShell backtick escapes,
    so a play token spelled in pieces is still seen by the scan. A verb assembled through VARIABLES is not
    resolvable here (stated limit); the app-side gate (MainWindow::programmaticPlay) refuses that launch
    anyway when it would play under 20 s, which is why the app is the gate and this scan only the first line."""
    code = code.replace("`", "")
    for _ in range(12):
        before = code
        code = _QUOTED_CONCAT.sub(lambda m: "'" + m.group(2) + m.group(4) + "'", code)
        code = _FORMAT_OP.sub(
            lambda m: "'" + re.sub(r"\{(\d+)\}",
                                    lambda g: (_literal_list(m.group(3)) + [""] * 9)[int(g.group(1))],
                                    m.group(2)) + "'", code)
        code = _JOIN_OP.sub(lambda m: "'" + m.group(3).join(_literal_list(m.group(1))) + "'", code)
        if code == before:
            break
    return code


def _launches_play(code: str) -> bool:
    code = code + "\n" + compose_literals(code)
    if any(token.search(code) for token in PLAY_TOKENS):
        return True
    return bool(DIRECT_LAUNCH.search(code) and PASS_THROUGH.search(code))


# The gate must be ACTED ON, not merely present: its result is assigned, and an exit/throw follows within a few
# lines (a script that dot-sources the gate and ignores the verdict is not gated).
GATE_ACTED_ON = re.compile(
    r"\$\w+\s*=\s*(?:Test-GuiSmokeClipLength|Test-GuiSmokePassThroughArguments)\b[^\n]*\n"
    r"(?:[^\n]*\n){0,10}?[^\n]*\b(?:exit|throw)\b")


def _gated(code: str) -> bool:
    return bool(GATE_SOURCE.search(code) and GATE_CALL.search(code) and GATE_ACTED_ON.search(code))


def find_ungated_launchers(files: dict[str, str]) -> list[str]:
    """rel path -> source text. The scan: who can make the app play, without the gate or an allowlist entry."""
    offenders = []
    for rel, text in sorted(files.items()):
        code = _strip_comments(text)
        if not _launches_play(code) or rel in PLAYBACK_LAUNCH_ALLOWLIST or _gated(code):
            continue
        offenders.append(rel)
    return offenders


# The pre-round-2 wrapper, as the scan saw it on 3303e9d7: a `--profile-playback` launch that forwards
# -AdditionalArgs and -ShowWindow to the app and never touches the gate. (Excerpted, not re-typed
# freehand: these are the exact lines at tools/profiling/run-release-playback-profile.ps1:135-152.)
OLD_PROFILE_WRAPPER_EXCERPT = """
    $arguments = @(
        "--profile-playback",
        "--input", $inputPath,
        "--frames", [string]$Frames
    )
    if ($ShowWindow) {
        $arguments += "--show-window"
    }
    if ($AdditionalArgs.Count -gt 0) {
        $arguments += $AdditionalArgs
    }
    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $exe
"""


class PlaybackLauncherScanTests(_RowCase):
    def test_no_script_launches_playback_without_the_gate_or_an_allowlist_entry(self) -> None:
        files = {p.relative_to(ROOT).as_posix(): p.read_text(encoding="utf-8", errors="replace") for p in _tool_files()}
        self.assertEqual(
            find_ungated_launchers(files), [],
            "these tools can make the app PLAY (a play token, or a direct exe launch that forwards caller "
            "arguments) without tools/profiling/gui-smoke-length-gate.ps1 (Test-GuiSmokeClipLength) and are "
            "not on PLAYBACK_LAUNCH_ALLOWLIST. A playback leg needs >= 20 s of footage and must never loop "
            "(owner rule 2026-09-30): route it through run-release-gui-smoke.ps1.")

    def test_the_scan_flags_the_pre_round_2_profile_wrapper(self) -> None:
        # RED-FIRST (sol B3): the r1 scan returned no match for this launcher.
        offenders = find_ungated_launchers({"tools/profiling/run-release-playback-profile.ps1": OLD_PROFILE_WRAPPER_EXCERPT})
        self.assertEqual(offenders, ["tools/profiling/run-release-playback-profile.ps1"])

    def test_the_scan_flags_every_play_token_and_a_forwarding_direct_launch(self) -> None:
        samples = {
            "a.ps1": "& $exe --gui-smoke-playback --input $clip",
            "b.ps1": "& $exe --profile-playback --input $clip --exercise-play-action",
            "c.ps1": "$env:MLVAPP_AUTOPLAY_SECONDS = 30; Start-Process $exe",
            "d.ps1": "& $exe --exercise-look-assist-settle -i $clip",
            "e.ps1": "$p = [Diagnostics.ProcessStartInfo]::new(); $p.FileName = $exe; $a += $AdditionalArgs",
            "f.ps1": "& $exe @AdditionalArgs",
        }
        self.assertEqual(find_ungated_launchers(samples), sorted(samples))

    def test_the_scan_leaves_a_gated_script_a_help_probe_and_a_comment_alone(self) -> None:
        gated = (". ./gui-smoke-length-gate.ps1\n$g = Test-GuiSmokeClipLength -Path $p -WindowSeconds 20\n"
                 "if ($g.verdict -ne 'OK') { exit 41 }\n& $exe --gui-smoke-playback -i $p")
        samples = {
            "gated.ps1": gated,
            "probe.ps1": "& $exe --gui-smoke-playback --help",
            "comment.ps1": "# the app's --gui-smoke-playback and MLVAPP_AUTOPLAY_SECONDS modes\nWrite-Host hi",
        }
        self.assertEqual(find_ungated_launchers(samples), [])

    def test_the_scan_closes_fables_five_evasions(self) -> None:
        # (d) a gate that is dot-sourced and called but whose verdict is ignored is not a gate.
        ignored = {
            "g.ps1": ". ./gui-smoke-length-gate.ps1\nTest-GuiSmokeClipLength -Path $p -WindowSeconds 20\n& $exe --gui-smoke-playback -i $p",
            "h.ps1": ". ./gui-smoke-length-gate.ps1\n$g = Test-GuiSmokeClipLength -Path $p -WindowSeconds 20\nWrite-Host $g\n& $exe --gui-smoke-playback -i $p",
        }
        self.assertEqual(find_ungated_launchers(ignored), sorted(ignored))
        # (c) a bare --loop on a native command line (no quotes) is a loop token.
        self.assertTrue(LOOP_TOKEN.search("& $exe --gui-smoke-playback --input $clip --loop"))
        self.assertTrue(LOOP_TOKEN.search("--loop=1"))
        self.assertFalse(LOOP_TOKEN.search("--no-loop-guard-x"))
        # (a) the scan reaches CI workflows, and (b) a test-*.ps1 / test_*.sh script is scanned (only
        # python unit-test modules are exempt).
        scanned = {p.relative_to(ROOT).as_posix() for p in _tool_files()}
        self.assertTrue(any(name.startswith(".github/") for name in scanned), "the scan must cover .github")
        self.assertTrue(any(Path(name).name.startswith("test-") and name.endswith(".ps1") for name in scanned))
        self.assertNotIn("tools/repo_hygiene/test_playback_clip_length_gate.py", scanned)

    def test_the_scan_sees_a_play_verb_composed_out_of_string_literals(self) -> None:
        # ENFORCE-2 (fable r1 evasion (e), composed verb strings): each of these launches a play mode whose
        # token never appears in one piece in the source.
        samples = {
            "concat.ps1": "& $exe ('--gui-smoke-' + 'playback') -i $clip",
            "concat2.ps1": "$m = \"--exercise-\" + \"play-action\"; & $exe $m -i $clip",
            "format.ps1": "$m = \"{0}-{1}\" -f '--exercise','play-action'; & $exe $m -i $clip",
            "join.ps1": "$m = @('--profile','-playback') -join ''; & $exe $m -i $clip",
            "backtick.ps1": "& $exe --gui-smoke-play`back -i $clip",
            "env.ps1": "$env:MLVAPP_AUTO' + 'PLAY_SECONDS = 30",
        }
        # the last sample is deliberately NOT a valid composition (a lone quote): it must not crash the scan.
        # RED-FIRST: the pre-ENFORCE-2 token search alone (no composition) saw NONE of these.
        for name, code in samples.items():
            if name != "env.ps1":
                self.assertFalse(any(token.search(code) for token in PLAY_TOKENS), name)
        flagged = find_ungated_launchers({k: v for k, v in samples.items() if k != "env.ps1"})
        self.assertEqual(flagged, sorted(k for k in samples if k != "env.ps1"))
        find_ungated_launchers({"env.ps1": samples["env.ps1"]})
        # ... and a composed token inside a gated script is still left alone.
        gated = (". ./gui-smoke-length-gate.ps1\n$g = Test-GuiSmokeClipLength -Path $p -WindowSeconds 20\n"
                 "if ($g.verdict -ne 'OK') { exit 41 }\n& $exe ('--gui-smoke-' + 'playback') -i $p")
        self.assertEqual(find_ungated_launchers({"gated.ps1": gated}), [])

    def test_no_script_other_than_the_gate_policy_ever_spells_loop_as_an_argument(self) -> None:
        offenders = []
        for path in _tool_files():
            if LOOP_TOKEN.search("\n".join(_code_lines(path))):
                offenders.append(path.relative_to(ROOT).as_posix())
        self.assertEqual(offenders, [], "a playback launcher passes --loop; nothing may")

    def test_every_launcher_that_can_play_refuses_an_inherited_autoplay_variable(self) -> None:
        # ENFORCE-2: -ExtraEnvironment was already refused; an MLVAPP_AUTOPLAY_* variable inherited from the
        # PARENT environment reaches the app the same way and must be refused by every playing launcher.
        for name in ("run-release-gui-smoke.ps1", "run-release-playback-profile.ps1", "validate-visible-playback.ps1",
                     "capture-reference-frame.ps1", "start-release-cuda-playback.ps1"):
            with self.subTest(name):
                code = "\n".join(_code_lines(PROFILING / name))
                self.assertRegex(
                    code,
                    r"\$parentEnvironmentGate\s*=\s*Test-GuiSmokeParentEnvironment\b[^\n]*\n(?:[^\n]*\n){0,3}?[^\n]*\bexit 44\b"
                    if name != "capture-reference-frame.ps1" else r"Test-GuiSmokeParentEnvironment\b[\s\S]{0,400}?\bexit 44\b")

    def test_every_allowlist_entry_still_exists_and_names_a_reason(self) -> None:
        for rel, reason in PLAYBACK_LAUNCH_ALLOWLIST.items():
            self.assertTrue((ROOT / rel).is_file(), f"stale allowlist entry {rel}")
            self.assertGreater(len(reason), 20, rel)

    def test_the_decode_only_allowlist_entries_really_cannot_play(self) -> None:
        self.assertEqual(len(DECODE_ONLY), 3)
        for rel in sorted(DECODE_ONLY):
            with self.subTest(rel):
                code = _strip_comments((ROOT / rel).read_text(encoding="utf-8", errors="replace"))
                self.assertFalse(PASS_THROUGH.search(code), f"{rel} forwards caller arguments")
                for token in PLAY_TOKENS[0:1] + PLAY_TOKENS[2:]:
                    self.assertFalse(token.search(code), f"{rel} names a play-capable option ({token.pattern})")
                self.assertFalse(LOOP_TOKEN.search(code), rel)

    def test_the_runner_really_applies_the_gate_before_it_launches(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        self.assertIn("gui-smoke-length-gate.ps1", text)
        self.assertLess(text.index("Test-GuiSmokeClipLength"), text.index('"--gui-smoke-playback",'))
        # and the pass-through gate runs before the gate, so a refusal costs nothing.
        self.assertLess(text.index("Test-GuiSmokePassThroughArguments"), text.index("Test-GuiSmokeClipLength"))

    def test_the_direct_launchers_run_the_gate(self) -> None:
        for name in ("validate-visible-playback.ps1", "capture-reference-frame.ps1", "run-release-playback-profile.ps1"):
            with self.subTest(name):
                code = "\n".join(_code_lines(PROFILING / name))
                self.assertTrue(_gated(code), name)
                self.assertFalse(LOOP_TOKEN.search(code), f"{name} passes --loop")

    def test_the_forwarding_launchers_refuse_every_play_mode_before_they_launch(self) -> None:
        # export / interactive launchers that forward -AdditionalArgs to the exe (sol B3 class).
        for name in ("run-release-cdng-export-profile.ps1", "run-release-cuda-dng-export.ps1",
                     "start-release-cuda-playback.ps1"):
            with self.subTest(name):
                code = "\n".join(_code_lines(PROFILING / name))
                self.assertTrue(_gated(code), name)
                self.assertIn("-Context 'launcher'", code)
                self.assertLess(code.index("Test-GuiSmokePassThroughArguments"), code.index("ProcessStartInfo"))

    @requires_pwsh
    def test_the_launcher_context_refuses_play_modes_and_lets_export_options_through(self) -> None:
        for refused in ("--gui-smoke-playback", "--profile-playback", "--loop", "--exercise-play-action",
                        "--exercise-look-assist-settle", "--exercise-clip-lifecycle-stress", "--launch-only"):
            with self.subTest(refused):
                self.assertEqual(_pass_through([refused], "launcher")["verdict"], "PASS_THROUGH_REFUSED")
        self.assertEqual(_pass_through(["--max-frames", "5", "--skip-errors", "--verbose"], "launcher")["verdict"], "OK")

    def test_the_smoke_runner_closure_carries_the_gate(self) -> None:
        text = (PROFILING / "bachelor" / "AttrCudaArtifacts.psm1").read_text(encoding="utf-8")
        self.assertIn("'tools/profiling/gui-smoke-length-gate.ps1'", text)


# ---- 6. PLAYBACK-CLIP-LENGTH-ENFORCE-2: THE APP IS THE GATE -- static class test over the C++ ------------
#
# The app's every programmatic Play goes through MainWindow::programmaticPlay (window gate + one-Play
# ledger); user-input handlers are never gated. This scan fails on:
#   * ANY use of the Play action other than isChecked()/setChecked(false), outside the three PINNED helper bodies
#     (programmaticPlay's structure, programmaticStop and forceLoopOffForAutomation's exact text) -- a trigger, an
#     alias, a split line, a variable setChecked, invokeMethod, a synthesized key. No comment can exempt a line;
#   * any Loop use other than isChecked() outside the one pinned unchecker, anywhere in platform/qt or src;
#   * any programmaticPlay( call whose site is not in the reviewed set, so a NEW programmatic Play cannot
#     appear without updating this list (and therefore being reviewed);
#   * a programmaticPlay body that triggers Play before it has evaluated the window and admitted it to the
#     ledger;
#   * a reviewed entry point that never forces Loop off.
# The scan is a pure function over {path: text} so the test can MUTATE the real sources in memory and
# require the scan to go red (a scan that passes on a deliberately broken tree is worthless).

# The scanner itself lives in tools/repo_hygiene/app_play_scan.py (ENFORCE-2 round 2: exact pins, a real tokenizer,
# whole-text matching; no `allowlisted:` comment can exempt a line any more).
from tools.repo_hygiene import app_play_scan as _app_play_scan  # noqa: E402
from tools.repo_hygiene.app_play_scan import (  # noqa: E402
    LOOP_OFF_ENTRY_MARKERS,
    PINNED_EVENT_SITES,
    PINNED_HELPER_BODIES,
    PINNED_KEY_SPACE_BINDINGS,
    SPACE_BINDING_STATEMENT_IDENTIFIERS,
    PLAY_SOURCES,
    REVIEWED_PROGRAMMATIC_PLAY_SITES,
    REVIEWED_PROGRAMMATIC_STOP_SITES,
    function_body as _function_body,
    scan_app_play_sources,
    strip_cpp,
)

_BUILD_DIR_NAMES = {"moc", "obj", "rcc", "ui", "release", "debug"}
# r2 adversary pass 2: also every includer of the key table, every notify( dispatch, and every #define of a token of
# the reviewed Space binding statement (a macro in an including file rewrites the binding). r3 A2: every MENTION of
# notify (a grouped `(qApp->notify)(...)` or a member pointer has no `notify(`), as the scan now counts mentions.
_PLAY_RELEVANT = re.compile(
    r"actionPlay|actionLoop|setPlaying|invokeMethod|QKeyEvent|Key_Space|postEvent|sendEvent|"
    r"sendSpontaneousEvent|programmaticPlay|programmaticStop|QTest\s*::\s*key|keyClick|PlayerShortcutBinding|"
    r"\bnotify\b|#\s*define\s+(?:" + "|".join(sorted(SPACE_BINDING_STATEMENT_IDENTIFIERS)) + r")\b")


def _load_play_sources() -> dict[str, str]:
    sources = {path: (ROOT / path).read_text(encoding="utf-8") for path in PLAY_SOURCES}
    # r5: every pinned file is always scanned. A pinned file whose mentions all vanished no longer matches _PLAY_RELEVANT
    # and would otherwise leave the scan, hiding the vanished pin; a deleted pinned file raises here (a red test).
    for pinned in sorted({path for path, _ in PINNED_EVENT_SITES} | set(PINNED_KEY_SPACE_BINDINGS)):
        sources.setdefault(pinned, (ROOT / pinned).read_text(encoding="utf-8"))
    # Every other C++ translation unit under platform/qt and src that can reach the Play / Loop action at all.
    # Generated and build output (a shadow or in-tree build dir, uic's ui_*.h) is not source.
    for base in ("platform/qt", "src"):
        for candidate in sorted((ROOT / base).rglob("*")):
            if candidate.suffix not in (".cpp", ".h", ".hpp", ".c") or not candidate.is_file():
                continue
            relative = candidate.relative_to(ROOT)
            parts = {part.lower() for part in relative.parts[:-1]}
            if any(part.startswith("build") or part in _BUILD_DIR_NAMES for part in parts):
                continue
            if relative.name.startswith("ui_") or relative.name.startswith("moc_") or relative.name.startswith("qrc_"):
                continue
            key = relative.as_posix()
            if key in sources:
                continue
            body = candidate.read_text(encoding="utf-8", errors="replace")
            if _PLAY_RELEVANT.search(body):
                sources[key] = body
    return sources


class AppPlayGateStaticClassTests(_RowCase):
    """5. The static class test: no programmatic Play and no Loop-enable outside the reviewed gate."""

    MAIN_WINDOW = "platform/qt/MainWindow.cpp"
    MAIN = "platform/qt/main.cpp"

    @classmethod
    def setUpClass(cls) -> None:
        cls.sources = _load_play_sources()

    def test_look_progress_cleanup_only_clears_its_own_status(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        for name in ("clearRefusedAutoNext", "maybeResumeAutoPlayNextAfterLookAssist", "clearLookAssistProgress"):
            with self.subTest(method=name):
                body = code.split(f"void MainWindow::{name}(", 1)[1].split("\n}", 1)[0]
                self.assertIn("m_lookAssistProgressMessage.clear( statusBar() );", body)
                self.assertNotIn("clearMessage(", body)
        for name, text in (("scheduleAutoPlayNextClip", "msg"), ("updateLookAssistProgress", "message")):
            body = code.split(f"void MainWindow::{name}(", 1)[1].split("\n}", 1)[0]
            self.assertIn(f"m_lookAssistProgressMessage.show( statusBar(), {text} );", body)
        self.assertIn("m_lookAssistProgressMessage.setPersistentNoticeProvider(", code)
        resume = code.split("void MainWindow::maybeResumeAutoPlayNextAfterLookAssist(", 1)[1].split("\n}", 1)[0]
        self.assertIn("m_lookAssistProgressMessage.showTemporary(", resume)
        self.assertNotIn("statusBar()->showMessage(", resume)

    def test_new_visit_detaches_auto_next_before_grading_even_if_delivery_is_held(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        opened = code.split("void MainWindow::markClipOpenSucceeded( quint64 nextTicket )", 1)[1].split("\n}", 1)[0]
        self.assertEqual(1, code.count("markClipOpenSucceeded();"))  # Fast Open cannot inherit a ticket
        self.assertEqual(1, code.count("markClipOpenSucceeded( nextTicket );"))
        self.assertIn("if( m_nextClipAdmission.rejectOnUnexpectedOpen( nextTicket ) )", opened)
        self.assertLess(opened.index("++m_clipOpenGeneration;"), opened.index("rejectOnUnexpectedOpen( nextTicket )"))
        self.assertLess(opened.index("rejectOnUnexpectedOpen( nextTicket )"), opened.index("clearRefusedAutoNext("))
        clear = code.split("void MainWindow::clearRefusedAutoNext( const QString &reason )", 1)[1].split("\n}", 1)[0]
        self.assertLess(clear.index("m_autoPlayNextWaitingForLookAssist = false;"),
                        clear.index("hideAutoPlayNextFullscreenOverlay();"))
        self.assertLess(clear.index("m_autoPlayNextPendingReceipt = nullptr;"),
                        clear.index("hideAutoPlayNextFullscreenOverlay();"))
        self.assertEqual(1, clear.count("recordAutomatedLookRefusal("))
        schedule = code.split("void MainWindow::scheduleAutoPlayNextClip( void )", 1)[1].split("\n}", 1)[0]
        self.assertNotIn("expectNextOpen", code)
        self.assertLess(schedule.index("openNextVisibleClip( ticket );"),
                        schedule.index("m_autoPlayNextWaitingForLookAssist = true;"))
        manual = code.split("void MainWindow::on_actionNext_Clip_triggered()", 1)[1].split("\n}", 1)[0]
        self.assertIn("openNextVisibleClip( 0 );", manual)
        select = code.split("void MainWindow::openNextVisibleClip( quint64 nextTicket )", 1)[1].split("\n}", 1)[0]
        self.assertIn(".data( ROLE_REALINDEX ).toInt(), nextTicket );", select)
        editor = code.split("int MainWindow::showFileInEditor( int row, quint64 nextTicket )", 1)[1].split("\n}", 1)[0]
        call = editor.index("openMlv( GET_CLIP( row )->getPath(), nextTicket );")
        refusal = editor.index("if( nextTicket && m_nextClipAdmission.reject( nextTicket ) )")
        self.assertLess(call, refusal)
        cleanup = editor.index("clearRefusedAutoNext(")
        self.assertLess(refusal, cleanup)
        self.assertLess(cleanup, editor.index("if( plan.reopenOld ) showFileInEditor( oldActive );"))
        self.assertLess(cleanup, editor.index("retryClipReopenAfterPrepAbort("))

    def test_manual_sampling_survives_a_changed_cut_but_automation_requires_the_sampled_cut(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        start = code.index("const bool preparing = sampledDeadline")
        delivery = " ".join(code[start:code.index("m_failedAutomatedLookGeneration", start)].split())
        self.assertIn("preparing ? !curveMatchesPlaybackCut( result.curve, cutIn0, cutOut0, sampledAnchor )"
                      " : !look_assist_lifecycle::savedCurveFitsClip( result.curve,", delivery)
        self.assertIn("first != sampledFirst || last != sampledLast", code)

    def test_auto_next_fallback_clears_both_curves_and_syncs_before_inline_completion(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        for receipt, count in (("activeReceipt", 2), ("receipt", 1)):
            starts = code.split(f"m_lookAssistSafetyFallbackReceipts.insert( {receipt} );")[1:]
            branches = [s.split("return;", 1)[0] for s in starts
                        if f"{receipt}->setLookAssistGradeLanded( true );" in s[:600]]
            self.assertEqual(len(branches), count)
            for branch in branches:
                with self.subTest(receipt=receipt, site=branch[:100]):
                    notify = branch.index(f"maybeResumeAutoPlayNextAfterLookAssist( {receipt} );")
                    self.assertLess(branch.index("m_activeDynamicLookCurve.keyframes.clear();"), notify)
                    self.assertLess(branch.index(f"{receipt}->setLookAssistKeyframes( QString() );"), notify)
                    self.assertLess(branch.index(f"syncLookAssistDerivedUiToReceipt( {receipt} );"), notify)

    def test_auto_next_retains_saved_keys_before_applying_new_offsets_and_recording_proof(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        launch = code.index("const auto sampledTarget = automatedLookTarget();")
        begin = code.index("m_dynamicLookAssistSampler.start(", launch)
        self.assertIn("receipt->lookAssistKeyframes()", code[launch:begin])
        self.assertIn("m_nextClipAdmission.pending()", code[launch:begin])
        apply = code.index("look_assist_lifecycle::deliveryCurve(", begin)
        store = code.index("ACTIVE_RECEIPT->setLookAssistKeyframes(", apply)
        self.assertIn("m_nextClipAdmission.current( sampledTicket )", code[apply:store])
        self.assertIn("m_activeDynamicLookReceipt == ACTIVE_RECEIPT", code[begin:apply])
        self.assertIn("m_activeDynamicLookCurve.serialize() == ACTIVE_RECEIPT->lookAssistKeyframes()", code[begin:apply])
        self.assertIn("dExp, dTemp, dTint, editedCurve", code[apply:store])
        self.assertNotIn("landedCurve.applyManualOffset(", code[apply:store])
        proof = code.index("m_completedLookSample = { sampledTarget", store)
        self.assertIn("const QString acceptedDeliveredKeys = m_nextClipAdmission.current( sampledTicket )", code[store:proof])
        self.assertIn("sampledAnchor, measuredKeys, acceptedDeliveredKeys", code[proof:proof+200])
        self.assertIn("curve_source=%3", code[proof:proof+1200])

    def test_the_real_sources_are_clean(self) -> None:
        self.assertEqual(scan_app_play_sources(self.sources), [])

    def test_a_kept_scan_result_is_never_reused_for_another_text(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1: strip_cpp and function_spans keep results for the process. The key is the text,
        # so a mutated text under the same path is read again, and a caller cannot change what the next caller gets.
        anchor = 'forceLoopOffForAutomation( "gui-smoke-measured" );'
        mutated = self._mutated(anchor, anchor + "\n    m_playRequiredSourceFrames = 1;")
        self.assertEqual(scan_app_play_sources(self.sources), [])
        self.assertNotEqual(scan_app_play_sources(mutated), [])
        self.assertEqual(scan_app_play_sources(self.sources), [])
        code = "void MainWindow::f( int a )\n{ { } }\n"
        first = _app_play_scan.function_spans(code)
        self.assertEqual([name for _start, _end, name in first], ["MainWindow::f"])
        first.clear()
        self.assertEqual(len(_app_play_scan.function_spans(code)), 1)

    def test_the_tokenizer_slices_keep_every_offset_rule(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1: strip_cpp copies runs, comments and literals in slices. Every (blank, keep) here
        # is what the character-by-character tokenizer returned, its handling of an unfinished literal included.
        for text, blank, keep in (
                ("a//x\ny", "a\ny", "a\ny"),
                ("a//x", "a", "a"),
                ("a/*1\n2\n*/b", "a\n\n b", "a\n\n b"),
                ("a/*open\n", "a\n ", "a\n "),
                ('f("x\\"y");', 'f("    ");', 'f("x\\"y");'),
                ("'\\''+1'0", "'  '+1'0", "'\\''+1'0"),
                ('s="ab\ncd', 's="  "cd', 's="ab\ncd'),
                ('s="a\\\nb"', 's="  "b""', 's="a\\\nb"'),
                ('R"d(x\n)d";', "     \n   ;", 'R"d(x\n)d";'),
        ):
            with self.subTest(text):
                self.assertEqual(strip_cpp(text), (blank, keep))

    def test_a_literal_led_pattern_matches_where_the_word_boundary_one_did(self) -> None:
        # CI-UBUNTU-PLAY-GATE-CLASS-COST-1: _word("x") is `\bx` spelled so that the pattern starts with the literal.
        word = _app_play_scan._word
        text = ("actionPlay xactionPlay _actionPlay ->actionPlay .actionPlay(actionPlay\u00e9actionPlay 1actionPlay "
                "actionPlayactionPlay\nactionPlay")
        self.assertEqual([m.start() for m in re.finditer(word("actionPlay"), text)],
                         [m.start() for m in re.finditer(r"\bactionPlay", text)])
        loop = _app_play_scan._WALL_CLOCK_PLAY_LOOP
        for statement, found in (("while( t.elapsed() < 9 && ui->actionPlay->isChecked() )", True),
                                 ("while( ui->actionPlay->isChecked() && t.elapsed() < 9 )", True),
                                 ("dowhile( t.elapsed() < 9 && ui->actionPlay->isChecked() )", False),
                                 ("while( ui->actionPlay->isChecked() )", False)):
            with self.subTest(statement):
                self.assertEqual(bool(loop.search(statement)), found)

    def test_no_generated_or_build_output_is_scanned(self) -> None:
        for path in self.sources:
            self.assertNotIn("/build", path.lower())
            self.assertFalse(Path(path).name.startswith("ui_"), path)

    def test_the_actions_are_not_persisted_or_declared_checked(self) -> None:
        # Loop starts unchecked and nothing persists it: a test entry never inherits a looping GUI.
        ui = (ROOT / "platform" / "qt" / "MainWindow.ui").read_text(encoding="utf-8")
        loop = ui[ui.index('<action name="actionLoop">'):]
        loop = loop[:loop.index("</action>")]
        self.assertNotRegex(loop, r'<property name="checked">\s*<bool>true</bool>')
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        for line in code.splitlines():
            if "actionLoop" in line and re.search(r"setValue|QSettings|settings\.", line):
                self.fail(f"Loop appears to be persisted: {line.strip()}")

    def test_the_pure_window_logic_lives_in_the_unit_tested_header(self) -> None:
        header = (ROOT / "platform" / "qt" / "PlaybackFrameRange.h").read_text(encoding="utf-8")
        # PLAYBACK-CLIP-LENGTH-HFR-10S-1: the floor is ONE derivation of the native fps; the single 20 s constant is gone.
        self.assertIn("constexpr double kStandardMinPlayWindowSeconds = 20.0;", header)
        self.assertIn("constexpr double kHfrMinPlayWindowSeconds = 10.0;", header)
        self.assertIn("constexpr double kHfrNativeFpsThreshold = 50.0;", header)
        self.assertIn("inline double minPlayWindowSeconds( double nativeFps )", header)
        self.assertNotIn("kMinPlayWindowSeconds", header)
        self.assertNotIn("kMinPlayWindowMs", header)
        for source in (self.sources[self.MAIN_WINDOW], self.sources[self.MAIN]):
            self.assertNotIn("kMinPlayWindow", source)
            # no second hard-coded 20 s floor on a clip / window / stress-switch quantity
            self.assertNotRegex(strip_cpp(source)[0], r"(?:Seconds|seconds)\s*(?:[<>]=?)\s*20(?:\.0)?\b|qMax\(\s*20\.0\s*,")
        for name in ("evaluatePlayableWindow", "ProgrammaticPlayLedger", "noteJumpToFirst", "noteRestart",
                     "engineCutRangeForPlay", "smokePlayRequestSeconds", "stressSwitchReachesFloor",
                     "PLAY_DURATION_TOO_SHORT", "SourceFrameAdvanceCounter", "requiredSourceFrames",
                     "evaluatePlayStop", "playSafetyMs", "PLAY_PACE_TOO_SLOW", "SOURCE_FRAMES_SHORT",
                     "PLAY_SAFETY_TIMEOUT"):
            self.assertIn(name, header)
        self.assertNotIn("playHoldReachedFloor", header)   # the wall-clock hold predicate is retired
        tests = (ROOT / "tests" / "console" / "test_playback_frame_range.cpp").read_text(encoding="utf-8")
        for name in ("PlayableWindow", "ProgrammaticPlayLedger"):
            self.assertIn(f"TEST( {name}, ", tests)
        for name in ("SolB1ARequestedWindowUnderTheFloor", "SolB3WithTheCollapsedRangeRepairDisabled",
                     "TheLifecycleStressSwitchMayOnlyHappenAfterTheTwentySecondFloor",
                     "NoWallClockPredicateRemainsThatCanCallAPlayLongEnough",
                     "SolR2ReproTheOldWallClockRuleStopsAtTwentySecondsAfterTenSecondsOfFootage",
                     "TheSameRunUnderTheNewRuleIsRefusedBeforePlayAtTheEnginesRealPace",
                     "ALoopingEngineNeverReachesTheRequirementByReplayingFootage",
                     "AWrapOrABackwardStepNeverAddsAndNeverCountsFramesTwice"):
            self.assertIn(name, tests)

    # -- mutation tests: the scan must go red on a deliberately broken tree ------------------------------

    def _mutated(self, old: str, new: str, path: str = MAIN_WINDOW, count: int = 1) -> dict[str, str]:
        text = self.sources[path]
        self.assertIn(old, text, "mutation anchor missing: the scan test needs updating with the source")
        mutated = dict(self.sources)
        mutated[path] = text.replace(old, new, count)
        return mutated

    def _mutated_re(self, pattern: str, replacement: str, path: str = MAIN_WINDOW) -> dict[str, str]:
        text = self.sources[path]
        mutated_text, count = re.subn(pattern, replacement, text, count=1)
        self.assertEqual(count, 1, "mutation pattern missing: the scan test needs updating with the source")
        mutated = dict(self.sources)
        mutated[path] = mutated_text
        return mutated

    def _inject_after_measured_loop_off(self, injected: str) -> dict[str, str]:
        anchor = 'forceLoopOffForAutomation( "gui-smoke-measured" );'
        return self._mutated(anchor, anchor + "\n    " + injected)

    def _assert_caught(self, mutated: dict[str, str], needle: str = "") -> None:
        problems = scan_app_play_sources(mutated)
        self.assertTrue(problems, "the scan did not go red on a deliberately broken tree")
        if needle:
            self.assertTrue(any(needle in p for p in problems), problems)

    def test_mutation_a_bare_play_trigger_in_an_automation_path_is_caught(self) -> None:
        self._assert_caught(self._inject_after_measured_loop_off("ui->actionPlay->trigger();"), "Play action")

    def test_mutation_a_loop_enable_is_caught(self) -> None:
        self._assert_caught(self._inject_after_measured_loop_off("ui->actionLoop->setChecked( true );"), "Loop action")

    def test_mutation_a_new_programmatic_play_site_must_be_reviewed(self) -> None:
        self._assert_caught(self._mutated('programmaticPlay( "autoplay", autoplaySeconds )',
                                          'programmaticPlay( "autoplay-two", autoplaySeconds )'), "programmaticPlay sites")

    def test_mutation_a_second_call_at_a_reviewed_site_is_caught(self) -> None:
        self._assert_caught(self._inject_after_measured_loop_off(
            'programmaticPlay( "gui-smoke-measured", playback_frame_range::smokePlayRequestSeconds( 1, 0, 24.0 ) );'),
            "programmaticPlay sites")

    def test_mutation_a_short_requested_window_at_a_site_is_caught(self) -> None:
        # hub ruling: every caller requests a window that itself reaches the floor.
        for site in ("profile-exercise-play-action", "profile-look-assist-settle"):
            with self.subTest(site):
                self._assert_caught(self._mutated_re(
                    r'(programmaticPlay\(\s*"' + site + r'"\s*,\s*)playGateMinPlayWindowSeconds\(\)',
                    r'\g<1>0.0'), "requested window")
        self._assert_caught(self._mutated_re(
            r'(programmaticPlay\(\s*"gui-smoke-measured"\s*,\s*)playback_frame_range::smokePlayRequestSeconds\(',
            r'\g<1>qMax( 100, options.durationMs ) / 1000.0 + ( 0 * playback_frame_range::smokePlayRequestSeconds('),
            "requested window")

    def test_mutation_a_new_programmatic_stop_site_must_be_reviewed(self) -> None:
        self._assert_caught(self._inject_after_measured_loop_off('programmaticStop( "a-new-early-stop" );'),
                            "programmaticStop sites")

    def test_mutation_removing_the_ledger_or_the_window_check_from_the_gate_is_caught(self) -> None:
        for anchor in ("m_programmaticPlayLedger.admit( verdict )", "checkPlayableWindow( site, requestedSeconds )"):
            with self.subTest(anchor):
                body = _function_body(self.sources[self.MAIN_WINDOW], "bool MainWindow::programmaticPlay(")
                self.assertIn(anchor, body)
                mutated = self._mutated(anchor, "true /* mutated */", count=1)
                self._assert_caught(mutated, "programmaticPlay must")

    def test_both_refusals_must_exit_unconditionally(self) -> None:
        for stmt, condition in (
            ("reportPlayRefusal( site, verdict, lookReady );", "lookReady"),
            ('recordAutomatedLookRefusal( site, QStringLiteral("LOOK_ASSIST_TIMEOUT") );', "!lookReady"),
        ):
            anchor = stmt + "\n        "
            with self.subTest(stmt=stmt):
                self._assert_caught(self._mutated(anchor + "return false;",
                                    anchor + f"if( {condition} ) return false;"),
                                    "programmaticPlay must exit")

    def test_failed_readiness_cannot_be_ignored_or_reversed(self) -> None:
        prefix = "const bool alreadyPlaying = ui->actionPlay->isChecked();\n    "
        header = prefix + "if( !lookReady )"
        check = "if( alreadyPlaying && verdict.ok )"
        for old, new in ((header, prefix + "if( !lookReady && false )"),
                         (header, prefix + "if( false ) if( !lookReady )"),
                         (check, "verdict.ok = true; " + check),
                         (check, "auto &alias = verdict.ok; alias = true; " + check)):
            with self.subTest(new=new):
                self._assert_caught(self._mutated(old, new),
                                    "programmaticPlay must preserve the readiness result")

    def test_refusal_cannot_be_cleared_before_admission(self) -> None:
        anchor = "const bool alreadyPlaying = ui->actionPlay->isChecked();"
        for write in ("lookReady = true;", "(lookReady) = true;",
                      "bool &readyAlias = lookReady; readyAlias = true;"):
            with self.subTest(write=write):
                self._assert_caught(self._mutated(anchor, write + " " + anchor),
                                    "programmaticPlay must preserve the readiness result")

    def test_missing_or_unconditional_post_look_window_check_is_caught(self) -> None:
        after = "if( lookReady ) verdict = checkPlayableWindow( site, requestedSeconds );"
        for replacement in ("", "verdict = checkPlayableWindow( site, requestedSeconds );",
                            "if( false ) { " + after + " }", "if( false ) " + after,
                            "return false; " + after):
            with self.subTest(replacement=replacement):
                self._assert_caught(self._mutated(after, replacement), "programmaticPlay must contain")

    def test_mutation_disabling_the_ledger_guard_with_false_and_is_caught(self) -> None:
        # sol hardening: `false &&` used to leave the substring the old scan looked for.
        self._assert_caught(self._mutated("if( !m_programmaticPlayLedger.admit( verdict ) )",
                                          "if( false && !m_programmaticPlayLedger.admit( verdict ) )"),
                            "programmaticPlay must contain")

    def test_mutation_restoring_the_already_playing_early_return_is_caught(self) -> None:
        # fable PLAY-GATE-ALREADY-PLAYING-1: an already-running Play must not skip the caller's window check.
        self._assert_caught(self._mutated("const bool alreadyPlaying = ui->actionPlay->isChecked();",
                                          "if( ui->actionPlay->isChecked() ) return true;\n"
                                          "    const bool alreadyPlaying = false;"),
                            "already-running Play")

    def test_mutation_gating_the_interactive_handler_is_caught(self) -> None:
        self._assert_caught(self._mutated_re(
            r'(void MainWindow::on_actionPlay_triggered\(bool checked\)\s*\{)',
            r'\1 programmaticPlay( "x", 0.0 );'), "user-input handler")

    def test_mutation_dropping_a_loop_off_at_an_entry_is_caught(self) -> None:
        self._assert_caught(self._mutated('forceLoopOffForAutomation( "gui-smoke-entry" );', ""), "missing Loop-off")

    def test_mutation_the_pinned_helper_bodies_cannot_grow_a_second_trigger(self) -> None:
        self._assert_caught(self._mutated(
            "if( ui->actionPlay->isChecked() ) ui->actionPlay->trigger();",
            "if( ui->actionPlay->isChecked() ) ui->actionPlay->trigger();\n    ui->actionPlay->trigger();"),
            "pinned helper body changed")
        self._assert_caught(self._mutated("ui->actionLoop->trigger();", "ui->actionLoop->trigger();\n    ui->actionLoop->trigger();"),
                            "pinned helper body changed")

    # -- sol hardening: the evasions a free-text `allowlisted:` comment and a per-line regex let through ---

    def test_an_allowlisted_comment_no_longer_exempts_anything(self) -> None:
        for injected in ("ui->actionPlay->trigger();   // allowlisted: new warm-up",
                         "ui->actionLoop->trigger();   // allowlisted: nothing to see",
                         "ui->actionPlay->trigger(); /* allowlisted: x */"):
            with self.subTest(injected):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "action")

    def test_every_evasion_sol_and_fable_listed_is_caught(self) -> None:
        evasions = {
            "trigger split across lines": "ui->actionPlay\n        ->trigger();",
            "setChecked of a variable": "const bool warm = true;\n    ui->actionPlay->setChecked( warm );",
            "setChecked( 1 )": "ui->actionPlay->setChecked( 1 );",
            "an alias of the action": "QAction *playAlias = ui->actionPlay;\n    playAlias->trigger();",
            "invokeMethod on the handler": 'QMetaObject::invokeMethod( this, "on_actionPlay_triggered", Q_ARG( bool, true ) );',
            "invokeMethod on the action": 'QMetaObject::invokeMethod( ui->actionPlay, "trigger" );',
            "a // inside a string earlier on the line": 'const QString s = "//"; ui->actionPlay->trigger();',
            "a block comment before the call": "/* quiet */ ui->actionPlay->trigger();",
            "a synthesized Space key": "QKeyEvent press( QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier );",
            "a posted key event": "QCoreApplication::postEvent( this, nullptr );",
            "the Play handler called directly": "on_actionPlay_triggered( true );",
            "the toggled handler called directly": "on_actionPlay_toggled( true );",
            "setPlaying": "setPlaying( true );",
            "a Loop alias": "QAction *loopAlias = ui->actionLoop;",
            "Loop setChecked of a variable": "ui->actionLoop->setChecked( m_wantLoop );",
        }
        for name, injected in evasions.items():
            with self.subTest(name):
                self._assert_caught(self._inject_after_measured_loop_off(injected))

    # -- LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1 guard contract: the event-dispatch pin grew from 1 to 3 entries ------

    _PINNED_POST_FIXTURE = {
        "platform/qt/MyApplication.h": "bool f() { return QApplication::sendEvent( m_mainWindow, event ); }\n",
        "platform/qt/LookAssistAnalysisPump.h": "void land() { if( target ) QCoreApplication::postEvent( target.data(), held ); }\n",
        "platform/qt/MainWindow.cpp": "void g() { m_pump.hold( [this, o]() { QCoreApplication::postEvent( this, o ); } ); }\n",
    }

    @staticmethod
    def _event_dispatch_problems(sources: dict[str, str]) -> list[str]:
        # Fixture text is not a whole tree, so the other scans report it; only the event-dispatch rows are under test.
        return [p for p in scan_app_play_sources(sources) if p.startswith("event dispatch ")]

    def test_the_event_dispatch_pin_is_exactly_the_three_declared_sites(self) -> None:
        # r3 A2: every MENTION is counted, so the two reviewed local callables named notify (no QEvent) are pinned too.
        self.assertEqual(PINNED_EVENT_SITES, {
            ("platform/qt/MyApplication.h", "sendEvent"): 1,
            ("platform/qt/LookAssistAnalysisPump.h", "postEvent"): 1,
            ("platform/qt/MainWindow.cpp", "postEvent"): 1,
            ("platform/qt/FocusPixelMapManager.cpp", "notify"): 3,
            ("platform/qt/SyncDownloadWaiter.h", "notify"): 2,
            # PLAYER-FULLSCREEN-CONTROL-BAR-1 r3: the CPU bar's wheel re-dispatch to the viewport (a delivered clone).
            ("platform/qt/FullscreenControlBar.cpp", "sendEvent"): 1,
        })

    def test_the_two_pinned_postevent_sites_pass(self) -> None:
        self.assertEqual(self._event_dispatch_problems(dict(self._PINNED_POST_FIXTURE)), [])

    # -- PLAYER-STANDARD-SHORTCUT-MAP-1: Space is BOUND as the Play shortcut in the one key table -------------
    # (PlayerShortcutBinding::bindings(); before, MainWindow.ui carried it). A binding is not an event: exactly the
    # reviewed expression, at the reviewed path and count, is exempt from the synthesized-key scan. Nothing else is.

    _SPACE_TABLE = "platform/qt/PlayerShortcutBinding.h"
    _SPACE_BINDING = ("inline void t() { table << ActionBinding{ QStringLiteral( \"actionPlay\" ),\n"
                      "    { { QKeySequence( Qt::Key_Space ), KeyKind::Primary } } }; }\n")

    @staticmethod
    def _key_synth_problems(sources: dict[str, str]) -> list[str]:
        # Fixture text is not a whole tree, so the other scans report it; only the key-synthesis rows are under test.
        return [p for p in scan_app_play_sources(sources)
                if "synthesized key event" in p or "Space shortcut binding" in p or "Space binding statement" in p]

    def test_the_space_binding_pin_is_exactly_the_one_reviewed_site(self) -> None:
        self.assertEqual(PINNED_KEY_SPACE_BINDINGS, {"platform/qt/PlayerShortcutBinding.h": (
            'table << ActionBinding{ QStringLiteral( "actionPlay" ), '
            '{ { QKeySequence( Qt::Key_Space ), KeyKind::Primary } } };', 1)})

    def test_the_reviewed_space_shortcut_binding_passes(self) -> None:
        self.assertEqual(self._key_synth_problems({self._SPACE_TABLE: self._SPACE_BINDING}), [])

    def test_the_real_key_table_holds_exactly_the_reviewed_binding(self) -> None:
        self.assertIn(self._SPACE_TABLE, self.sources)
        blank, _ = strip_cpp(self.sources[self._SPACE_TABLE])
        self.assertEqual(len(re.findall(r"\bKey_Space\b", blank)), 1)
        self.assertEqual(len(re.findall(r"\bQKeySequence\s*\(\s*Qt\s*::\s*Key_Space\s*\)", blank)), 1)
        # r2 adversary A1: and that one expression sits in the reviewed table statement, nowhere else.
        _, keep = strip_cpp(self.sources[self._SPACE_TABLE])
        statement, count = PINNED_KEY_SPACE_BINDINGS[self._SPACE_TABLE]
        self.assertEqual(re.sub(r"\s+", " ", keep).count(statement), count)

    # r5 (sol r4 blocker, fable key3 r4 APPROVE hardening): the exact-count guards must fail a count of ZERO too. A pinned
    # Space statement that is deleted or retargeted, and a pinned event site whose mentions all disappear, scanned clean.

    def _space_statement_span(self) -> tuple[str, int, int]:
        # The span indexes the comment-stripped text (comments are removed, literals kept), so mutate that text.
        statement, _ = PINNED_KEY_SPACE_BINDINGS[self._SPACE_TABLE]
        _, keep = strip_cpp(self.sources[self._SPACE_TABLE])
        match = _app_play_scan._statement_pattern(statement).search(keep)
        self.assertIsNotNone(match, "the pinned Space statement is missing from the real key table")
        return keep, match.start(), match.end()

    def test_r5_the_pinned_space_statement_deleted_fails(self) -> None:
        text, start, end = self._space_statement_span()
        mutated = dict(self.sources)
        mutated[self._SPACE_TABLE] = text[:start] + text[end:]
        problems = scan_app_play_sources(mutated)
        self.assertIn(f"{self._SPACE_TABLE}: 0 Space shortcut binding(s), 1 reviewed "
                      "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)
        self.assertIn(f"{self._SPACE_TABLE}: the reviewed Space binding statement x0, pinned x1 "
                      "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)

    def test_r5_the_pinned_space_statement_retargeted_to_another_key_fails(self) -> None:
        text, start, end = self._space_statement_span()
        retargeted = text[start:end].replace("Qt::Key_Space", "Qt::Key_P")
        self.assertNotEqual(retargeted, text[start:end])
        mutated = dict(self.sources)
        mutated[self._SPACE_TABLE] = text[:start] + retargeted + text[end:]
        problems = scan_app_play_sources(mutated)
        self.assertIn(f"{self._SPACE_TABLE}: 0 Space shortcut binding(s), 1 reviewed "
                      "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)
        self.assertIn(f"{self._SPACE_TABLE}: the reviewed Space binding statement x0, pinned x1 "
                      "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)

    def test_r5_a_pinned_event_site_whose_mentions_all_vanish_fails(self) -> None:
        for (path, name), pinned in PINNED_EVENT_SITES.items():
            with self.subTest(path=path, name=name):
                text = self.sources[path]
                self.assertEqual(len(re.findall(rf"\b{name}\b", strip_cpp(text)[0])), pinned)
                mutated = dict(self.sources)
                mutated[path] = re.sub(rf"\b{name}\b", "renamedAway", text)
                problems = scan_app_play_sources(mutated)
                self.assertTrue(any(p.startswith(f"event dispatch {name} in {path} x0, pinned x{pinned}")
                                    for p in problems), problems)

    def test_r5_the_real_loader_always_scans_every_pinned_file(self) -> None:
        # A pinned file whose mentions all vanish would no longer match _PLAY_RELEVANT and silently leave the scan.
        pinned_paths = {path for path, _ in PINNED_EVENT_SITES} | set(PINNED_KEY_SPACE_BINDINGS)
        self.assertLessEqual(pinned_paths, set(self.sources))
        with mock.patch.dict(globals(), {"_PLAY_RELEVANT": re.compile(r"(?!)")}):   # nothing matches any more
            self.assertLessEqual(pinned_paths, set(_load_play_sources()))

    def test_a_second_space_binding_in_the_key_table_fails(self) -> None:
        text = self._SPACE_BINDING + "inline QKeySequence u() { return QKeySequence( Qt::Key_Space ); }\n"
        problems = self._key_synth_problems({self._SPACE_TABLE: text})
        self.assertEqual(sum("synthesized key event" in p for p in problems), 2, problems)
        self.assertIn(f"{self._SPACE_TABLE}: 2 Space shortcut binding(s), 1 reviewed "
                      "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)

    def test_a_space_binding_in_any_other_file_fails(self) -> None:
        for path in ("platform/qt/MainWindow.cpp", "platform/qt/OtherWidget.h", "src/batch/Thing.cpp"):
            with self.subTest(path):
                problems = self._key_synth_problems({path: self._SPACE_BINDING})
                self.assertIn(f"{path}:2: synthesized key event (the Play shortcut is Space)", problems)

    def test_every_other_space_key_in_the_key_table_still_fails(self) -> None:
        others = {
            "a synthesized Space key event": "QKeyEvent press( QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier );",
            "a heap Space key event": "auto *e = new QKeyEvent( QEvent::KeyPress, Qt::Key_Space, {} );",
            "a bare Space key code": "const int k = Qt::Key_Space;",
            "a modified Space binding": "const QKeySequence s( QKeySequence( Qt::SHIFT | Qt::Key_Space ) );",
            "a QTest key click": "QTest::keyClick( w, Qt::Key_Space );",
        }
        for name, injected in others.items():
            with self.subTest(name):
                text = self._SPACE_BINDING + "inline void v() { " + injected + " }\n"
                problems = self._key_synth_problems({self._SPACE_TABLE: text})
                self.assertTrue(any(p.startswith(f"{self._SPACE_TABLE}:3: synthesized key event") for p in problems),
                                problems)

    # r2 adversary A1 (f85cb8e9): the exemption keyed on the bare expression anywhere in the file, so the reviewed
    # QKeySequence could be moved into a lambda that also builds a brace-initialised QKeyEvent (which _KEY_SYNTH did
    # not see), or wrapped into a modified-Space sequence, and the whole tree still scanned clean.
    _A1_MUTANTS = {
        "a lambda that brace-builds a QKeyEvent from the reviewed sequence":
            "([]() { const auto s = QKeySequence( Qt::Key_Space ); "
            "QKeyEvent press{ QEvent::KeyPress, s[0].key(), Qt::NoModifier }; return s; }())",
        "a modified Space sequence wrapped around the reviewed expression":
            "QKeySequence( Qt::SHIFT | QKeySequence( Qt::Key_Space )[0].toCombined() )",
    }

    def test_r2_a1_the_reviewed_expression_moved_out_of_its_table_statement_fails(self) -> None:
        for name, replacement in self._A1_MUTANTS.items():
            with self.subTest(name):
                mutated = self._mutated("QKeySequence( Qt::Key_Space )", replacement, path=self._SPACE_TABLE)
                problems = self._key_synth_problems(mutated)
                self.assertTrue(any(p.startswith(f"{self._SPACE_TABLE}:") and "synthesized key event" in p
                                    for p in problems), problems)
                self.assertIn(f"{self._SPACE_TABLE}: the reviewed Space binding statement x0, pinned x1 "
                              "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)", problems)

    def test_r2_a1_a_brace_or_template_built_qkeyevent_is_a_synthesized_key(self) -> None:
        # No Key_Space token at all: the construction itself is the finding, in every file.
        for injected in ("QKeyEvent press{ QEvent::KeyPress, k, Qt::NoModifier };",
                         "QKeyEvent press { QEvent::KeyPress, k, Qt::NoModifier };",
                         "auto e = QKeyEvent{ QEvent::KeyPress, k, Qt::NoModifier };",
                         "auto e = std::make_unique<QKeyEvent>( QEvent::KeyPress, k, Qt::NoModifier );",
                         "auto e = std::make_shared< QKeyEvent >( QEvent::KeyPress, k, Qt::NoModifier );"):
            for path in (self._SPACE_TABLE, "platform/qt/MainWindow.cpp"):
                with self.subTest(injected=injected, path=path):
                    problems = self._key_synth_problems({path: "inline void z( int k ) {\n    " + injected + "\n}\n"})
                    self.assertIn(f"{path}:2: synthesized key event (the Play shortcut is Space)", problems)

    # r2 adversary pass 2 (629995bd). A1: a macro rewrote the unchanged statement into Shift+Space. A2: an array
    # declarator, a type alias and explicit template arguments built a QKeyEvent unseen; qApp->notify dispatched it.

    def test_r2_p2_a1_a_macro_over_a_token_of_the_reviewed_statement_fails(self) -> None:
        statement_line = "    table << ActionBinding{ QStringLiteral( \"actionPlay\" ),"
        mutated = self._mutated(statement_line, "#define QKeySequence(key) QKeySequence(int(key) | int(Qt::SHIFT))\n"
                                + statement_line, path=self._SPACE_TABLE)
        mutated[self._SPACE_TABLE] = mutated[self._SPACE_TABLE].replace(
            "KeyKind::Primary } } };", "KeyKind::Primary } } };\n#undef QKeySequence", 1)
        problems = scan_app_play_sources(mutated)
        self.assertTrue(any(p.startswith(f"{self._SPACE_TABLE}:") and "#define of QKeySequence" in p for p in problems),
                        problems)
        for name in ("Key_Space", "KeyKind", "Primary", "ActionBinding", "QStringLiteral", "table", "Qt"):
            for path in (self._SPACE_TABLE, "platform/qt/MainWindow.cpp"):
                with self.subTest(name=name, path=path):
                    problems = scan_app_play_sources({path: f"#define {name} x\n"})
                    self.assertIn(f"{path}:1: #define of {name}, a token of the reviewed Space binding statement", problems)

    def test_r2_p2_a1_every_includer_of_the_key_table_and_every_such_macro_is_loaded(self) -> None:
        self.assertRegex('#include "PlayerShortcutBinding.h"\n', _PLAY_RELEVANT)
        self.assertRegex("#define QKeySequence(k) k\n", _PLAY_RELEVANT)
        self.assertRegex("#  define Key_Space 0\n", _PLAY_RELEVANT)
        self.assertRegex("qApp->notify( this, &press );\n", _PLAY_RELEVANT)

    def test_r2_p2_a2_every_other_spelling_of_a_qkeyevent_is_a_synthesized_key(self) -> None:
        for injected in ("QKeyEvent press[1]{{ QEvent::KeyPress, 32, Qt::NoModifier }};",
                         "using Event = QKeyEvent;\n    Event press{ QEvent::KeyPress, 32, Qt::NoModifier };",
                         "using EventPtr = QKeyEvent*;",
                         "typedef QKeyEvent Event;",
                         "typedef QKeyEvent *EventPtr;",
                         "auto e = std::make_unique<QKeyEvent, QEvent::Type, int, Qt::KeyboardModifiers>( "
                         "QEvent::KeyPress, 32, Qt::NoModifier );",
                         "auto e = std::unique_ptr<QKeyEvent>();"):   # fail-closed: a key-event owner is reviewed here
            with self.subTest(injected):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "synthesized key event")

    def test_r2_p2_a2_notify_with_an_event_is_a_dispatch_that_must_be_pinned(self) -> None:
        self._assert_caught(self._inject_after_measured_loop_off("qApp->notify( this, nullptr );"),
                            "event dispatch notify in platform/qt/MainWindow.cpp x1")
        # r3 A2 (HUB RULING HUB-TICK 20261118T1142Z): a local callable named notify is counted too (fail-closed); it
        # passes only at a pinned, reviewed file and count, never by a looser rule.
        self.assertEqual(self._event_dispatch_problems({"platform/qt/X.cpp": "auto f = [notify](bool) { notify(); };\n"}),
                         ["event dispatch notify in platform/qt/X.cpp x2: not a pinned site (the Play shortcut can be synthesized)"])

    def test_r2_p2_a2_reading_a_delivered_key_event_is_not_a_synthesized_key(self) -> None:
        for text in ("#include <QKeyEvent>\n", "void keyPressEvent( QKeyEvent *event ) override;\n",
                     "void f( const QKeyEvent &event );\n", "void g( QKeyEvent* event );\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])

    def test_r2_a1_a_cast_of_a_delivered_key_event_is_not_a_synthesized_key(self) -> None:
        # FocusGuard reads the ShortcutOverride the user's key produced; reading an event is not making one.
        # r6 (adversary pass on c1f09601 A1): a name a read binds is only READ (a bare `return keyEvent;` hands the pointer
        # to a deduced type, so it is flagged now); the fixture reads it through a reviewed member, as FocusGuard does.
        text = "bool f( QEvent *event ) { QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event ); return keyEvent->key(); }\n"
        # r5: the key table must hold its one reviewed binding (a count of zero fails), so the fixture carries it.
        self.assertEqual(self._key_synth_problems({self._SPACE_TABLE: self._SPACE_BINDING + text}), [])

    # r3 (adversary pass 3 on f64af6f5, HUB RULING HUB-TICK 20261118T1142Z: close each class with one cheap fail-closed
    # rule, never chase spellings). A1: a digraph `%:define` or a spliced `#de\<nl>fine` re-spelled a macro over the
    # unchanged table statement. The class is "the preprocessor in the key table": in the ONE pinned key-table file any
    # directive but the include guard, an #include and the reviewed `#ifdef Q_OS_WIN` / `#endif` fails, and so does any
    # digraph %:, any trigraph, or any line ending in a backslash, anywhere in the file (comments and literals included).
    _TABLE_STATEMENT_LINE = '    table << ActionBinding{ QStringLiteral( "actionPlay" ),'
    _R3_A1_DIRECTIVES = {
        "a digraph #define around the statement":
            ("%:define QKeySequence(key) QKeySequence(int(key) | int(Qt::SHIFT))", "%:undef QKeySequence"),
        "a backslash-newline spliced #define":
            ("#de\\\nfine QKeySequence(key) QKeySequence(int(key) | int(Qt::SHIFT))", "#undef QKeySequence"),
        "a trigraph #define": ("??=define QKeySequence(key) QKeySequence(int(key) | int(Qt::SHIFT))", ""),
        "an #undef": ("#undef QKeySequence", ""),
        "an #if around the statement": ("#if 1", "#endif"),
        "another #ifdef": ("#ifdef Q_OS_MAC", "#endif"),
        "a #pragma push_macro": ('#pragma push_macro("QKeySequence")', ""),
        "a #line": ("#line 1", ""),
        "a #define of a token outside the statement": ("#  define OTHER_MACRO 1", ""),
        "an #include_next": ("#include_next <QKeySequence>", ""),
        "a comment that splices the next line into itself": ("// a note \\", ""),
        # r3 adversary pass on fce56625 A1: a form feed or vertical tab is whitespace before `#` to the compiler.
        "a form feed before a #define":
            ("\f#define QKeySequence(key) QKeySequence(int(key) | int(Qt::SHIFT))", "\f#undef QKeySequence"),
        "a vertical tab before an #undef": ("\v#undef QKeySequence", ""),
        "a control character anywhere in the file": ("// a note \x0c with a form feed", ""),
        # r3 adversary pass on c1216855 A1: a quoted include of an unscanned fragment carried the macro in. Only a Qt
        # class header or a standard library header may be included by the key table.
        "a quoted include of a fragment around the statement":
            ('#include "player-shortcut-key-compat.inc"', '#include "player-shortcut-key-compat-end.inc"'),
        "a quoted include of a project header": ('#include "LocalHelper.h"', ""),
        "an angle include of a fragment": ("#include <compat.inc>", ""),
        "an angle include of a path": ("#include <../platform/qt/compat.h>", ""),
        # r5 adversary pass (f422d164 A1): an extensionless angle include of a project fragment, and a Qt-looking name,
        # carried a macro over the statement unscanned. The key table includes ONLY the reviewed headers, by name.
        "an extensionless angle include of a fragment around the statement":
            ("#include <shortcut_compat>", "#include <shortcut_restore>"),
        "a Qt-looking angle include of a fragment": ("#include <QShortcutCompat>", "#include <QShortcutRestore>"),
        "a module-qualified angle include that is not reviewed": ("#include <QtGui/QShortcutCompat>", ""),
        "a standard-library-looking include that is not reviewed": ("#include <type_traits>", ""),
    }

    def _key_table_with(self, before: str, after: str) -> dict[str, str]:
        mutated = self._mutated(self._TABLE_STATEMENT_LINE, before + "\n" + self._TABLE_STATEMENT_LINE, path=self._SPACE_TABLE)
        if after:
            mutated[self._SPACE_TABLE] = mutated[self._SPACE_TABLE].replace(
                "KeyKind::Primary } } };", "KeyKind::Primary } } };\n" + after, 1)
        return mutated

    def test_r3_a1_any_other_preprocessor_use_in_the_key_table_fails(self) -> None:
        for name, (before, after) in self._R3_A1_DIRECTIVES.items():
            with self.subTest(name):
                problems = scan_app_play_sources(self._key_table_with(before, after))
                self.assertTrue(any(p.startswith(f"{self._SPACE_TABLE}:") and "preprocessor" in p for p in problems),
                                problems)

    def test_r3_a1_the_key_table_directive_pin_is_exactly_the_reviewed_set(self) -> None:
        self.assertEqual(_app_play_scan.KEY_TABLE_SOURCE, self._SPACE_TABLE)
        self.assertEqual(_app_play_scan.KEY_TABLE_REVIEWED_DIRECTIVES, {
            "#ifndef PLAYERSHORTCUTBINDING_H": 1, "#define PLAYERSHORTCUTBINDING_H": 1, "#ifdef Q_OS_WIN": 1, "#endif": 2})

    def test_r3_a1_a_vanished_or_duplicated_reviewed_directive_fails(self) -> None:
        for name, mutated in {
                "the Windows #ifdef removed": self._mutated("#ifdef Q_OS_WIN\n", "", path=self._SPACE_TABLE),
                "a second Windows #ifdef": self._key_table_with("#ifdef Q_OS_WIN", "#endif")}.items():
            with self.subTest(name):
                problems = scan_app_play_sources(mutated)
                self.assertTrue(any(p.startswith(f"{self._SPACE_TABLE}:") and "preprocessor" in p for p in problems),
                                problems)

    def test_r3_a1_other_scanned_files_keep_the_identifier_define_rule_only(self) -> None:
        # The fail-closed directive rule is for the one key-table file; elsewhere only a #define of a statement token fails.
        for text in ("#undef QKeySequence\n", "#if 1\n#endif\n", "#define OTHER_MACRO 1\n", "// a note \\\n"):
            with self.subTest(text):
                problems = scan_app_play_sources({"platform/qt/OtherWidget.h": text})
                self.assertFalse([p for p in problems if "preprocessor" in p or "#define of" in p], problems)

    def test_r3_p2_a1_a_form_feed_or_vertical_tab_before_a_define_is_still_a_define(self) -> None:
        # The sibling: the identifier #define check every other scanned file keeps.
        for lead in ("\f", "\v", " \f\t"):
            with self.subTest(repr(lead)):
                problems = scan_app_play_sources({"platform/qt/MainWindow.cpp": lead + "#define QKeySequence(k) k\n"})
                self.assertIn("platform/qt/MainWindow.cpp:1: #define of QKeySequence, a token of the reviewed Space "
                              "binding statement", problems)

    def test_r3_p3_a1_the_key_table_may_include_only_its_reviewed_headers(self) -> None:
        # r5 (adversary pass on f422d164 A1): the shape rule (any Qt-looking or lowercase name) is replaced by the exact
        # reviewed set, so no extensionless project fragment can be spelled as a library header.
        for include in ("#include <QKeySequence>", "#include <algorithm>", "#include <QAction>"):
            with self.subTest(include):
                problems = scan_app_play_sources(self._key_table_with(include, ""))
                self.assertFalse([p for p in problems if "preprocessor" in p], problems)

    def test_r5_a1_the_reviewed_include_set_is_exactly_what_the_real_key_table_includes(self) -> None:
        blank, _ = strip_cpp(self.sources[self._SPACE_TABLE])
        real = set(re.findall(r"^[ \t]*#[ \t]*include[ \t]*<[ \t]*(\w+)[ \t]*>", blank, re.MULTILINE))
        self.assertEqual(real, set(_app_play_scan.KEY_TABLE_REVIEWED_INCLUDES))
        self.assertEqual(len(re.findall(r"^[ \t]*#[ \t]*include\b", blank, re.MULTILINE)), len(real))   # none quoted/pathed

    def test_r5_a2_a_key_event_pointer_or_reference_as_a_template_argument_is_a_synthesized_key(self) -> None:
        # adversary pass on f422d164 A2: `QKeyEvent*` in any template argument list but a cast's built a key event.
        for injected in ("std::remove_pointer_t<QKeyEvent*> press{ QEvent::KeyPress, 32, Qt::NoModifier };",
                         "std::remove_reference_t<QKeyEvent&> press{ QEvent::KeyPress, 32, Qt::NoModifier };",
                         "std::decay_t<QKeyEvent&> press{ QEvent::KeyPress, 32, Qt::NoModifier };",
                         "std::remove_pointer_t< const QKeyEvent * > press{ QEvent::KeyPress, 32, Qt::NoModifier };",
                         "std::remove_pointer<std::add_pointer_t<QKeyEvent*>>::type press{ QEvent::KeyPress, 32, {} };",
                         "std::tuple<int, QKeyEvent*>* t = nullptr;"):
            with self.subTest(injected):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "synthesized key event")

    def test_r5_p2_a1_a2_a_type_computed_from_a_key_event_pointer_is_a_synthesized_key(self) -> None:
        # adversary pass on d3ad0b0f A1: a decltype over a cast named the object type; A2: a 600-character lookback cap
        # returned "no template" (exempt) on long whitespace. Also parentheses inside the template argument list.
        press = " press{ QEvent::KeyPress, 32, Qt::NoModifier };"
        for name, injected in {
                "decltype over a static_cast": "std::remove_pointer_t<decltype(static_cast<QKeyEvent*>(nullptr))>" + press,
                "__typeof__ over a cast": "std::remove_pointer_t<__typeof__(static_cast<QKeyEvent*>(nullptr))>" + press,
                "declval": "std::remove_pointer_t<decltype(std::declval<QKeyEvent*>())>" + press,
                "600 spaces": "std::remove_pointer_t<" + " " * 600 + "QKeyEvent*>" + press,
                "5000 spaces": "std::remove_pointer_t<" + " " * 5000 + "QKeyEvent*>" + press,
                "5000 newlines": "std::remove_pointer_t<" + "\n" * 5000 + "QKeyEvent*>" + press,
                "a parenthesised expression before it":
                    "std::remove_pointer_t<std::enable_if_t<(sizeof(int)>1), QKeyEvent*>>" + press}.items():
            with self.subTest(name):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "synthesized key event")

    def test_r5_a2_casts_and_parameter_lists_with_a_delivered_key_event_stay_clean(self) -> None:
        for text in ("QKeyEvent *k = static_cast<QKeyEvent*>( e );\n", "auto *k = dynamic_cast< QKeyEvent const * >( e );\n",
                     "auto *k = reinterpret_cast<QKeyEvent *>( e );\n", "auto *k = const_cast<QKeyEvent*>( p );\n",
                     "auto *k = qobject_cast<QKeyEvent*>( e );\n",
                     "void f( QObject *o, QKeyEvent *e, std::vector<int> v, QKeyEvent const &c );\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])

    def test_r5_a3_a_volatile_qualified_pointer_or_reference_is_not_a_synthesized_key(self) -> None:
        for text in ("void inspect(QKeyEvent volatile *event);\n", "void inspect(QKeyEvent const volatile &event);\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])

    def test_r3_p3_a3_a_const_qualified_pointer_or_reference_is_not_a_synthesized_key(self) -> None:
        for text in ("auto inspect = [](QKeyEvent const *e) { return e->key(); };\n",
                     "auto inspect = [](QKeyEvent const &e) { return e.key(); };\n",
                     "void f( QKeyEvent const* event );\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])
        # A const-qualified OBJECT is still a construction.
        problems = self._key_synth_problems({"platform/qt/StatusDialog.h":
                                             "void g() { QKeyEvent const press( QEvent::KeyPress, 32, {} ); }\n"})
        self.assertTrue(any("synthesized key event" in p for p in problems), problems)

    # r6 (adversary pass on 4adb9c0d A1 A2, HUB RULING HUB-TICK 20261118T1142Z): the exemption was decided by a backward
    # text walk that guessed the template context, and each stop character it knew (a C-style cast's `(`, a `{` inside a
    # balanced group) let one more spelling through. The rule is inverted: a QKeyEvent pointer / reference is exempt ONLY
    # as a function or lambda parameter declarator, or in a named-cast statement, in a plain block context; anything
    # else is flagged.
    _R6_PRESS = " press{ QEvent::KeyPress, 32, Qt::NoModifier };"
    _R6_TYPE_COMPUTATIONS = {
        "A1 decltype over a C-style cast": "std::remove_pointer_t<decltype((QKeyEvent*)nullptr)>" + _R6_PRESS,
        "A1 __typeof__ over a C-style cast": "std::remove_pointer_t<__typeof__((QKeyEvent*)nullptr)>" + _R6_PRESS,
        "A2 a brace inside a balanced parenthesised argument":
            "std::remove_pointer_t<std::enable_if_t<(sizeof(int{}) > 0), QKeyEvent*>>" + _R6_PRESS,
        "a functional-cast brace before the argument":
            "std::remove_pointer_t<std::conditional_t<decltype(0){} == 0, QKeyEvent*, int>>" + _R6_PRESS,
        "a lambda parameter inside a decltype":
            "std::remove_pointer_t<decltype([](QKeyEvent* e) { return e; }(nullptr))>" + _R6_PRESS,
        "a lambda parameter in a lambda body inside a decltype":
            "std::remove_pointer_t<decltype([]{ auto f = [](QKeyEvent* e) { return e; }; return f(nullptr); }())>"
            + _R6_PRESS,
        "a function type argument": "std::remove_pointer_t<std::function<void(QKeyEvent*)>*>" + _R6_PRESS,
        "a parameter list in a template argument with a comma":
            "std::tuple_element_t<1, std::tuple<int, QKeyEvent*, int>> p = nullptr;",
        "a C-style cast statement": "auto *k = (QKeyEvent*)nullptr;",
        "a member pointer": "struct Holder { QKeyEvent *held; };",
        "a local pointer with no cast": "QKeyEvent *k = nullptr;",
        "a default argument": "void f( QKeyEvent *e = nullptr );",
        "a cast inside a call argument": "g( static_cast<QKeyEvent*>( nullptr ) );",
    }

    def test_r6_a1_a2_a_key_event_pointer_outside_a_declarator_or_cast_statement_is_a_synthesized_key(self) -> None:
        for name, injected in self._R6_TYPE_COMPUTATIONS.items():
            with self.subTest(name):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "synthesized key event")

    # r6 adversary pass on c1f09601 A1: an exempt read binds a name, and a LATER statement computes the object type from it
    # (no QKeyEvent spelled there). The class is "a delivered key event used to build one": no scanned source may use a
    # type-of operator, and a name an exempt read binds is used only as a reviewed member read or a whole call argument.
    _R6_P2_BUILT_FROM_A_READ = {
        "A1 decltype of a cast-bound pointer": "auto *keyType = static_cast<QKeyEvent*>(nullptr); "
                                               "std::remove_pointer_t<decltype(keyType)>" + _R6_PRESS,
        "A1 __typeof__ of a cast-bound pointer": "auto *keyType = static_cast<QKeyEvent*>(nullptr); "
                                                 "std::remove_pointer_t<__typeof__(keyType)>" + _R6_PRESS,
        "A1 a lambda that returns its key-event parameter": "auto f = [](QKeyEvent* e) { return e; }; "
                                                            "std::remove_pointer_t<decltype(f(nullptr))>" + _R6_PRESS,
        "a copy through a dereference": "QKeyEvent *k = static_cast<QKeyEvent*>( nullptr ); auto copy = *k;",
        "a copy through a subscript": "QKeyEvent *k = static_cast<QKeyEvent*>( nullptr ); auto copy = k[0];",
        "a clone": "QKeyEvent *k = static_cast<QKeyEvent*>( nullptr ); auto *c = k->clone();",
        "an alias pointer": "QKeyEvent *k = static_cast<QKeyEvent*>( nullptr ); auto *alias = k;",
        "a parameter that escapes": "auto f = [](QKeyEvent *e) { auto copy = *e; };",
    }

    def test_r6_p2_a1_a_key_event_built_from_a_delivered_read_is_a_synthesized_key(self) -> None:
        for name, injected in self._R6_P2_BUILT_FROM_A_READ.items():
            with self.subTest(name):
                self._assert_caught(self._inject_after_measured_loop_off(injected), "key event")

    # r6 adversary pass on a91a899d A1: grouping parentheses `(keyEvent)` were read as a whole call argument; A2: a whole
    # argument handed the event to a generic lambda that cloned or copied it. Handing a delivered event on is allowed
    # ONLY as the single argument of a qualified base key handler (`QDialog::keyPressEvent( event )`).
    _FOCUS_GUARD_CAST = "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event );"
    _R6_P3_HANDED_ON = (
        "auto *copy = (keyEvent)->clone();",
        "auto copy = *(keyEvent);",
        "auto *alias = (keyEvent); auto copy = *alias;",
        "auto *copy = [](auto *source) { return source->clone(); }(keyEvent);",
        "auto copy = [](auto *source) { return *source; }(keyEvent);",
        "auto *copy = make( keyEvent );",
        "auto *copy = keyPressEvent( keyEvent );",
        "QDialog::keyPressEvent( keyEvent, 1 );",
    )

    def test_r6_p3_a1_a2_a_delivered_key_event_is_handed_on_only_to_a_base_key_handler(self) -> None:
        for injected in self._R6_P3_HANDED_ON:
            with self.subTest(injected):
                self._assert_caught(self._mutated(self._FOCUS_GUARD_CAST, self._FOCUS_GUARD_CAST + "\n        " + injected,
                                                  path=self._SPACE_TABLE), "synthesized key event")
        # The real hand-on stays exempt (StatusDialog.cpp passes its event to QDialog::keyPressEvent).
        text = "void D::keyPressEvent( QKeyEvent *event )\n{\n    QDialog::keyPressEvent( event );\n}\n"
        self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.cpp": text}), [])

    def test_r6_p2_a1_no_scanned_source_computes_a_type_from_an_expression(self) -> None:
        for text in ("int f() { int a = 0; decltype(a) b = a; return b; }\n", "__typeof__(1) x = 1;\n", "typeof(1) y = 1;\n"):
            with self.subTest(text):
                problems = scan_app_play_sources({"platform/qt/OtherWidget.h": text})
                self.assertTrue(any("type-of operator" in p for p in problems), problems)

    def test_r6_a1_a2_the_real_key_event_reads_stay_exempt(self) -> None:
        # The three real sites: a handler declaration, its definition, and FocusGuard's cast of the delivered event.
        for text in ("class D : public QDialog\n{\n    Q_OBJECT\nprotected:\n    void keyPressEvent( QKeyEvent *event ) override;\n};\n",
                     "void D::keyPressEvent( QKeyEvent *event )\n{\n    event->ignore();\n}\n",
                     "namespace N\n{\nclass G : public QObject\n{\npublic:\n    bool eventFilter( QObject *watched, QEvent *event ) "
                     "override\n    {\n        if( event->type() != QEvent::ShortcutOverride ) return false;\n"
                     "        QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event );\n        return keyEvent->key();\n    }\n};\n}\n",
                     "void f()\n{\n    auto h = []( QKeyEvent *e ) { return e->key(); };\n}\n",
                     "int g( QEvent *e ) { return static_cast<QKeyEvent*>( e )->key(); }\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])

    # r7 (sol r6 blocker, HUB RULING 2026-11-18 ROUND_TAIL): a C++14 digit separator (`1'000`) inside a number is part of the
    # number. The lexer read it as a character-literal opener, blanked the rest of the line (and its newline) and hid every
    # construction after it, in the pinned key-table file and in every file the other consumers scan.
    _R7_PRESS = " QKeyEvent press{ QEvent::KeyPress, 32, Qt::NoModifier };"
    _R7_SEPARATED_PRESS = {
        "decimal": "int delay = 1'000;" + _R7_PRESS,
        "alias": "int delay = 1'000; using Event=QKeyEvent; Event press{ QEvent::KeyPress, 32, Qt::NoModifier };",
        "hex": "int delay = 0x1'000;" + _R7_PRESS,
        "binary": "int delay = 0b1'0;" + _R7_PRESS,
        "suffixed": "unsigned delay = 1'000u;" + _R7_PRESS,
        "floating": "float delay = 1'000.5f;" + _R7_PRESS,
        "exponent": "double delay = 1'0e+1'0;" + _R7_PRESS,
        "leading dot": "double delay = .5'5;" + _R7_PRESS,
        "two separators": "long delay = 1'000'000;" + _R7_PRESS,
    }

    def test_r7_a_digit_separator_never_hides_a_key_event_construction_in_the_key_table(self) -> None:
        for name, injected in self._R7_SEPARATED_PRESS.items():
            with self.subTest(name):
                self._assert_caught(self._mutated(self._FOCUS_GUARD_CAST, self._FOCUS_GUARD_CAST + "\n        " + injected,
                                                  path=self._SPACE_TABLE), "synthesized key event")

    def test_r7_a_digit_separator_never_hides_a_protected_token_from_any_consumer(self) -> None:
        # One control per consumer the sol r6 class sweep named. Each runs twice: with a plain number (the twin must be
        # caught, so the control is valid) and with a digit separator (must be caught too).
        cast = self._FOCUS_GUARD_CAST
        controls = {
            "reference check": (lambda n: self._mutated(cast, cast + "\n        int delay = " + n + "; auto copy = *keyEvent;",
                                                        path=self._SPACE_TABLE), "key event"),
            "type-of": (lambda n: self._mutated(cast, cast + "\n        int delay = " + n + "; decltype(delay) twin = delay;",
                                                path=self._SPACE_TABLE), "type-of operator"),
            "dispatch": (lambda n: self._inject_after_measured_loop_off("int delay = " + n + "; (qApp->notify)( this, nullptr );"),
                         "event dispatch notify in platform/qt/MainWindow.cpp x1"),
            "following-line macro": (lambda n: {"platform/qt/OtherWidget.h": "int delay = " + n + ";\n#define Primary Secondary\n"},
                                     "#define of Primary"),
            "synthesis": (lambda n: self._mutated(cast, cast + "\n        int delay = " + n + ";" + self._R7_PRESS,
                                                  path=self._SPACE_TABLE), "synthesized key event"),
        }
        for name, (build, needle) in controls.items():
            for number in ("1000", "1'000", "0x1'000", "0b1'0", "1'000u", "1'000.5f"):
                with self.subTest(name + " " + number):
                    self._assert_caught(build(number), needle)

    def test_r7_real_character_literals_and_strings_are_still_lexed_as_literals(self) -> None:
        # Literals only (green before and after the fix): the separator rule must not touch a real literal.
        literals = ("char a = 'a'; char b = '\\''; char c = u8'x'; char16_t d = u'y'; char32_t e = U'z'; wchar_t f = L'w';\n"
                    "const char *s = \"it's\"; char g = '1'; char h = '2'; char i = '0'; auto j = (1 == 1) ? 'a' : 'b';\n")
        blank, keep = strip_cpp(literals)
        self.assertEqual(blank, ("char a = ' '; char b = '  '; char c = u8' '; char16_t d = u' '; char32_t e = U' '; wchar_t f = L' ';\n"
                                 "const char *s = \"    \"; char g = ' '; char h = ' '; char i = ' '; auto j = (1 == 1) ? ' ' : ' ';\n"))
        self.assertEqual(keep, literals)
        # The same literals beside separated numbers: numbers stay whole and the literals around them still blank.
        mixed = "int n = 1'000; char a = 'a'; int m = 0x1'000; const char *s = \"it's\"; char b = '\\''; float f = 1'0.5f;\n"
        blank, keep = strip_cpp(mixed)
        self.assertEqual(blank, "int n = 1'000; char a = ' '; int m = 0x1'000; const char *s = \"    \"; char b = '  '; float f = 1'0.5f;\n")
        self.assertEqual(keep, mixed)
        # A key-event spelling inside a literal is still not a construction, with a separated number on the same line.
        literal = "const char *s = \"QKeyEvent press{}\"; char c = 'Q'; int n = 1'000;\nchar x = 'K';\n"
        self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": literal}), [])

    # r8 (sol r7 blocker, HUB RULING 2026-11-18 ROUND_TAIL): the named-cast exemption read the cast's operand group as an
    # empty `()`, so a cast whose operand PRODUCES an event (`event->clone()`) passed as a read of the delivered event. A cast
    # is exempt only when its operand is the bare identifier of the delivered event; any other operand (a call, a member
    # access, `->clone()`, a nested cast, a dereference) is never exempt.
    _R8_FOCUS_GUARD_CAST_RE = "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event );"
    _R8_CLONE_OPERANDS = {
        "typed declaration, clone": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event->clone() );",
        "auto declaration, clone": "auto *keyEvent = static_cast<QKeyEvent*>( event->clone() );",
        "dynamic_cast declaration, clone": "QKeyEvent *keyEvent = dynamic_cast<QKeyEvent*>( event->clone() );",
        "qobject_cast declaration, clone": "QKeyEvent *keyEvent = qobject_cast<QKeyEvent*>( event->clone() );",
        "reinterpret_cast declaration, clone": "QKeyEvent *keyEvent = reinterpret_cast<QKeyEvent*>( event->clone() );",
        "a call": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( cloneOf( event ) );",
        "a call with no argument": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( makeEvent() );",
        "a member access": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( holder.event );",
        "an arrow member access": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( holder->event );",
        "a dereference": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( *eventPointer );",
        "a nested cast": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( static_cast<QEvent*>( event ) );",
        "a subscript": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( events[0] );",
        "a qualified name": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( Holder::event );",
        "a grouped operand": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( ( event ) );",
        "a ternary": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( ok ? event : other );",
        "a new expression": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( new QEvent( QEvent::KeyPress ) );",
        "an empty operand": "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( );",
    }

    def test_r8_a_cast_whose_operand_produces_an_event_is_a_synthesized_key_in_the_declaration_form(self) -> None:
        for name, injected in self._R8_CLONE_OPERANDS.items():
            with self.subTest(name):
                self._assert_caught(self._mutated(self._R8_FOCUS_GUARD_CAST_RE, injected, path=self._SPACE_TABLE),
                                    "synthesized key event")

    def test_r8_a_cast_whose_operand_produces_an_event_is_a_synthesized_key_in_the_assignment_and_inline_forms(self) -> None:
        cast = self._R8_FOCUS_GUARD_CAST_RE
        for name, injected in {
                "assignment, clone": "keyEvent = static_cast<QKeyEvent*>( event->clone() );",
                "assignment, call": "keyEvent = static_cast<QKeyEvent*>( cloneOf( event ) );",
                "an inline member read through a clone cast": "int copiedKey = static_cast<QKeyEvent*>( event->clone() )->key();",
                "a return of a member read through a clone cast": "return static_cast<QKeyEvent*>( event->clone() )->key();",
                "an inline member read through a call cast": "int copiedKey = static_cast<QKeyEvent*>( cloneOf( event ) )->key();",
                "a bare inline cast of a clone": "static_cast<QKeyEvent*>( event->clone() )->accept();"}.items():
            with self.subTest(name):
                self._assert_caught(self._mutated(cast, cast + "\n        " + injected, path=self._SPACE_TABLE),
                                    "synthesized key event")

    def test_r8_a_cast_whose_operand_produces_an_event_is_caught_in_a_fixture_file(self) -> None:
        # The same class off the real table: a fixture file, so no pinned-site machinery is involved.
        for name, injected in self._R8_CLONE_OPERANDS.items():
            with self.subTest(name):
                text = "bool f( QObject *w, QEvent *event )\n{\n    " + injected + "\n    return keyEvent->key();\n}\n"
                problems = self._key_synth_problems({"platform/qt/StatusDialog.h": text})
                self.assertTrue(any("synthesized key event" in p for p in problems), problems)

    def test_r8_a_cast_of_the_bare_delivered_event_identifier_stays_exempt(self) -> None:
        # Negative controls: the real tree scans clean, and every bare-identifier cast (any spacing, any cast keyword, a
        # member read through it) is still a read of the delivered event.
        self.assertEqual(scan_app_play_sources(self.sources), [])
        head = "bool f( QObject *w, QEvent *event )\n{\n"
        bound = "    QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event );\n"
        for text in (bound + "    return true;\n",
                     "    QKeyEvent *keyEvent = static_cast<QKeyEvent*>(event);\n    return true;\n",
                     "    QKeyEvent *keyEvent = static_cast<QKeyEvent*>(\n        event\n    );\n    return true;\n",
                     "    QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event_ );\n    return true;\n",
                     "    auto *keyEvent = dynamic_cast<QKeyEvent*>( event );\n    return true;\n",
                     "    auto *keyEvent = qobject_cast<QKeyEvent*>( e );\n    return true;\n",
                     "    keyEvent = static_cast<QKeyEvent*>( event );\n    return true;\n",
                     "    int k = static_cast<QKeyEvent*>( event )->key();\n    return k;\n",
                     "    return static_cast<QKeyEvent*>( event )->key();\n"):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": head + text + "}\n"}), [])

    def test_r8_a_trailing_dot_at_the_end_of_a_file_with_no_final_newline_does_not_crash_the_lexer(self) -> None:
        # adversary pass on 70336ec9 A3 (advisory, introduced by r7): `.` as the LAST character took the leading-dot number
        # branch because an empty `nxt` is "in" the digit string, then dereferenced a failed regex match.
        for text in ("#define DOT .", "// QKeyEvent: a comment only\n#define DOT .", ".", "int x = 1.", "int x = 0x1'0", "x = 5 ."):
            with self.subTest(text):
                blank, keep = strip_cpp(text)
                self.assertTrue(blank.endswith(text[-1]), blank)   # the last token survives (comment text is blanked)
                self.assertTrue(keep.endswith(text[-1]), keep)
                scan_app_play_sources({"platform/qt/OtherWidget.h": text})

    def test_r3_p2_a2_a_qualified_qkeyevent_include_is_not_a_synthesized_key(self) -> None:
        for text in ("#include <QtGui/QKeyEvent>\n", "#include <qevent.h>\n", '#include "QKeyEvent"\n'):
            with self.subTest(text):
                self.assertEqual(self._key_synth_problems({"platform/qt/StatusDialog.h": text}), [])

    # A2: a parenthesised `(qApp->notify)( w, e )` or a grouped `(QCoreApplication::sendEvent)(...)` escaped _EVENT_POST,
    # which required `name(`. The class is "a dispatch named any other way": EVERY identifier mention of postEvent,
    # sendEvent, sendSpontaneousEvent or notify is counted against the pinned sites (a call, a grouping, a pointer).
    _R3_A2_MUTANTS = {
        "(qApp->notify)( this, nullptr );": "event dispatch notify in platform/qt/MainWindow.cpp x1",
        "(QCoreApplication::sendEvent)( this, nullptr );": "event dispatch sendEvent in platform/qt/MainWindow.cpp x1",
        "(QCoreApplication::postEvent)( this, nullptr );": "event dispatch postEvent in platform/qt/MainWindow.cpp x2",
        "auto dispatch = &QCoreApplication::sendSpontaneousEvent;":
            "event dispatch sendSpontaneousEvent in platform/qt/MainWindow.cpp x1",
        "auto dispatch = std::mem_fn( &QApplication::notify );": "event dispatch notify in platform/qt/MainWindow.cpp x1",
    }

    def test_r3_a2_every_mention_of_a_dispatch_name_is_counted(self) -> None:
        for injected, needle in self._R3_A2_MUTANTS.items():
            with self.subTest(injected):
                self._assert_caught(self._inject_after_measured_loop_off(injected), needle)

    def test_r3_a2_a_grouped_notify_in_the_focus_guard_is_caught(self) -> None:
        anchor = "QKeyEvent *keyEvent = static_cast<QKeyEvent*>( event );"
        self._assert_caught(self._mutated(anchor, anchor + "\n        (qApp->notify)( QApplication::focusWidget(), keyEvent );",
                                          path=self._SPACE_TABLE),
                            "event dispatch notify in platform/qt/PlayerShortcutBinding.h x1")

    def test_r3_a2_every_file_that_mentions_a_dispatch_name_is_loaded(self) -> None:
        for text in ("(qApp->notify)( w, e );\n", "connectReady(notify)\n", "auto p = &QCoreApplication::postEvent;\n",
                     "(QCoreApplication::sendSpontaneousEvent)( w, e );\n"):
            with self.subTest(text):
                self.assertRegex(text, _PLAY_RELEVANT)
        # The two local callables named notify are loaded and pinned by file and count (reviewed, not a looser rule).
        for path in ("platform/qt/FocusPixelMapManager.cpp", "platform/qt/SyncDownloadWaiter.h"):
            with self.subTest(path):
                self.assertIn(path, self.sources)

    def test_the_binding_exemption_needs_the_exact_expression(self) -> None:
        # A Key_Space merely NEAR a QKeySequence is not the reviewed expression.
        for text in ("QKeySequence( Qt::Key_Space + 0 )", "QKeySequence( k ), Qt::Key_Space", "QKeySequence( Key_Space )"):
            with self.subTest(text):
                problems = self._key_synth_problems({self._SPACE_TABLE: "inline void w() { f( " + text + " ); }\n"})
                self.assertTrue(any("synthesized key event" in p for p in problems), problems)

    def test_a_third_postevent_fails_the_scan(self) -> None:
        third = "\nvoid h() { QCoreApplication::postEvent( this, new QKeyEvent( QEvent::KeyPress, 0, {} ) ); }\n"
        for path in ("platform/qt/MainWindow.cpp", "platform/qt/LookAssistAnalysisPump.h", "platform/qt/OtherWidget.cpp"):
            with self.subTest(path):
                sources = dict(self._PINNED_POST_FIXTURE)
                sources[path] = sources.get(path, "") + third
                problems = self._event_dispatch_problems(sources)
                count = 2 if path in self._PINNED_POST_FIXTURE else 1
                self.assertEqual(problems, [f"event dispatch postEvent in {path} x{count}: not a pinned site "
                                            "(the Play shortcut can be synthesized)"])

    def test_the_tokenizer_is_not_fooled_by_comments_or_strings(self) -> None:
        blank, keep = strip_cpp('a = "//"; b(); // c\n/* d */ e = \'x\'; f = R"x(//)x";\n')
        self.assertIn("b();", blank)
        self.assertNotIn("c", blank.replace("b", "").replace("e", "").replace("f", "").replace("a", ""))
        self.assertIn('"//"', keep)
        self.assertEqual(blank.count("\n"), 2)

    def test_the_scan_finds_the_original_pre_enforce_2_tree_red(self) -> None:
        # The ENFORCE-1 head (767219f0) plays through bare actionPlay->trigger() and enables Loop in its
        # warm-up: embedded excerpt of that code (red-first for this class).
        excerpt = {
            "platform/qt/MainWindow.cpp":
                "            if( !loopWasCheckedForLookAssist ) ui->actionLoop->trigger();\n"
                "            if( !ui->actionPlay->isChecked() )\n            {\n"
                "                ui->actionPlay->trigger();\n            }\n",
        }
        problems = scan_app_play_sources(excerpt)
        self.assertTrue(any("Loop action" in p for p in problems), problems)
        self.assertTrue(any("Play action" in p for p in problems), problems)

    # -- ENFORCE-2 round 2: pins for each blocker's resolution -------------------------------------------

    def test_b1_every_caller_requests_a_window_that_reaches_the_floor(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        # the gate evaluates the request with the unit-tested rule; the shared helper rejects < 20 s
        self.assertIn("checkPlayableWindow( site, requestedSeconds )", code)
        main = strip_cpp(self.sources[self.MAIN])[1]
        self.assertIn("PLAY_DURATION_TOO_SHORT (--seconds=", main)
        # HFR-10S-1: at parse the clip is not open, so only what NO clip could admit is refused there; the clip's own
        # floor is applied by runGuiPlaybackSmoke once it is open, before anything plays.
        self.assertRegex(main, r"seconds \+ 1e-9 < playback_frame_range::kLowestMinPlayWindowSeconds")
        self.assertIn("if( options.durationMs + 1e-6 < playGateMinPlayWindowSeconds() * 1000.0 )", code)
        smoke = _function_body(self.sources[self.MAIN_WINDOW], "int MainWindow::runGuiPlaybackSmoke(")
        self.assertLess(smoke.index("options.durationMs + 1e-6 < playGateMinPlayWindowSeconds()"),
                        smoke.index('programmaticPlay( "gui-smoke-measured"'))

    def test_b2_every_automation_mode_waits_for_the_engines_source_frame_count(self) -> None:
        # ENFORCE-3: the ENFORCE-2 wall-clock floor (playHoldReachedFloor) is retired. Each automation mode waits on
        # programmaticPlayState (the engine's counted source frames); the exact statements are pinned in
        # app_play_scan.PINNED_STOP_STATEMENTS and the wait loops in PINNED_WAIT_LOOPS (both mutation-tested below).
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        self.assertNotIn("playHoldReachedFloor", code)
        for pinned in ("programmaticPlayState( autoSettleClock.elapsed(), autoSettleSafetyMs )",
                       "programmaticPlayState( playActionClock.elapsed(), playActionSafetyMs )",
                       "programmaticPlayState( playbackClock.elapsed(), measuredSafetyMs )",
                       "programmaticPlayState( autoplayClock->elapsed(),"):
            self.assertEqual(code.count(pinned), 1, pinned)
        self.assertNotIn("playActionTimeout", code)
        # the lifecycle stress switch: only once the engine counted the source frames, refused below 20 s at launch
        self.assertIn("&& programmaticPlayConsumed()", code)
        self.assertIn("!playback_frame_range::stressSwitchReachesFloor( options.stressSwitchAtMs, playGateMinPlayWindowSeconds() )", code)
        header = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        self.assertRegex(header, r"int stressSwitchAtMs = 20000;")
        main = strip_cpp(self.sources[self.MAIN])[1]
        self.assertIn("stressSwitchReachesFloor(stressSwitchAtMs, playback_frame_range::kLowestMinPlayWindowSeconds)", main)
        self.assertRegex(main, r'QStringLiteral\("20000"\)')
        self.assertNotRegex(main, r'QStringLiteral\("1000"\)\);\s*parser\.addOption\(stressSwitchAtMsOpt\)')
        # a measured Play that did not consume the source frames is a typed failure, never a pass
        self.assertIn('programmaticStop( "gui-smoke-measured-early-end" )', code)
        self.assertIn("playStopFailureReason( measuredState )", code)

    def test_b2_the_play_window_is_timed_from_the_moment_play_has_started(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        # The paused window check uses this same site before grade preparation.
        # Only the successful Play path can start the measurement clock.
        trigger = 'if( !programmaticPlay( "gui-smoke-measured",'
        self.assertEqual(code.count(trigger), 1)
        after_play = code[code.index(trigger):][:2500]
        checked = after_play.index("if( !ui->actionPlay->isChecked() )")
        failure_end = after_play.index("}", checked)
        self.assertIn("return 7;", after_play[checked:failure_end])
        self.assertGreater(after_play.index("playbackClock.restart();"), failure_end)

    def test_b3_the_gate_measures_the_range_the_engine_plays(self) -> None:
        _, code = strip_cpp(self.sources[self.MAIN_WINDOW])
        body = _function_body(self.sources[self.MAIN_WINDOW], "playback_frame_range::PlayableWindowVerdict MainWindow::checkPlayableWindow(")
        self.assertIn("!f3CutRangeRepairDisabledByEnvironment()", body)
        mutated = self._mutated("!f3CutRangeRepairDisabledByEnvironment(),", "true,")
        mutated_body = _function_body(mutated[self.MAIN_WINDOW], "playback_frame_range::PlayableWindowVerdict MainWindow::checkPlayableWindow(")
        self.assertNotIn("f3CutRangeRepairDisabledByEnvironment", mutated_body)
        # the knob is the ONLY environment variable that touches the cut range anywhere in platform/qt
        range_knobs = set()
        for path, text in self.sources.items():
            for name in re.findall(r"MLVAPP_[A-Z0-9_]*(?:CUT_RANGE|CUTRANGE|CUT_IN|CUT_OUT)[A-Z0-9_]*", strip_cpp(text)[1]):
                range_knobs.add(name)
        self.assertEqual(range_knobs, {"MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR"})

    # -- PLAYBACK-CLIP-LENGTH-ENFORCE-3: the source-frame class, pinned and mutation-tested -------------------

    def _enforce3_mutations(self) -> dict[str, dict[str, str]]:
        """name -> a deliberately broken copy of the real sources the scan must flag."""
        restart = "playbackClock.restart();"
        loop_body = (r"(== playback_frame_range::PlayStopState::Continue \)\s*\{)"
                     r"(\s*qApp->processEvents\( QEventLoop::AllEvents \);\s*sleepGuiThreadForSmokeRunner\( 10 \);)")
        return {
            # sol r2 hardening: a raw stop inserted after the clock restart (the exact repro)
            "raw setChecked(false) after playbackClock.restart()":
                self._mutated(restart, restart + "\n    ui->actionPlay->setChecked( false );"),
            "raw on_actionPlay_triggered(false) after the restart":
                self._mutated(restart, restart + "\n    on_actionPlay_triggered( false );"),
            "a conditional raw stop on a wall clock":
                self._mutated(restart, restart + "\n    if( playbackClock.elapsed() > 5000 ) ui->actionPlay->setChecked( false );"),
            "a new programmaticStop site": self._mutated(restart, restart + '\n    programmaticStop( "a-new-early-stop" );'),
            # sol r2 hardening: COMPLETE request expressions
            "settle request divided by 20":
                self._mutated_re(r'(programmaticPlay\(\s*"profile-look-assist-settle"\s*,\s*playGateMinPlayWindowSeconds\(\))',
                                 r"\1 / 20.0"),
            "play-action request minus 19":
                self._mutated_re(r'(programmaticPlay\(\s*"profile-exercise-play-action"\s*,\s*playGateMinPlayWindowSeconds\(\))',
                                 r"\1 - 19"),
            "autoplay request times zero": self._mutated("programmaticPlay( \"autoplay\", autoplaySeconds )",
                                                          "programmaticPlay( \"autoplay\", autoplaySeconds * 0 )"),
            "smoke request widened": self._mutated_re(
                r'(playback_frame_range::smokePlayRequestSeconds\(\s*options\.durationMs,\s*options\.targetPresentedFrames,\s*presentedTargetFps\s*\))',
                r"\1 + 100.0"),
            # sol r2 hardening: an extra exit condition inside a hold loop
            "an extra break in the settle hold loop": self._mutated_re(loop_body, r"\1 if( m_lastLookAssistDiagnosticsValid ) break; \2"),
            # the wall clock comes back
            "a wall-clock wait loop on the Play action":
                self._mutated(restart, restart + "\n    while( playbackClock.elapsed() < 20000 && ui->actionPlay->isChecked() ) { qApp->processEvents(); }"),
            "the retired wall-clock predicate":
                self._mutated(restart, restart + "\n    const bool wallClockFloor = playHoldReachedFloor( playbackClock.elapsed() );"),
            # REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1: the loop's stop decision is measuredPlayLoopShouldStop (its states are
            # exercised by PlaybackMeasuredLoopExit in test_playback_frame_range.cpp); the call must still see the real state and
            # the real presented counts, or a pinned capture is back to breaking on a timeline Reached (exit 11).
            "the measured loop ignores an engine that ended early":
                self._mutated_re(r"measuredPlayLoopShouldStop\(\s*measuredState,",
                                 "measuredPlayLoopShouldStop( measuredState == playback_frame_range::PlayStopState::EndedEarly "
                                 "? playback_frame_range::PlayStopState::Continue : measuredState,"),
            "the measured loop stops on a timeline Reached before the pinned presented count": self._mutated_re(
                r"m_playbackSmokeTargetPresentedFrames,\s*playback_frame_range::pinnedPresentStopCount\(\s*m_playbackSmokePinnedWindow\s*\),\s*m_playRequiredSourceFrames,\s*ui->actionPlay->isChecked\(\),\s*m_sourceAdvance\.consumed\(\)\s*\)\s*\)\s*\{\s*break;",
                "0, 0, 0, false, 0 ) ) { break;"),
            # r8 (the r7 venue run, observed=470 of 480): the loop counts the distinct window frames shown, never raw presents
            "the measured loop counts raw presents again": self._mutated_re(
                r"playback_frame_range::pinnedPresentStopCount\(\s*m_playbackSmokePinnedWindow\s*\),\s*m_playRequiredSourceFrames,",
                "m_playbackSmokePresentedFrames, m_playRequiredSourceFrames,"),
            # adversary A2/A3 on 7f0f6d58: the loop is told the admitted window and whether Play still runs
            "the measured loop is no longer told the admitted window": self._mutated_re(
                r"pinnedPresentStopCount\(\s*m_playbackSmokePinnedWindow\s*\),\s*m_playRequiredSourceFrames,",
                "pinnedPresentStopCount( m_playbackSmokePinnedWindow ), INT64_MAX,"),
            "the measured loop is no longer told whether Play still runs": self._mutated_re(
                r"pinnedPresentStopCount\(\s*m_playbackSmokePinnedWindow\s*\),\s*m_playRequiredSourceFrames,\s*ui->actionPlay->isChecked\(\),",
                "pinnedPresentStopCount( m_playbackSmokePinnedWindow ), m_playRequiredSourceFrames, true,"),
            # r3 (Grok G1(b) on ee8f00bc): the loop is told how far the timeline has run, or a stalled present plays on past the window
            "the measured loop is no longer told how far the timeline has run": self._mutated_re(
                r"ui->actionPlay->isChecked\(\),\s*m_sourceAdvance\.consumed\(\)\s*\)\s*\)\s*\{\s*break;",
                "ui->actionPlay->isChecked(), m_playRequiredSourceFrames ) ) { break;"),
            # the engine counts, the gate paces, the stop waits
            "the presented-frames stop no longer waits for the source frames": self._mutated_re(
                r"\n\s*&& programmaticPlayConsumed\(\)\s*// ENFORCE-3: N presented frames[^\n]*", ""),
            "the gate is not told the engine pace": self._mutated("enginePaceFps > 0.0 ? enginePaceFps : -1.0, automationPlayPaceMode() );", "0.0, automationPlayPaceMode() );"),
            # CPU-LOOK-LEG-PACE-ABORT-1: the pace mode reaches the admission, the stop decision and every safety-net budget
            "the admission is no longer told the pace mode": self._mutated("enginePaceFps > 0.0 ? enginePaceFps : -1.0, automationPlayPaceMode() );", "enginePaceFps > 0.0 ? enginePaceFps : -1.0 );"),
            "the stop decision is no longer told the pace mode": self._mutated("elapsedMs, safetyMs, automationPlayPaceMode(), m_playPaceHistory );", "elapsedMs, safetyMs, m_playPaceHistory );"),
            # MERGE-MASTER r11 (ADV-A1b): the probe judges the pace the Play has shown, so it must be noted and handed over
            "the stop decision is no longer given the pace history": self._mutated("automationPlayPaceMode(), m_playPaceHistory );", "automationPlayPaceMode() );"),
            "the observation is no longer noted in the pace history": self._mutated("m_playPaceHistory.note( m_sourceAdvance.consumed(), elapsedMs );", ""),
            "the autoplay budget ignores the pace mode": self._mutated(
                "playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() ) );\n                        if( autoplayState",
                "playback_frame_range::playSafetyMs( m_playRequestedSeconds ) );\n                        if( autoplayState"),
            "the settle budget ignores the pace mode": self._mutated(
                "autoSettleSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() );",
                "autoSettleSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds );"),
            "the play-action budget ignores the pace mode": self._mutated(
                "playActionSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() );",
                "playActionSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds );"),
            "the engine tick stops feeding the counter (non-drop)":
                self._mutated("m_sourceAdvance.noteEngineTick( sourcePositionBeforeTick,", "(void)( sourcePositionBeforeTick,"),
            "the engine tick stops feeding the counter (drop-frame)":
                self._mutated("m_sourceAdvance.noteEngineTick( dropFrameTick.correctedStart,", "(void)( dropFrameTick.correctedStart,"),
            "getFramerate reads the persisted override again":
                self._mutated("if( m_fpsOverride && !m_automationPacingIsolated ) return m_frameRate;",
                              "if( m_fpsOverride ) return m_frameRate;"),
            "the smoke entry no longer isolates pacing": self._mutated('isolateAutomationPacing( "gui-smoke-entry" );', ""),
            "the profile entry no longer isolates pacing": self._mutated('isolateAutomationPacing( "profile-entry" );', ""),
            "the autoplay hook no longer isolates pacing": self._mutated('isolateAutomationPacing( "autoplay" );', ""),
            "the gate stops resetting the counter for its Play": self._mutated(
                "m_sourceAdvance = playback_frame_range::SourceFrameAdvanceCounter();", ""),
            "the gate stops recording the required frames": self._mutated(
                "m_playRequiredSourceFrames = verdict.requiredFrames;", ""),
            "programmaticPlayConsumed always true": self._mutated(
                "return m_playRequiredSourceFrames > 0 && m_sourceAdvance.consumed() >= m_playRequiredSourceFrames;",
                "return true;"),
            "the autoplay poll stops without asking the engine": self._mutated(
                "if( autoplayState == playback_frame_range::PlayStopState::Continue ) return;", ""),
        }

    def test_enforce3_every_source_frame_mutation_is_caught(self) -> None:
        for name, mutated in self._enforce3_mutations().items():
            with self.subTest(name):
                problems = scan_app_play_sources(mutated)
                self.assertTrue(problems, f"the scan did not go red on: {name}")

    def test_enforce3_sol_r2_repro_the_old_scan_returned_nothing(self) -> None:
        # Red-first: the f9998815 scan (a raw setChecked(false) was a "safe form" anywhere) is reproduced as the
        # property it lacked -- the mutation above must be caught by NAMING the function, not by luck.
        restart = "playbackClock.restart();"
        problems = scan_app_play_sources(
            self._mutated(restart, restart + "\n    ui->actionPlay->setChecked( false );"))
        self.assertTrue(any("MainWindow::runGuiPlaybackSmoke" in p and "(3, 0, 2)" in p for p in problems), problems)

    def test_player_fullscreen_keeps_playing_1_a_resize_stop_is_an_unreviewed_stop(self) -> None:
        # PLAYER-FULLSCREEN-KEEPS-PLAYING-1: resizeEvent no longer stops Play, so its pin is gone; putting the old
        # stop back (a fullscreen toggle ends playback again) must fail the scan by naming the function.
        from tools.repo_hygiene.app_play_scan import REVIEWED_PLAY_STOPS
        self.assertNotIn("MainWindow::resizeEvent", REVIEWED_PLAY_STOPS)
        self.assertEqual(scan_app_play_sources(self.sources), [])
        anchor = "case resize_playback_policy::Action::KeepPlaying:"
        problems = scan_app_play_sources(self._mutated(anchor, anchor + "\n        ui->actionPlay->setChecked( false );"))
        self.assertTrue(problems, "the scan did not go red on a resize stop")
        self.assertTrue(any("unreviewed Play stop in MainWindow::resizeEvent" in p for p in problems), problems)

    # PLAYER-FULLSCREEN-CONTROL-BAR-1 r3: the bar's Play button is one reviewed user-input trigger, pinned as the WHOLE
    # fullscreenBarInput body; the bar reads the play state only through isChecked() (no connect on the action).
    _BAR_TOGGLE = "case fullscreen_bar::Action::TogglePlay: ui->actionPlay->trigger(); fullscreenBarSyncPlayState(); break;"

    def test_player_fullscreen_control_bar_1_the_bar_input_body_is_pinned(self) -> None:
        self.assertIn("bool MainWindow::fullscreenBarInput(", PINNED_HELPER_BODIES)
        self.assertEqual(scan_app_play_sources(self.sources), [])

    def test_player_fullscreen_control_bar_1_a_second_trigger_in_the_bar_input_changes_the_pin(self) -> None:
        problems = scan_app_play_sources(self._mutated(
            self._BAR_TOGGLE, self._BAR_TOGGLE.replace("trigger();", "trigger(); ui->actionPlay->trigger();", 1)))
        self.assertTrue(any("pinned helper body changed" in p and "fullscreenBarInput" in p for p in problems), problems)

    def test_player_fullscreen_control_bar_1_a_trigger_on_another_action_changes_the_pin(self) -> None:
        problems = scan_app_play_sources(self._mutated(
            "case fullscreen_bar::Action::PrevFrame: ui->actionPreviousFrame->trigger(); break;",
            "case fullscreen_bar::Action::PrevFrame: ui->actionPlay->trigger(); break;"))
        self.assertTrue(any("pinned helper body changed" in p and "fullscreenBarInput" in p for p in problems), problems)

    def test_player_fullscreen_control_bar_1_a_connect_on_the_play_action_is_unreviewed(self) -> None:
        # The r2 head's feed (hosted CI run 44773031416): a connect on the Play action in the bar's show path.
        anchor = "m_fullscreenBarFrameFeed = true;"
        problems = scan_app_play_sources(self._mutated(anchor, "m_fullscreenBarPlayFeed = connect( ui->actionPlay, "
                                                       "&QAction::toggled, this, [this]( bool ) { fullscreenBarFeed(); } );\n"
                                                       "        " + anchor))
        self.assertTrue(any("unreviewed use of the Play action" in p and "&QAction::toggled" in p for p in problems), problems)

    def test_player_fullscreen_control_bar_1_a_second_dispatch_in_the_bar_widget_is_unreviewed(self) -> None:
        bar = "platform/qt/FullscreenControlBar.cpp"
        self.assertEqual(PINNED_EVENT_SITES[(bar, "sendEvent")], 1)
        anchor = "    QCoreApplication::sendEvent( target, &copy );"
        problems = scan_app_play_sources(self._mutated(anchor, anchor + "\n" + anchor, path=bar))
        self.assertTrue(any("event dispatch sendEvent in platform/qt/FullscreenControlBar.cpp x2" in p for p in problems),
                        problems)

    def test_player_fullscreen_control_bar_1_a_trigger_outside_the_pinned_body_is_unreviewed(self) -> None:
        anchor = "void MainWindow::fullscreenBarSyncPlayState( void )\n{"
        problems = scan_app_play_sources(self._mutated(anchor, anchor + "\n    ui->actionPlay->trigger();"))
        self.assertTrue(any("unreviewed use of the Play action" in p for p in problems), problems)

    def test_player_toolbar_transport_buttons_1_the_stop_button_is_one_reviewed_user_input_stop(self) -> None:
        # PLAYER-TOOLBAR-TRANSPORT-BUTTONS-1: the Stop button seeks to cut in, then pauses (the closeEvent user-pause form).
        from tools.repo_hygiene.app_play_scan import REVIEWED_PLAY_STOPS
        self.assertEqual(REVIEWED_PLAY_STOPS["MainWindow::on_actionStop_triggered"], (1, 1, 0))

    def test_player_toolbar_transport_buttons_1_a_second_stop_in_the_stop_slot_fails_by_name(self) -> None:
        # PLAYBACK-AV-SYNC-CONTINUOUS-1 r14: the anchor carries r13's sync-session fence, which sits between the brace and the stop
        # (the fence is not a Play stop: the reviewed count stays (1, 1, 0); only the mutation's anchor text moved with the source)
        anchor = ("        else restartDropFrameRunCount( false );\n    }\n    if( ui->actionPlay->isChecked() )\n    {\n"
                  "        // PLAYBACK-AV-SYNC-CONTINUOUS-1 r13 (adversary pass r13 A1): the sync session is fenced before Play turns off\n"
                  "        if( m_pAudioPlayback ) m_pAudioPlayback->invalidateSyncSession();\n"
                  "        ui->actionPlay->setChecked( false );")
        problems = scan_app_play_sources(self._mutated(anchor, anchor + "\n        ui->actionPlay->setChecked( false );"))
        self.assertTrue(any("MainWindow::on_actionStop_triggered" in p and "(2, 1, 0)" in p for p in problems), problems)

    def test_enforce3_the_reviewed_stop_table_covers_every_stop_in_the_real_sources(self) -> None:
        from tools.repo_hygiene.app_play_scan import REVIEWED_PLAY_STOPS
        for function in ("MainWindow::MainWindow", "MainWindow::runGuiPlaybackSmoke",
                         "MainWindow::runHeadlessPlaybackProfile", "MainWindow::notePlaybackSmokePresentedFrame",
                         "MainWindow::playbackHandling", "MainWindow::programmaticPlay"):
            self.assertIn(function, REVIEWED_PLAY_STOPS)

    def test_fable_the_autoplay_hook_cannot_arm_in_a_smoke_or_profile_run(self) -> None:
        main = strip_cpp(self.sources[self.MAIN])[1]
        # the windows are built with argv = { appName } only, so the startup-file hook cannot arm ...
        self.assertEqual(len(re.findall(r"char \*smokeArgv\[\] = \{ appName\.data\(\), nullptr \};", main)), 1)
        self.assertEqual(len(re.findall(r"char \*profileArgv\[\] = \{ appName\.data\(\), nullptr \};", main)), 1)
        # ... and a launch that carries the variable is refused, typed, before any window exists
        self.assertIn("AUTOPLAY_REFUSED_IN_AUTOMATION", main)
        self.assertRegex(main, r'\(profile_playback \|\| gui_playback_smoke\)\s*&&\s*qEnvironmentVariableIntValue\("MLVAPP_AUTOPLAY_SECONDS"\) != 0')
        self.assertLess(main.index("AUTOPLAY_REFUSED_IN_AUTOMATION"), main.index("MyApplication a(argc, argv);"))


# HUB-VM-NO-LOCAL-PLAYBACK-1: this module runs the real launcher scripts against a stand-in exe that is never launched. The launchers
# refuse on the hub VM (tools/profiling/dual-venue/hub-hosts.json) unless the CI-fixture override is set, so set it for this module's
# own subprocesses only, in the test process (an agent command can never set it: hook rule NA-11 proposal).
_HUB_FIXTURE_ENV = "MLVAPP_HUB_PLAYBACK_CI_FIXTURE"
_hub_fixture_env_before = None


def setUpModule() -> None:
    global _hub_fixture_env_before
    _hub_fixture_env_before = os.environ.get(_HUB_FIXTURE_ENV)
    os.environ[_HUB_FIXTURE_ENV] = "CI_FIXTURE_ONLY"


def tearDownModule() -> None:
    if _hub_fixture_env_before is None:
        os.environ.pop(_HUB_FIXTURE_ENV, None)
    else:
        os.environ[_HUB_FIXTURE_ENV] = _hub_fixture_env_before


if __name__ == "__main__":
    unittest.main()
