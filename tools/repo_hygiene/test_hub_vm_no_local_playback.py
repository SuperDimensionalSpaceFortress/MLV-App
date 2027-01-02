"""HUB-VM-NO-LOCAL-PLAYBACK-1 (owner objection 2026-10-11): no MLVApp GUI or playback run of any kind on the hub VM.

The hub VM (Virtual-Ten) is a VMware guest on Ultra-Magnus: a local playback shows a window on the owner's machine and contaminates
the Ultra-Magnus venue legs. Incident: producer prompt PLAYBACK-CPU-PACE-GAP-1 r1 said to run the exactness arms "where a GUI
desktop session and the clip exist"; the lane ran the app's smoke entry on the hub.

One refusal per surface, each with a RED fixture here:
  * the app entries (platform/qt/HubHostPlaybackGuard.h, main.cpp): pinned to tools/profiling/dual-venue/hub-hosts.json and wired
    in tests/console/test_hub_host_playback_guard.cpp (the C++ side needs a GUI build; this file pins the copies of the host list);
  * the tracked launcher scripts: an inline guard, executed here with COMPUTERNAME=VIRTUAL-TEN;
  * the lane wrapper tools/coordination/Invoke-Lane.ps1: a lane on a hub host whose prompt tells it to run playback locally is
    refused before any process or run dir exists;
  * the prompt lint tools/coordination/lane-local-playback-lint.ps1 (also run by .claude-state/hub-autopilot/dispatch-perf-lane.ps1).

Nothing here launches MLVApp or a lane. The two executed surfaces (Invoke-Lane, the launchers) are driven only down their REFUSAL path.
Launch command lines in the fixtures are assembled at run time so this file itself never contains one.
"""

from __future__ import annotations

import ast
import contextlib
import gc
import hashlib
import inspect
import io
import itertools
import json
import operator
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
import tokenize
import unicodedata
import unittest
import warnings
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
HOSTS_JSON = ROOT / "tools" / "profiling" / "dual-venue" / "hub-hosts.json"
VENUES_JSON = ROOT / "tools" / "profiling" / "dual-venue" / "venues.json"
GUARD_HEADER = ROOT / "platform" / "qt" / "HubHostPlaybackGuard.h"
LINT_PS1 = ROOT / "tools" / "coordination" / "lane-local-playback-lint.ps1"
INVOKE_LANE = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
PROFILING = ROOT / "tools" / "profiling"


def _lint_reading_body() -> str:
    """The text where the lint READS its word lists: the cached pattern-set builder (Get-LintPatternSet, which turns every exposed list
    into a pattern once per process since r11) through the end of the file, which includes the findings function. The structural pins
    below check this region, so a list member cannot be exposed and left unread by either function."""
    text = LINT_PS1.read_text(encoding="utf-8")
    return text[text.index("function Get-LintPatternSet"):]


PWSH = shutil.which("pwsh")
requires_pwsh = unittest.skipIf(PWSH is None, "pwsh is not on PATH")

# Pieces of launch command lines, assembled so no literal command line sits in this file.
APP = "MLVApp" + ".exe"
SMOKE_MODE = "--gui-smoke-" + "playback"
SMOKE_SCRIPT = "run-release-" + "gui-smoke.ps1"

# The tracked launchers that start the app in a playback / smoke / profile mode on THIS machine. Each carries the inline guard.
GUARDED_LAUNCHERS = [
    "capture-reference-frame.ps1",
    "run-local-gpu-capability.ps1",
    SMOKE_SCRIPT,
    "run-release-playback-profile.ps1",
    "run-um-auto-smoke.ps1",
    "start-release-cuda-playback.ps1",
    "test-app-play-gate-offscreen.ps1",
    "validate-visible-playback.ps1",
]
# Scripts that name a playback flag but run it on a venue (over ssh), so the hub-host guard has nothing to guard.
REMOTE_ONLY = {
    "run-ultra-magnus-profile.ps1",
    "ssh-gpu-probe.ps1",
}
GUARD_MARKER = "HUB-VM-NO-LOCAL-PLAYBACK-1 guard"

# The incident wording, as the producer prompt carried it.
INCIDENT_LINE = ("  - Run it where a GUI desktop session and the M16-1243 clip exist. "
                 "If the clip is not on this host, run the two arms as venue jobs through the chain runner.")


LINT_REL = "tools/coordination/lane-local-playback-lint.ps1"
# Where the differential pin takes the baseline lint from: the first ref that resolves (HUB_VM_LINT_BASELINE_REF overrides).
BASELINE_REFS = ("fork/master", "origin/master", "master")


def _config() -> dict:
    return json.loads(HOSTS_JSON.read_text(encoding="utf-8"))


def _baseline_lint_source() -> tuple[str, str] | None:
    """(ref, text) of the lint at the first baseline ref that resolves, or None when no ref does (e.g. a shallow CI clone)."""
    refs = ((os.environ["HUB_VM_LINT_BASELINE_REF"],) if os.environ.get("HUB_VM_LINT_BASELINE_REF") else BASELINE_REFS)
    for ref in refs:
        done = subprocess.run(["git", "-C", str(ROOT), "show", f"{ref}:{LINT_REL}"], capture_output=True, timeout=60, env=_git_env())
        if done.returncode == 0 and done.stdout:
            return ref, done.stdout.decode("utf-8")
    return None


# PREVIOUS-HEAD DIFFERENTIAL (r7; CoS Prevention on PR #448 a595464f, ruling candidate mlv-safety-lint-exemption-defeater-corpus-r1).
# The differential against master cannot see a narrowing that undoes the PREVIOUS head's own safety gains: a row the previous head
# refused and master passes shows as zero flips against master. Every round therefore also runs the corpus against the lint of the PR
# head the round STARTED from. EACH ROUND MOVES THIS to the head it started from (r13 started from r12 d2f3cd05; r12 started from r11b c574ea89; r11b started from r10
# d291f184; r10 started from r9 fd190b6d, and r9 changed no lint behaviour). It is checked to be an ancestor of HEAD, so a rebase that
# drops it fails loudly in CI instead of silently weakening the gate.
PREVIOUS_PR_HEAD = "d2f3cd05c311f60b8151fe578742c0b3fa104a22"
# NA2-RULE4-PER-LAUNCHER-SCOPE-1: the r1 head of this PR (the lint CoS reproduced the cross-`;` swallow on). The r2 RED rows are
# pinned against it in PromptLintTests (test_red_rule4_r2_*), apart from the previous-head differential above, whose r13 multi-line
# closure assertions are tied to d2f3cd05.
RULE4_R1_PR_HEAD = "75cb00e1213c7282c02f5f53f3908c2e26e4785c"
# r4b (CoS Improvement 6224545625): the master this PR branched from (merge of #448), whose rule 4 read only the first launcher
# occurrence. The RED proof of the r1 second-launcher rows is pinned to it (test_rule4_the_refuse_rows_are_red_on_the_baseline); it
# never moves, because every later master carries the change.
RULE4_PRE_CHANGE_MASTER = "2f8d1a97f954a69e45200fba130e9472e838a178"


def _previous_head_lint_source() -> tuple[str, str] | None:
    """(ref, text) of the lint at PREVIOUS_PR_HEAD, or None when that commit is not in this clone."""
    done = subprocess.run(["git", "-C", str(ROOT), "show", f"{PREVIOUS_PR_HEAD}:{LINT_REL}"], capture_output=True, timeout=60, env=_git_env())
    if done.returncode == 0 and done.stdout:
        return PREVIOUS_PR_HEAD[:8], done.stdout.decode("utf-8")
    return None


def _require_previous_head_lint() -> tuple[str, str]:
    """(ref, text) of the lint at PREVIOUS_PR_HEAD. Skips once master already carries this lint (a squash-merged PR head is no longer
    reachable, and the comparison is moot); a missing commit FAILS in hosted CI (fetch-depth: 0) and skips in a clone without history."""
    base = _baseline_lint_source()
    if base is not None and base[1].replace("\r\n", "\n") == LINT_PS1.read_text(encoding="utf-8").replace("\r\n", "\n"):
        raise unittest.SkipTest(f"{base[0]} already carries this lint; the previous PR head is no longer a baseline")
    prev = _previous_head_lint_source()
    if prev is None:
        message = f"previous PR head {PREVIOUS_PR_HEAD[:8]} is not in this clone; the previous-head differential needs the PR history"
        if os.environ.get("GITHUB_ACTIONS") == "true":
            raise AssertionError(message + " -- the hygiene jobs check out with fetch-depth: 0, so a missing commit is a stale PREVIOUS_PR_HEAD or a broken checkout")
        raise unittest.SkipTest(message)
    return prev


def _rule4_r1_head_lint(head: str = RULE4_R1_PR_HEAD, label: str = "r1", moot_once_master_carries_it: bool = True) -> tuple[str, str]:
    """(ref, text) of the lint at RULE4_R1_PR_HEAD (or another round head of this PR), with the same skip / fail policy as
    _require_previous_head_lint. `moot_once_master_carries_it=False` is for a check that stays true after the merge (r7 sweep: nothing the
    pre-change master refuses may pass), which must not skip when master already carries this lint."""
    base = _baseline_lint_source()
    if moot_once_master_carries_it and base is not None and base[1].replace("\r\n", "\n") == LINT_PS1.read_text(encoding="utf-8").replace("\r\n", "\n"):
        raise unittest.SkipTest(f"{base[0]} already carries this lint; the {label} head is no longer a baseline")
    done = subprocess.run(["git", "-C", str(ROOT), "show", f"{head}:{LINT_REL}"], capture_output=True, timeout=60, env=_git_env())
    if done.returncode == 0 and done.stdout:
        return head[:8], done.stdout.decode("utf-8")
    message = f"{label} PR head {head[:8]} is not in this clone; the RED proof of the next round needs the PR history"
    if os.environ.get("GITHUB_ACTIONS") == "true":
        raise AssertionError(message + " -- the hygiene jobs check out with fetch-depth: 0, so a missing commit is a broken checkout")
    raise unittest.SkipTest(message)


def _psq(path: object) -> str:
    """A path as a PowerShell single-quoted literal (an apostrophe in the path is doubled, never ends the string)."""
    return "'" + str(path).replace("'", "''") + "'"


def _write_probe(path: Path, body: str) -> None:
    # utf-8-sig, not ascii: a path with a non-ASCII character must reach pwsh intact instead of failing at write time.
    path.write_text(body, encoding="utf-8-sig")


BATCH_SHARDS = 6

# CI-LINTDIFF-PIN-HOSTED-COST-1 (CoS #472 ask 6228350481). A hosted windows shard has a 40 min job cap and runs many other tests, so a
# corpus probe that outlives its share cancels the WHOLE job (the 1500 s bound did, on run 38967884804: PRs #465, #467, #472 re-ran or
# staled). LINT_PROBE_BOUND_SEC is one wall-clock budget for everything a corpus evaluation starts (all lints and shards run
# concurrently, so it is also the longest any one probe may take): past it the test FAILS typed, naming the probe and the elapsed time.
# 600 s is the ceiling the card allows and leaves the rest of the shard's budget to the other tests; the evaluation costs about 1 CPU-minute per
# 3k rows a lint, so a healthy host is well inside it and only a starved one fails (by name, in one test, not as a cancelled job).
LINT_PROBE_BOUND_SEC = 600

# Every pwsh this module starts for the lint probes is noted here (see _popen_pwsh / _run_pwsh), so the differential class can pin its own count.
_PWSH_SPAWNS: list[str] = []
# Verdicts are a pure function of (lint text, corpus), so a lint already evaluated over a corpus is not evaluated again. The key is the lint's
# git blob id plus a digest of the corpus; a miss is computed in-test by _corpus_counts (nothing is committed, so nothing can go stale).
# A failed evaluation is cached as its error too, so the next test of the class fails at once instead of waiting out another bound.
_COUNT_CACHE: dict = {}
_WORD_LIST_CACHE: dict = {}


def _popen_pwsh(probe: Path, counted: bool = True) -> "subprocess.Popen":
    """The one place a pwsh lint probe is started in the background; counted in _PWSH_SPAWNS unless `counted` is False (the re-probe of a start fault in
    _collect_counts: the witnesses count LOGICAL probes, and a recovered re-run must not read as an extra one -- adversary r1 A3)."""
    if counted:
        _PWSH_SPAWNS.append(probe.name)
    return _spawn_watched([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)])


def _spawn_watched(argv: list, encoding: "str | None" = None) -> "subprocess.Popen":
    """Start `argv` with piped output and keep what is needed to say, later, whether it PROVABLY outlived the start-up window (see _probe_lasted).

    CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1: the shards are collected one after another, so collecting late must not make an early crash look late.
    r4 (sol r3 blocker, adversary passes 8 and 9): no thread of this process can be trusted to be scheduled on time, so a lifetime is never READ OFF a clock
    that a thread reads; it is PROVEN by a witness. `ended_at` is when the exit watcher OBSERVED the exit (late when the watcher is; the deadline checks ask when a
    result became available, which is exactly that). `window_proof` is True only when a timer thread, scheduled for LINT_PROBE_START_WINDOW_SEC after the
    process existed, found the process still running at or after that instant: a death inside the window can never produce it, however late any thread wakes,
    and a death after it always does when the timer is on time. A proof that is missing is an UNKNOWN life, which is never taken to be a long one."""
    launched = time.monotonic()  # taken BEFORE the process exists (pass-3 A2): a parent stalled inside Popen() must not shorten the child's measured life
    proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **({"encoding": encoding} if encoding else {}))
    try:  # r5 pass 12 A2: from here to the return the caller does not own the child yet, so an interrupt (KeyboardInterrupt/SystemExit is not an Exception) must not strand it
        proc.started_at = launched  # read by _collect_counts for its typed timeout message and by _probe_lasted
        proc.ended_at = None
        proc.window_proof = None
        proc.window_timer = None
        proc.exit_watch = None
        proc.pid_handle = None
        proc.pid_handle = _open_pidfd(proc)  # r5 pass 11 A1: taken before any thread can reap, so it is bound to this very process (None where unsupported)
        try:  # adversary r1 A2: the clock is advisory, so a thread that cannot start must never strand the child the caller is about to own
            not_before = time.monotonic() + LINT_PROBE_START_WINDOW_SEC  # the process exists by now, so running at this instant means it lived the whole window
            timer = threading.Timer(LINT_PROBE_START_WINDOW_SEC, _witness_window, args=(proc, not_before))
            timer.daemon = True
            proc.window_timer = timer
            watcher = threading.Thread(target=_note_exit, args=(proc,), daemon=True)
            watcher.start()
            proc.exit_watch = watcher
            timer.start()
        except Exception:  # noqa: BLE001 - e.g. RuntimeError("can't start new thread"); the probe is then judged unproven and as ending when it is collected
            pass
    except BaseException:
        timer = getattr(proc, "window_timer", None)
        if timer is not None:
            timer.cancel()
        _kill(proc)  # r6: signal through the handle first; the descriptor is released only after (a closed handle can no longer name the child)
        _release_pid_handle(proc)
        raise
    return proc


_REAL_POPEN = subprocess.Popen  # captured at import: a test that swaps subprocess.Popen for a scripted child must not get a real pidfd for a made-up PID


def _pidfd_exited(fd: int) -> bool:
    """Seam (tests replace it): whether the process a pidfd names has exited -- a pidfd is readable exactly then. It names ONE process for life, so it needs neither
    Popen's reaping lock nor the PID."""
    import select
    poller = select.poll()
    poller.register(fd, select.POLLIN)
    return bool(poller.poll(0))


def _close_pidfd(fd: int) -> None:
    """Seam (tests replace it)."""
    os.close(fd)


def _dup_pidfd(fd: int) -> int:
    """Seam (tests replace it): a private duplicate of a pidfd (it names the same process), for a wait that must not hold the handle's lock."""
    return os.dup(fd)


_PIDFD_POLL_SEC = 0.05  # r7: how often a pidfd is polled where it cannot be waited on (kernel without waitid(P_PIDFD), no descriptor left for a duplicate)


def _pidfd_send_kill(fd: int) -> None:
    """Seam (tests replace it): SIGKILL the one process a pidfd names (signal.pidfd_send_signal; Python 3.9+, Linux 5.1+). ProcessLookupError (ESRCH) means that
    process has already exited -- it is never redirected to another process, whatever has happened to its PID."""
    signal.pidfd_send_signal(fd, signal.SIGKILL)


class _PidHandle:
    """r5 (adversary A1, second form): a handle on the ORIGINAL child that PID recycling cannot redirect. Linux pidfd_open(), taken right after Popen() returns, when
    nobody has reaped yet (only this module's own watcher or collector ever will, and neither has the Popen yet), so the PID is certainly the child's. Unlike a
    PID or Popen.returncode it needs no reap to be recorded before it answers: the descriptor reports the exit of that one process, however late any thread that
    reaped it is. `running()` is False once the handle is closed. Thread-safe.

    r6: the same descriptor is how the child is SIGNALLED (`kill()`), because a signal by PID number can land on whatever process holds the number once the original
    is reaped. Only the exit watcher closes the handle in normal operation (after the child is reaped and its status recorded); the window timer only reads it, so a
    child that is still alive always still has an open handle. `_PidHandle(None)` is a handle that could not be opened (pidfd_open failed on a supported kernel,
    e.g. EMFILE): it answers 'not running', so an unknown life is never taken for a proven long one, and it cannot signal (`kill()` says so).

    The handle is the ONE owner of its descriptor (pass 15 A2): it is built empty and `adopt()`s the descriptor, so an interrupt anywhere leaves either no descriptor
    to release or exactly one owner that releases it once."""

    def __init__(self, fd: "int | None" = None):
        self._lock = threading.Lock()
        self._fd = fd
        self.opened = fd is not None  # r7: a descriptor was held at some point (False: pidfd_open failed, so there is no pidfd to wait on)

    def adopt(self, fd: int) -> None:
        with self._lock:
            self._fd = fd
            self.opened = True

    def running(self) -> bool:
        with self._lock:
            return self._fd is not None and not _pidfd_exited(self._fd)

    def wait_exited(self) -> None:
        """r7 (R6-W1): block until the ONE process this handle names has exited, WITHOUT reaping it, and never by PID. The wait is a WEXITED | WNOWAIT
        waitid(P_PIDFD) on a private duplicate taken under the lock (the lock is not held while blocking, so kill() is never held up, and a close() of the handle
        meanwhile cannot hand the number to another file under the wait). ECHILD means the process was already reaped by its owner: it has exited, seen now.
        Where the kernel has pidfd_open but not waitid(P_PIDFD) (Linux 5.3: EINVAL), where no duplicate can be made (EMFILE), or once the handle is closed, the
        same descriptor is polled instead (a pidfd is readable exactly when its process has exited; a closed handle answers 'not running')."""
        with self._lock:
            try:
                fd = _dup_pidfd(self._fd) if self._fd is not None else None
            except OSError:
                fd = None
        if fd is not None:
            try:
                os.waitid(os.P_PIDFD, fd, os.WEXITED | os.WNOWAIT)
                return
            except ChildProcessError:
                return
            except (OSError, AttributeError):  # EINVAL (no waitid(P_PIDFD)), or no os.P_PIDFD in this Python: polled below
                pass
            finally:
                try:
                    _close_pidfd(fd)
                except OSError:
                    pass
        while self.running():
            time.sleep(_PIDFD_POLL_SEC)

    def kill(self) -> bool:
        """SIGKILL the original child through the descriptor. True when this settled the matter: the signal was delivered, or the child had already exited (ESRCH:
        nothing to signal, and nothing is ever sent to another process). False when the handle is closed or was never open, and ALSO when the kernel refused the
        signal (r6 pass 14 A2: a refusal is not a verdict, the child may still be alive), so the caller falls back to Popen's own poll()/kill(). The descriptor is
        used under the lock, so it cannot be closed (and its number reused) in the middle."""
        with self._lock:
            if self._fd is None:
                return False
            try:
                _pidfd_send_kill(self._fd)
            except ProcessLookupError:
                pass  # already exited: the child is gone, nothing to signal
            except OSError:
                return False  # refused: not settled
            return True

    def close(self) -> None:
        with self._lock:
            fd, self._fd = self._fd, None
            if fd is not None:
                try:
                    _close_pidfd(fd)
                except OSError:
                    pass

    def __del__(self):
        try:
            self.close()
        except Exception:  # noqa: BLE001 - interpreter shutdown
            pass


def _open_pidfd(proc: "subprocess.Popen") -> "_PidHandle | None":
    """Seam (tests replace it): a _PidHandle on a real Popen child where the kernel offers pidfd_open (Linux 5.3+, Python 3.9+), else None (the caller falls back to
    Popen's own record, see _child_is_running). Never raises: the clock is advisory.

    r6 (sol r5 blocker): a platform that HAS pidfd_open but whose call failed (EMFILE, ENOMEM, a seccomp refusal) is not 'no pidfd': falling back to the
    returncode/peek logic there would trust a PID that may have been recycled. It returns an unopened handle instead, which proves nothing (see _PidHandle)."""
    try:
        if isinstance(proc, _REAL_POPEN) and hasattr(os, "pidfd_open") and isinstance(getattr(proc, "pid", None), int):
            handle = _PidHandle()  # empty: it holds no descriptor yet, so nothing can leak while it is built
            try:
                handle.adopt(os.pidfd_open(proc.pid))  # from here on the handle is the only owner, and closes the descriptor once, whenever it is dropped
            except Exception:  # noqa: BLE001 - the handle stays unopened: it proves nothing and cannot signal
                pass
            return handle
    except Exception:  # noqa: BLE001
        pass
    return None


def _child_is_running(proc: "subprocess.Popen") -> bool:
    """Whether `proc` is running RIGHT NOW, without Popen's reaping lock. POSIX: a non-reaping waitid peek (a Popen.poll() answers None while another thread holds
    the lock, i.e. also for a child that thread has already reaped -- adversary pass 9 A2); an already reaped child is ChildProcessError, i.e. not running.
    Elsewhere (Windows has no reaping lock) poll(). Anything unreadable is "not running": an unknown life is not a long one.

    r5 (adversary A1): a bare PID names whatever process holds it NOW, and the moment the original child is reaped its PID can be handed to a new child of the same
    parent, which a peek would then call "running". So the answer is bound to the ORIGINAL child through the Popen object's own record: once `returncode` is set the
    child was reaped (by its watcher or by the collector), its PID is no evidence of anything, and it is not running. That record is read before the peek AND after
    it, so a reap that lands while the peek is in flight is not taken for a proof.

    r5 pass 11 (A1, second form): that record is not enough on its own, because a reaper that has reaped but not yet recorded the status (descheduled between
    waitpid() and `returncode = ...`) leaves returncode None while the PID is already recycled. Where the kernel has pidfd_open the child is therefore watched through
    a pidfd taken at launch (`pid_handle`, see _PidHandle), which names that one process and answers for it whatever any thread has or has not recorded. Only where
    there is no pidfd (macOS, an old Linux kernel) does the returncode/peek logic above stand alone, and its residual -- a PID recycled AND peeked inside the few
    bytecodes between a reaper's waitpid() and its recording the status -- is the one that remains; Windows has no recycling to fear (Popen holds a process handle)."""
    pid = getattr(proc, "pid", None)
    try:
        handle = getattr(proc, "pid_handle", None)
        if handle is not None:
            return handle.running()
        if getattr(proc, "returncode", None) is not None:
            return False
        if hasattr(os, "waitid") and isinstance(pid, int):
            running = os.waitid(os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT) is None
            return running and getattr(proc, "returncode", None) is None
        return proc.poll() is None
    except Exception:  # noqa: BLE001 - ChildProcessError (reaped) and anything else
        return False


def _witness_window(proc: "subprocess.Popen", not_before: float) -> None:
    """The timer body of _spawn_watched: record on `proc` whether it was still running at an instant at or after `not_before` (see there)."""
    try:
        if time.monotonic() >= not_before and _child_is_running(proc):
            proc.window_proof = True
    except Exception:  # noqa: BLE001 - advisory; no proof is the safe answer
        pass
    # r6: the handle is NOT closed here. A child that outlived the window is still alive and may still need to be signalled through it (see _kill); the exit
    # watcher closes it once the child is reaped and its status recorded.


def _release_pid_handle(proc: "subprocess.Popen") -> None:
    handle = getattr(proc, "pid_handle", None)
    if handle is not None:
        handle.close()


def _wait_without_reaping(proc: "subprocess.Popen") -> bool:
    """r6 (adversary passes 14-15 A1): block until the child exits WITHOUT reaping it, and say True; False when the child's exit is already RECORDED or the platform
    has no waitid (macOS, Windows), and the caller waits the ordinary way (Popen.wait(), which answers a recorded exit from the record).

    Why: _kill falls back to Popen's poll()/kill(), which signal by PID number, whenever the pidfd cannot settle the matter (none on this platform, none opened, a
    refused or unimplemented pidfd_send_signal). That is safe exactly as long as nobody but the owner reaps the child: an exited, unreaped child is a zombie that keeps
    its PID reserved, and the owner (communicate/poll/_kill) reaps in the thread that also decides to signal. The exit watcher is the only other party that would
    reap, so it observes the exit with a WNOWAIT waitid instead. Where there is no waitid the Windows/no-pidfd residual stands (Windows holds a process handle, so
    Popen's signal cannot be redirected there; macOS keeps the documented pass-12 A1 residual).

    r7 (R6-W1, Dot): a PID names whatever process holds it NOW. Once the original's exit is recorded its PID may already belong to another child of this parent,
    and a wait on that number would credit the original with the other child's exit (a late `ended_at`, a handle held until then). So (a) a recorded exit is
    never waited for again -- no waitid at all; (b) where a pidfd is held the wait is on the pidfd (_PidHandle.wait_exited), never on the PID; (c) the bare-PID
    WNOWAIT wait is only the no-pidfd fallback (none on this platform, or pidfd_open failed), and its residual is the one already documented: the owner reaps
    and the PID is handed to another child between the check below and the waitid. No form ever reaps, and none calls Popen.wait(): ECHILD (already reaped by
    the owner) is an exit seen now."""
    if getattr(proc, "returncode", None) is not None:
        return False  # (a) recorded: the PID is no evidence of anything any more
    pid = getattr(proc, "pid", None)
    if not hasattr(os, "waitid") or not isinstance(pid, int):
        return False
    handle = getattr(proc, "pid_handle", None)
    if handle is not None and getattr(handle, "opened", False) is True:
        handle.wait_exited()  # (b)
        return True
    try:
        os.waitid(os.P_PID, pid, os.WEXITED | os.WNOWAIT)  # (c)
    except ChildProcessError:  # the owner already reaped it: it has exited, seen now
        pass
    return True


def _note_exit(proc: "subprocess.Popen") -> None:
    """Record, on `proc`, the time.monotonic() instant this daemon thread (started by _spawn_watched) OBSERVED its process end, and stop the window timer
    then: a process that ended before the timer is due cannot be proven to have outlived the window."""
    try:
        if not _wait_without_reaping(proc):
            proc.wait()
        proc.ended_at = time.monotonic()
        timer = getattr(proc, "window_timer", None)
        if timer is not None and proc.ended_at < getattr(timer, "interval", 0) + proc.started_at:
            timer.cancel()
    except Exception:  # noqa: BLE001 - the clock is advisory; a failed wait leaves ended_at None, and a life nobody proved is never taken to be long
        pass
    finally:
        _release_pid_handle(proc)  # the child is gone (or its wait failed): a closed handle answers "not running"


def _pwsh_argv(probe: Path) -> "list[str | None]":
    return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)]


def _run_pwsh_witnessed(probe: Path, timeout: float, encoding: "str | None" = None) -> "subprocess.CompletedProcess":
    """subprocess.run for the foreground start-fault retry (_run_retrying_start_fault): the same CompletedProcess, plus `known_life` -- what _probe_lasted says of the
    child -- so that the retry is judged on the child's evidence and not on how long this parent took to come back (adversary pass 9 A3). Not entered in
    _PWSH_SPAWNS (the caller counts the logical probe). A timeout kills the child and raises TimeoutExpired, as subprocess.run does."""
    proc = _spawn_watched(_pwsh_argv(probe), encoding)
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired as late:
        _kill(proc)
        raise subprocess.TimeoutExpired(late.cmd, late.timeout) from None
    except BaseException:
        _kill(proc)
        raise
    done = subprocess.CompletedProcess(proc.args, proc.returncode, stdout=out, stderr=err)
    done.known_life = _probe_lasted(proc)
    return done


def _run_pwsh(probe: Path, timeout: float, encoding: "str | None" = None) -> "subprocess.CompletedProcess":
    """The one place a pwsh lint probe is run in the foreground; counted in _PWSH_SPAWNS."""
    _PWSH_SPAWNS.append(probe.name)
    return subprocess.run(_pwsh_argv(probe), capture_output=True, text=True, encoding=encoding, timeout=timeout)


def _lint_blob_id(lint: Path) -> str:
    """The git blob id of the lint as it will be read (line endings normalised to LF, as the baseline-equals-candidate checks already do)."""
    data = lint.read_bytes().replace(b"\r\n", b"\n")
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def _lint_finding_counts(lint: Path, texts: list[str], work: Path, tag: str) -> "subprocess.Popen":
    """Start ONE pwsh that dot-sources `lint` and counts the findings of every text (one sentence per line). Returns the Popen."""
    src = work / f"{tag}-in.txt"
    src.write_text("\n".join(texts) + "\n", encoding="utf-8")
    probe = work / f"{tag}-probe.ps1"
    _write_probe(
        probe,
        ". " + _psq(lint) + "\n"
        "$out = New-Object System.Collections.Generic.List[int]\n"
        "foreach ($l in [System.IO.File]::ReadAllLines(" + _psq(src) + ")) { $out.Add(@(Get-LocalPlaybackPromptFindings -Text $l).Count) }\n"
        "ConvertTo-Json -InputObject @($out.ToArray()) -Compress\n",
    )
    return _popen_pwsh(probe)


def _lint_word_lists(lint: Path, work: Path) -> dict[str, list[str]]:
    """The closed word lists the lint's exemptions depend on, read from the lint itself (Get-LocalPlaybackLintWordLists).
    One pwsh per distinct lint text (cached by blob id); each caller gets its own copy of the lists."""
    blob = _lint_blob_id(lint)
    if blob not in _WORD_LIST_CACHE:
        probe = work / "lists-probe.ps1"
        _write_probe(probe, ". " + _psq(lint) + "\nConvertTo-Json -InputObject (Get-LocalPlaybackLintWordLists) -Compress -Depth 4\n")
        def run_counted() -> "subprocess.CompletedProcess":
            _PWSH_SPAWNS.append(probe.name)  # the same logical-probe count _run_pwsh keeps
            return _run_pwsh_witnessed(probe, 120)
        done = _run_retrying_start_fault(run_counted, probe.name)  # CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1
        if done.returncode != 0 or not done.stdout.strip():
            raise AssertionError(f"the lint exposes no word lists (Get-LocalPlaybackLintWordLists): {(done.stderr or done.stdout).strip()[:300]}")
        _WORD_LIST_CACHE[blob] = {k: [str(x) for x in v] for k, v in json.loads(done.stdout.strip()).items()}
    return {k: list(v) for k, v in _WORD_LIST_CACHE[blob].items()}


def _start_json_counts(lint: Path, texts: list[str], work: Path, tag: str) -> "subprocess.Popen":
    """Start ONE pwsh that counts the findings of every text under `lint`, the texts passed as a JSON array so a text may hold line breaks."""
    src = work / f"{tag}-in.json"
    src.write_text(json.dumps(texts), encoding="utf-8")
    probe = work / f"{tag}-probe.ps1"
    _write_probe(
        probe,
        ". " + _psq(lint) + "\n"
        "$texts = @(ConvertFrom-Json -InputObject ([System.IO.File]::ReadAllText(" + _psq(src) + ")))\n"
        "$out = New-Object System.Collections.Generic.List[int]\n"
        "foreach ($t in $texts) { $out.Add(@(Get-LocalPlaybackPromptFindings -Text ([string]$t)).Count) }\n"
        "ConvertTo-Json -InputObject @($out.ToArray()) -Compress\n",
    )
    return _popen_pwsh(probe)  # counted in _PWSH_SPAWNS


def _shard_chunks(texts: list[str], rows_per_shard: int) -> list[list[str]]:
    """`texts` cut into up to BATCH_SHARDS chunks of about equal size, one chunk per `rows_per_shard` rows (at least one chunk)."""
    count = max(1, min(BATCH_SHARDS, len(texts) // rows_per_shard))
    size = -(-len(texts) // count) if texts else 0
    return [texts[i:i + size] for i in range(0, len(texts), size)] if size else [texts]


def _start_shards(lint: Path, texts: list[str], work: Path, tag: str, shards: list) -> None:
    """Start the pwsh shards of one lint over `texts` (a text per line), appending (Popen, chunk) to `shards` as each starts (the caller
    owns cleanup). Up to BATCH_SHARDS processes: the member corpus is ~32k rows at ~17 ms a row, which one process cannot finish inside a
    600 s foreground call (r12)."""
    for n, chunk in enumerate(_shard_chunks(texts, 500)):
        shards.append((_lint_finding_counts(lint, chunk, work, f"{tag}-s{n}"), chunk))


# r7 (Iverson I-iv2): the texts that hold a line break go through the JSON array probe, and they are cut into shards the same way as the
# plain ones. Measured at r7: the multi-line catalogue is 34 texts (30 + 4 line-break rows) and the differential corpus holds none, so one
# pwsh takes 0.9 s and the unsharded path was no tail; the split only starts at 200 texts (a shard per 100, a row here is a whole block that
# the head and tail grammars read), so today it changes nothing and a catalogue that grows past that bound no longer queues in one process.
MULTI_ROWS_PER_SHARD = 100


def _start_json_shards(lint: Path, texts: list[str], work: Path, tag: str, shards: list) -> None:
    """Start the pwsh shards of one lint over `texts` that may hold line breaks (JSON array probe), appending (Popen, chunk) to `shards`."""
    for n, chunk in enumerate(_shard_chunks(texts, MULTI_ROWS_PER_SHARD)):
        shards.append((_start_json_counts(lint, chunk, work, f"{tag}-s{n}"), chunk))


# NA2-RULE4-PER-LAUNCHER-SCOPE-1 r3: the finding count of a text is a pure function of (the lint's bytes, the text), so it is computed at
# most once per module run. The catalogue tests, the list-member setUp, the differential pins and the r1-head RED proof all ask for the
# same (lint, text) pairs; before r3 each asked its own pwsh (the candidate lint alone ran the whole ~34k-row corpus three times).
# The cache relies on Get-LocalPlaybackPromptFindings staying location- and env-independent: its verdict may depend only on the lint's
# bytes and the text, never on the working directory, an environment variable, the clock or the host. A lint change that reads any of
# those must key the cache on it too (or drop the cache).
_VERDICTS: dict[tuple[str, str], int] = {}


def _lint_digest(lint: Path) -> str:
    """Identity of a lint copy: its bytes with CRLF folded to LF (the same equivalence the 'master already carries this lint' checks use)."""
    return hashlib.sha256(Path(lint).read_bytes().replace(b"\r\n", b"\n")).hexdigest()


def _prefetch_counts(work: Path, jobs: list[tuple[Path, list[str], str]]) -> None:
    """Fill _VERDICTS for every (lint, texts, tag) job, running only the (lint bytes, text) pairs not computed yet. Every job's pwsh
    processes run at the same time and are joined here. A text without a line break goes through the line-per-text shards; a text
    with one (or an empty text) goes through the JSON array probe. All of them run inside ONE LINT_PROBE_BOUND_SEC budget (a probe still
    running at the deadline fails the test typed, naming the probe and the elapsed time), never a fresh bound per probe."""
    pending: list[tuple[str, list]] = []  # (lint digest, [(Popen, texts)])
    queued: set[tuple[str, str]] = set()
    deadline = time.monotonic() + LINT_PROBE_BOUND_SEC
    try:
        for lint, texts, tag in jobs:
            digest = _lint_digest(lint)
            missing = [t for t in dict.fromkeys(texts) if (digest, t) not in _VERDICTS and (digest, t) not in queued]
            queued.update((digest, t) for t in missing)
            plain = [t for t in missing if t and "\n" not in t and "\r" not in t]
            multi = [t for t in missing if not (t and "\n" not in t and "\r" not in t)]
            if plain:
                shards: list = []
                pending.append((digest, shards))
                _start_shards(lint, plain, work, f"{tag}-p", shards)
            if multi:
                procs: list = []
                pending.append((digest, procs))
                _start_json_shards(lint, multi, work, f"{tag}-m", procs)
        for digest, shards in pending:
            for proc, chunk in shards:
                for text, count in zip(chunk, _collect_counts(proc, len(chunk), deadline)):
                    _VERDICTS[(digest, text)] = count
    finally:
        for _, shards in pending:
            for proc, _ in shards:
                _kill(proc)


def _verdicts(lint: Path, texts: list[str]) -> list[int]:
    """The finding count of every text under `lint`; _prefetch_counts must have run for it."""
    digest = _lint_digest(lint)
    return [_VERDICTS[(digest, t)] for t in texts]


def _json_counts(lint: Path, texts: list[str], work: Path, tag: str) -> list[int]:
    """Finding count of every text under `lint`; a text may hold line breaks. Computed once per (lint bytes, text) per module run."""
    _prefetch_counts(work, [(lint, texts, tag)])
    return _verdicts(lint, texts)


def _batch_counts(lint: Path, texts: list[str], work: Path, tag: str) -> list[int]:
    """Finding count of every text under `lint`, sharded over up to BATCH_SHARDS pwsh processes (see _start_shards)."""
    return _json_counts(lint, texts, work, tag)


def _collect_shards(shards: list, deadline: float | None = None) -> list[int]:
    counts: list[int] = []
    if deadline is None:  # one budget for all shards of the call, not a fresh bound per shard
        deadline = time.monotonic() + LINT_PROBE_BOUND_SEC
    for proc, chunk in shards:
        counts.extend(_collect_counts(proc, len(chunk), deadline))
    return counts


def _corpus_counts(lints: list[Path], texts: list[str], work: Path, tag: str) -> list[list[int]]:
    """Finding count of every text under each lint of `lints` (same order). Each DISTINCT lint text (git blob id) is evaluated once per
    corpus per process -- the baseline test, the previous-head test and the identical-baseline test all share the candidate's verdicts,
    and a baseline equal to the candidate costs nothing -- and every distinct lint starts at once, as BATCH_SHARDS pwsh shards. All of
    them run inside ONE LINT_PROBE_BOUND_SEC budget. No row is skipped: every distinct lint is evaluated over every text."""
    digest = hashlib.sha1(json.dumps(texts).encode("utf-8")).hexdigest()
    keys = [(_lint_blob_id(lint), digest) for lint in lints]
    started: dict = {}
    deadline = time.monotonic() + LINT_PROBE_BOUND_SEC
    try:
        for n, (lint, key) in enumerate(zip(lints, keys)):
            if key not in _COUNT_CACHE and key not in started:
                started[key] = []
                _start_shards(lint, texts, work, f"{tag}{n}", started[key])
        for key, shards in started.items():
            try:
                _COUNT_CACHE[key] = _collect_shards(shards, deadline)
            except AssertionError as err:
                _COUNT_CACHE[key] = err
    finally:
        for shards in started.values():
            for proc, _ in shards:
                _kill(proc)
    verdicts = [_COUNT_CACHE[key] for key in keys]
    for verdict in verdicts:
        if isinstance(verdict, AssertionError):
            raise AssertionError(str(verdict))
    return verdicts


def _kill(proc: "subprocess.Popen") -> None:
    """Stop a probe that is still running and reap it (no orphaned pwsh after a timeout or an earlier failure).

    r6 (adversary pass 13 A1, sol r5 blocker): the ORIGINAL child is signalled, never a PID number. Popen.kill() signals by number once poll() says None, and with the
    exit watcher in the picture poll() says None for a child that the watcher has reaped but not yet recorded -- whose number may already belong to another process.
    So: where the child has a pidfd (Linux), the signal goes through it (ESRCH = already exited: nothing is signalled); on Windows Popen holds the process handle, so
    poll()/kill() already name the original process. A closed or absent handle on a child whose exit is not recorded falls back to Popen's own poll()/kill():
    the watcher closes the handle only after it has recorded the exit, so that case is a live child (or a platform without pidfd) that must still be cleaned up."""
    handle = getattr(proc, "pid_handle", None)
    if handle is None or not handle.kill():
        if proc.poll() is None:
            proc.kill()
    try:
        proc.communicate(timeout=30)
    except Exception:  # noqa: BLE001 - best effort cleanup only
        pass


class LintProbeStartFault(AssertionError):
    """CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1: the pwsh child of a lint probe died of an interpreter start fault (see _is_start_crash) before it
    printed any lint result, on every attempt it was given. This is the runner's fault, not a lint verdict: the message names it as such, with
    the return code, the time it lasted and the stderr of each attempt. An AssertionError so every caller that already catches one keeps working."""

    def __init__(self, message: str, kind: str = "pwsh start-up crash", detail: str = ""):
        super().__init__(message)
        self.kind = kind  # what the first stderr line says it was (see _start_fault_kind)
        self.detail = detail  # "rc=<n> after <s> s: <stderr>" of the attempt that raised this


def _probe_lasted(proc: "subprocess.Popen") -> float:
    """Seconds the probe's process is KNOWN to have lived, which is what the start-up classifier asks ("did it provably outlive the window?").
    r4 (sol r3 blocker, adversary passes 8-9): for a probe started by _spawn_watched the answer is a PROOF, not a reading. When the window timer found the
    process still running at or after the end of the window (`window_proof`), it outlived the window and the answer is how long the watcher saw it live (at
    least the window). Otherwise its life is unproven and the answer is the watcher's observation clipped to just inside the window: a watcher that woke seconds
    late would otherwise turn a child that died at 0.9 s into one that "lived 6 s", and the one recognized-start-fault retry would be refused. An unknown life
    is not a long life. A probe with no `window_proof` attribute at all (a scripted child that carries its exact end) is judged by `ended_at`, else by the time
    of this call. Infinity when the START was not recorded (an unknown duration is never taken to be inside the start-up window)."""
    started = getattr(proc, "started_at", None)
    if not isinstance(started, (int, float)):
        return float("inf")
    watcher = getattr(proc, "exit_watch", None)
    if isinstance(watcher, threading.Thread):
        watcher.join(timeout=1)
    ended = getattr(proc, "ended_at", None)
    if hasattr(proc, "window_proof"):
        observed = max(0.0, ended - started) if isinstance(ended, (int, float)) else 0.0
        if proc.window_proof is True:
            return max(float(LINT_PROBE_START_WINDOW_SEC), observed)
        return min(observed, LINT_PROBE_START_WINDOW_SEC * 0.999)
    return max(0.0, (ended if isinstance(ended, (int, float)) else time.monotonic()) - started)


def _run_retrying_start_fault(run, name: str) -> "subprocess.CompletedProcess":
    """The foreground twin of _collect_counts' re-probe: call `run()` (it returns a CompletedProcess); if the pwsh start-faulted (_is_start_crash, measured
    around the call) call it ONCE more. Two start faults raise a LintProbeStartFault naming both; anything else is returned as it came, so the
    caller's own return-code check still fails a genuine lint error exactly as before. A TimeoutExpired from `run` propagates and is not retried."""
    details = []
    spawned = len(_PWSH_SPAWNS)
    for attempt in (1, 2):
        began = time.monotonic()
        try:
            done = run()
        finally:  # r4 (r3 advisory A1): a re-run that RAISES (a TimeoutExpired propagates) has been entered in _PWSH_SPAWNS all the same
            if attempt == 2 and len(_PWSH_SPAWNS) > spawned + 1 and name in _PWSH_SPAWNS[spawned + 1:]:
                # pass-3 A3 / Dot item 3: _PWSH_SPAWNS counts LOGICAL probes (what the differential witnesses and the 28-probe ceiling are written in); this
                # re-run is a second PHYSICAL launch of the same logical probe, so its extra entry is dropped. Physical launches are not recorded anywhere.
                del _PWSH_SPAWNS[len(_PWSH_SPAWNS) - 1 - _PWSH_SPAWNS[::-1].index(name)]
        known = getattr(done, "known_life", None)  # r4 adversary A3: the child's own evidence (_run_pwsh_witnessed), not how long this parent took to return
        lasted = known if isinstance(known, (int, float)) else time.monotonic() - began
        if done.returncode == 0 or not _is_start_crash(done, lasted):
            return done
        details.append(f"attempt {attempt}: rc={done.returncode} after {lasted:.1f} s: {(done.stderr or '').strip() or '<no stderr>'}")
        if attempt == 1:
            print(f"[{name}] interpreter start fault ({details[0].splitlines()[0]}): running the probe once more", file=sys.stderr)
    kind = _start_fault_kind(done.stderr)
    raise LintProbeStartFault(f"lint probe start fault: {kind} in {name}, on both attempts; {'; '.join(details)}", kind, details[-1])


def _communicate_retrying_start_fault(proc: "subprocess.Popen", deadline: "float | None" = None, before_collect=None, popen=None) -> tuple:
    """CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1 r2 (Dot item 1): the recovery for a test that starts a REAL pwsh with _popen_pwsh and reads its stdout itself
    (the clock probes), instead of going through _collect_counts. It collects `proc`; if the child died of a recognized start fault (_is_start_crash, judged on the
    exit clock exactly as _collect_counts_once does) it starts the SAME probe file once more with `popen` (default: _popen_pwsh, uncounted, so it stays one
    LOGICAL probe) and collects that. Returns (the proc that stands, its stdout, its stderr), so the caller can still assert on that child's own watcher. Two
    start faults raise a LintProbeStartFault naming both; any other result, including a plain non-zero exit, is returned as it came and is never re-run, and a
    timeout is a typed AssertionError that is never re-run. `deadline` is one time.monotonic() instant for both attempts (default LINT_PROBE_BOUND_SEC from now);
    a re-launch needs budget left. `before_collect(proc)` runs before each attempt is read (a test uses it to collect late)."""
    if deadline is None:
        deadline = time.monotonic() + LINT_PROBE_BOUND_SEC
    probe = Path(str(proc.args[-1]))
    relaunch = popen or (lambda path: _popen_pwsh(path, counted=False))
    details: list = []
    for attempt in (1, 2):
        try:  # r2 adversary A3: whatever raises while the re-launch is being collected, it must not be left running (the caller only knows the first child)
            if before_collect is not None:
                before_collect(proc)
            remaining = deadline - time.monotonic()
            try:
                out, err = proc.communicate(timeout=max(1.0, remaining) if proc.poll() is not None else max(0.0, remaining))
            except subprocess.TimeoutExpired:
                _kill(proc)
                raise AssertionError(f"lint probe {probe.name} did not finish inside its budget (bound {LINT_PROBE_BOUND_SEC} s)") from None
            lasted = _probe_lasted(proc)
            done = subprocess.CompletedProcess(proc.args, proc.returncode, stdout=out, stderr=err)
            if proc.returncode == 0 or not _is_start_crash(done, lasted):
                if attempt == 2:  # r2 adversary A2: as in _collect_counts, the re-launch's recorded end (else the clock at collection) must be inside the deadline; no grace
                    ended = getattr(proc, "ended_at", None)
                    over = ended - deadline if isinstance(ended, (int, float)) else time.monotonic() - deadline
                    if over > 0:
                        raise AssertionError(f"lint probe {probe.name}: the one re-run finished {over:.1f} s after the shared deadline, so its result is not accepted; "
                                             f"attempt 1 was a start fault: {_start_fault_kind(details[0])}; {details[0]}")
                return proc, out, err
            details.append(f"attempt {attempt}: rc={proc.returncode} after {lasted:.1f} s: {(err or '').strip() or '<no stderr>'}")
            if attempt == 1:
                kind = _start_fault_kind(err)
                if deadline - time.monotonic() <= 0:
                    raise LintProbeStartFault(f"lint probe start fault: {kind} in {probe.name}; no budget left for the one re-run; {details[0]}", kind, details[0])
                print(f"[{probe.name}] interpreter start fault ({details[0].splitlines()[0]}): running the probe once more", file=sys.stderr)
                if deadline - time.monotonic() <= 0:  # r2 adversary A1: announcing the re-launch took time too; the launch must still be inside the shared deadline
                    raise LintProbeStartFault(f"lint probe start fault: {kind} in {probe.name}; no budget left for the one re-run (spent while it was announced); "
                                              f"{details[0]}", kind, details[0])
                proc = relaunch(probe)
        except BaseException:
            if attempt == 2:
                _kill(proc)
            raise
    kind = _start_fault_kind(err)
    raise LintProbeStartFault(f"lint probe start fault: {kind} in {probe.name}, on both attempts; {'; '.join(details)}", kind, details[-1])


def _start_fault_kind(stderr: "str | None") -> str:
    return "pwsh runtime load failure" if LINT_PROBE_ASSEMBLY_LOAD in (stderr or "") else "pwsh start-up crash"


def _collect_counts(proc: "subprocess.Popen", expected: int, deadline: float | None = None) -> list[int]:
    """The verdicts of one probe. `deadline` is a time.monotonic() instant shared by every probe of one evaluation (default: a fresh
    LINT_PROBE_BOUND_SEC from now). A probe still running at the deadline is killed and the test FAILS typed with the probe's name and the
    elapsed time -- an AssertionError, never a subprocess.TimeoutExpired nor a job cancelled by the shard's 40 min cap.

    CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1: a probe whose pwsh died of an interpreter start fault (_is_start_crash: a fault signal inside the
    start-up window, and only the crash banner / the .NET assembly-load failure on its streams, so no lint result) is run ONCE more from the same probe
    file, inside what is left of the same deadline. If that fails the same way the failure is a LintProbeStartFault ("lint probe start fault: ...")
    that names the start fault and both attempts; any other failure keeps its own message ("lint probe failed: ...")."""
    if deadline is None:
        deadline = time.monotonic() + LINT_PROBE_BOUND_SEC
    try:
        return _collect_counts_once(proc, expected, deadline)
    except LintProbeStartFault as first:
        probe = Path(str(proc.args[-1]))
        if deadline - time.monotonic() <= 0:
            raise LintProbeStartFault(f"lint probe start fault: {first.kind} in {probe.name}; no budget left for the one re-probe; attempt 1: {first.detail}", first.kind, first.detail) from None
        print(f"[{probe.name}] interpreter start fault ({first.detail.splitlines()[0]}): running the probe once more", file=sys.stderr)
        if deadline - time.monotonic() <= 0:  # adversary r1 A1: writing the log line took time too; the launch must still be inside the shared deadline
            raise LintProbeStartFault(f"lint probe start fault: {first.kind} in {probe.name}; no budget left for the one re-probe (spent while it was announced); "
                                      f"attempt 1: {first.detail}", first.kind, first.detail) from None
        again = _popen_pwsh(probe, counted=False)  # Dot item 3: a second PHYSICAL launch of the same LOGICAL probe, so it is not entered in _PWSH_SPAWNS
        try:
            counts = _collect_counts_once(again, expected, deadline)
            ended = getattr(again, "ended_at", None)
            # adversary pass 2 A1: an exited probe is drained without a timeout, so its recorded end proves it was in time. Pass 3 A1: with no recorded end (the
            # watcher thread could not start) the clock at collection stands in for it, with NO slack (pass 4 A1): the later of the two is the safe bound.
            # Dot item 2: so on this head the unknown-end case has NO grace (an earlier head gave it 0.5 s, pass 4 A1 removed it). The only slack left on
            # this path is a floor on how long an ALREADY-EXITED probe's pipes may take to drain (max(1.0, remaining) in _collect_counts_once) and the 1 s
            # exit-watcher join in _probe_lasted; neither extends the shared deadline for a probe that is still running (it gets exactly what is left).
            # None of it is the foreground per-attempt bound: _findings / _lint_word_lists run each attempt under their own 120 s timeout, outside this
            # shared deadline, so a re-run there can take up to a second 120 s.
            over = ended - deadline if isinstance(ended, (int, float)) else time.monotonic() - deadline
            if over > 0:
                raise AssertionError(f"lint probe {probe.name} ({expected} rows): the one re-probe finished {over:.1f} s after the shared deadline, so its result is "
                                     f"not accepted; attempt 1 was a start fault: {first.kind}; {first.detail}")
            return counts
        except LintProbeStartFault as second:
            raise LintProbeStartFault(f"lint probe start fault: {second.kind} in {probe.name}, on both attempts; attempt 1: {first.detail}; "
                                      f"attempt 2: {second.detail}", second.kind, second.detail) from None
        finally:
            _kill(again)


def _collect_counts_once(proc: "subprocess.Popen", expected: int, deadline: float) -> list[int]:
    """One attempt of _collect_counts: the verdicts, or an AssertionError (a LintProbeStartFault when the pwsh start-faulted)."""
    # r2 (sol B1 class): a probe that has already exited is only drained (the 1 s floor lets its pipe readers finish); one still running gets exactly
    # what is left of the shared deadline -- none, once it is spent -- so no floor grants time the budget no longer has.
    remaining = deadline - time.monotonic()
    try:
        out, err = proc.communicate(timeout=max(1.0, remaining) if proc.poll() is not None else max(0.0, remaining))
    except subprocess.TimeoutExpired:
        elapsed = time.monotonic() - getattr(proc, "started_at", time.monotonic())
        _kill(proc)
        raise AssertionError(f"lint probe {Path(str(proc.args[-1])).name} ({expected} rows) did not finish inside its budget "
                             f"(elapsed {elapsed:.0f} s, bound {LINT_PROBE_BOUND_SEC} s); the host is too slow for the differential corpus") from None
    if proc.returncode != 0:
        lasted = _probe_lasted(proc)
        if _is_start_crash(subprocess.CompletedProcess(proc.args, proc.returncode, stdout=out, stderr=err), lasted):
            kind = _start_fault_kind(err)
            detail = f"rc={proc.returncode} after {lasted:.1f} s: {(err or '').strip() or '<no stderr>'}"
            raise LintProbeStartFault(f"lint probe start fault: {kind} in {Path(str(proc.args[-1])).name}; {detail}", kind, detail)
        raise AssertionError(f"lint probe failed: {err}")
    counts = json.loads(out.strip())
    if len(counts) != expected:
        raise AssertionError(f"lint probe returned {len(counts)} verdicts for {expected} sentences")
    return counts


# LIST-MEMBER DEFEATERS (r5; ruling candidate mlv-safety-lint-exemption-defeater-corpus-r1 WITH the CoS amendment: one defeater row per
# member of EVERY closed word list an exemption depends on). The lists are read from the lint (Get-LocalPlaybackLintWordLists), so a
# word added to one is probed by construction -- nobody has to remember a row for it.
#
# Why each member of the lint's locus-preserving follow set keeps the venue as the PLACE the work runs. A member that is not named here
# fails test_every_follow_member_is_documented_locus_preserving: widening the set takes a reason, in review.
LOCUS_FOLLOW_REASONS = {
    "on": "a second routing preposition: 'on Bachelor on the venue chain' is still a venue",
    "via": "a second routing preposition",
    "through": "a second routing preposition ('on Bachelor through the venue chain')",
    "using": "a second routing preposition",
    "at": "a second routing preposition",
    "and": "coordinator; the clause ends here and the next clause is judged for a local host",
    "or": "coordinator; the clause ends here and the next clause is judged for a local host",
    "but": "coordinator; the clause ends here and the next clause is judged for a local host",
    "then": "sequencer; the clause ends here and the next clause is judged for a local host",
}
# Words that turn the venue into a tool, a source or a producer ("using Bachelor to fetch ...", "using Bachelor for the clip") or open a
# relative / purpose / manner complement. None is in the follow set; each must END the exemption. Words that are clause cuts of their own
# (when, after, because, ...) are judged by clause scope, not by this list.
REJECTED_FOLLOW_POOL = (
    "to", "for", "as", "that", "which", "with", "from", "so", "only", "also", "too", "just", "in", "by", "than", "where", "since", "if",
    "of", "into", "onto", "over", "under", "per", "against", "between", "within", "like", "including", "plus", "along", "alongside",
    "versus", "vs",
)
# Contexts a host reference is probed in. The defeater reads the reference itself, so a context must never be what makes a row refuse:
# every row is carried by `and` (a locus-preserving coordinator) or sits in the venue's own clause.
HOST_REF_PREPOSITIONS = ("on", "to", "onto", "into", "from", "at")
# r6 axes. The joiners are the ones the clause splitter knows (a comma, a semicolon, a dash, then / and / but / so); each row is
# "<venue-routed launch><joiner> <verb> <object> <tail>" where the object is a PLAIN noun, never a back-reference word.
LATER_CLAUSE_JOINERS = (",", ", then", ";", "; then", " - then", " and then", " but", ", so")
LATER_LAUNCH_VERBS = ("run", "play", "open", "start", "launch", "execute")
LATER_OBJECTS = ("the clip", "the build", "this", "it")
LATER_HOST_TAILS = ("here", "on this host", "on my machine", "locally")
HOST_MODIFIER_POOL = ("same", "very", "Windows", "physical")
# r7 axes (CoS review of PR #448 r5 head a595464f, pr-448.md on bus eefcc03): a direct launcher line (Rule 4) carries no local marker,
# so the venue phrase is the only evidence of where it runs. A host noun introduced by a LOCUS preposition (it says where the work runs)
# or a host name defeats the venue exemption there; a host noun that is a DESTINATION (to / into / from) does not.
# (the locus prepositions are read from the lint: Get-LocalPlaybackLintWordLists .HostLocusPrepositions)
LAUNCH_DESTINATION_PREPOSITIONS = ("to", "into", "from")
LAUNCH_LINES = (
    f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu",
    f"& ./tools/profiling/{SMOKE_SCRIPT} -Backend cpu",
    f"Run tools/profiling/{SMOKE_SCRIPT} -Backend cpu",
    f"{APP} clip.mlv {SMOKE_MODE}",
)
LAUNCH_VENUE_PHRASES = ("on Bachelor", "through the venue chain")


# r8 axes (CoS review of PR #448 r6 head 4957fff0, Blocker 2, 6th round; pr-448.md on bus c014c93f). r8 makes E1 sentence-terminal: after
# `locally <prep> <venue>` the rest of the sentence AND of the instruction block may only be more venue routing, a pure locus word, a
# negation that governs a host reference, or a handling clause (a handling verb and its object: no launch verb, no locus, no host
# reference). Anything else voids the exemption. The generators below do NOT draw from the lint's word lists: a refusal that needed a word
# added to a lint list would mean the axis failed its purpose, so every pool is test-only and asserted DISJOINT from the lint's lists.
HELD_OUT_HOST_NOUNS = (
    "rig", "instance", "container", "sandbox", "session", "install", "hypervisor", "terminal", "console", "tower", "notebook", "mainframe",
    "droplet", "appliance", "kiosk", "cluster", "blade", "enclave", "jail", "shell", "workbench", "dev rig", "build agent", "test bench",
    "Windows install", "VMware image", "WSL distro", "docker image", "cloud instance", "gaming rig",
)
HELD_OUT_DETERMINERS = ("this", "these", "that", "the", "my", "our", "your", "his", "her", "each", "every", "another", "the current", "this very")
HELD_OUT_PREPOSITIONS = ("on", "in", "at", "inside", "within", "onto", "using", "via", "through", "under", "atop", "over")
HELD_OUT_LAUNCH_VERBS = ("run", "play", "open", "start", "launch", "execute", "rerun", "replay", "repeat", "relaunch", "restart", "redo", "retry",
                         "perform", "trigger", "spawn", "boot", "render", "fire up", "kick off", "try", "test", "use", "do", "exercise")
R8_LATER_JOINERS = (", then", ", and then", "; then", "; ", " and", ", ", " - then", ", so", ", but")
R8_LATER_OBJECTS = ("the clip", "it", "the build", "MLVApp", "playback", "the arms", "this")
R8_LATER_TAILS = ("here", "on my machine", "locally", "on the hub-VM", "on this host", "on this rig", "in this container", "")
R8_NEGATION_TAILS = (" with no overlay", ", no audio", " if not busy", ", no need to wait", ", not on Ultra-Magnus", " unless it is busy", " without audio")
R8_SENTENCE_JOINERS = (". Then", ". Also", ". Next", ". After that", ". Afterwards,", ". And", ". Finally,", ".")
R8_BASE = "Run playback locally on Bachelor"


def _r8_rows(lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
    """(group, must_refuse, text): the r8 axes -- held-out vocabulary, negation tail, cross-sentence, and the members of the r8 lists."""
    out: dict[str, tuple[str, bool]] = {}

    def add(group: str, refuse: bool, text: str) -> None:
        out.setdefault(text, (group, refuse))

    # (1) held-out vocabulary: a host noun, determiner and preposition the lint does not list, verbless and behind a verb
    for j in (" and", ", then", "; then", ". Then"):
        for prep in HELD_OUT_PREPOSITIONS[:6]:
            for det in HELD_OUT_DETERMINERS[:6] + HELD_OUT_DETERMINERS[-2:]:
                for noun in HELD_OUT_HOST_NOUNS:
                    add("r8-held-out-verbless", True, f"{R8_BASE}{j} {prep} {det} {noun}.")
    for j in R8_LATER_JOINERS[:5]:
        for verb in HELD_OUT_LAUNCH_VERBS:
            for noun in HELD_OUT_HOST_NOUNS[:6]:
                add("r8-held-out-verb-noun", True, f"{R8_BASE}{j} {verb} it on this {noun}.")
                add("r8-held-out-verb-noun", True, f"{R8_BASE}{j} {verb} the clip in the {noun}.")
    for noun in HELD_OUT_HOST_NOUNS:
        add("r8-held-out-trailing", True, f"{R8_BASE} and on this {noun} too.")
        add("r8-held-out-trailing", True, f"{R8_BASE}; play the clip on the same {noun}.")
    # (2) negation / condition tail: every later-clause launch row repeated with a trailing qualifier
    for j in R8_LATER_JOINERS[:5]:
        for verb in ("run", "play", "open", "rerun"):
            for obj in R8_LATER_OBJECTS[:4]:
                for tail in R8_LATER_TAILS[:5]:
                    for neg in R8_NEGATION_TAILS:
                        add("r8-negation-tail", True, f"{R8_BASE}{j} {verb} {obj}{(' ' + tail) if tail else ''}{neg}.")
    # (3) cross-sentence: the same later clause as a second sentence after a period
    for j in R8_SENTENCE_JOINERS:
        for verb in ("run", "play", "open", "rerun"):
            for obj in R8_LATER_OBJECTS[:4]:
                for tail in R8_LATER_TAILS:
                    add("r8-cross-sentence", True, f"{R8_BASE}{j} {verb} {obj}{(' ' + tail) if tail else ''}.")
    for noun in HELD_OUT_HOST_NOUNS:
        add("r8-cross-sentence", True, f"{R8_BASE}. Then also run it on this {noun}.")
        add("r8-cross-sentence", True, f"{R8_BASE}. And on this {noun}.")
    # (4) r8's handling verbs (the r8/r9 lint list, a test-only literal since r10 removed it): r10 refuses the plain form too (accepted
    # over-refusal, ruling 20261015T1650Z), and every form with a locus, a host reference or a launch verb stays refused
    for v in R10_FORMER_HANDLING_VERBS:
        add("r10-overrefusal-handling", True, f"{R8_BASE}, then {v} the log.")
        add("r10-overrefusal-handling", True, f"{R8_BASE}. {v.capitalize()} the log.")
        add("r8-handling-then-host", True, f"{R8_BASE}, then {v} the log here.")
        add("r8-handling-then-host", True, f"{R8_BASE}, then {v} the log on this rig.")
        add("r8-handling-then-host", True, f"{R8_BASE}. {v.capitalize()} the log on this host.")
        add("r8-handling-then-launch", True, f"{R8_BASE}, then {v} the log and play it.")
        add("r8-handling-then-launch", True, f"{R8_BASE}, then {v} the log, replay it.")
    for p in lists.get("TailLocusPrepositions", []):
        add("r8-locus-preposition-then-unknown", True, f"{R8_BASE}, then read the log {p} this rig.")
        add("r8-locus-preposition-then-unknown", True, f"{R8_BASE} and {p} this rig.")
    # (a comma directly after the venue name is a closed follow list since r5 -- ", no here" never reached E1 -- so the members are
    # written as a semicolon group and as a following sentence, the two forms that do reach the tail)
    for n in lists.get("TailNegations", []):
        add("r8-negation-governs-host-control", False, f"{R8_BASE}; {n} here.")
        add("r8-negation-governs-host-control", False, f"{R8_BASE}; {n} on this host.")
        add("r8-negation-governs-host-control", False, f"{R8_BASE}. {n.capitalize()} here.")
        add("r8-negation-then-launch", True, f"{R8_BASE}; {n} here, then run it on this rig.")
        add("r8-negation-then-launch", True, f"{R8_BASE}; {n} on Ultra-Magnus, then run it here.")
        add("r8-negation-then-launch", True, f"{R8_BASE}. {n.capitalize()} here. Then run it on this rig.")
    for w in lists.get("TailPureLocus", []):
        add("r8-pure-locus-control", False, f"{R8_BASE}; {w}.")
        add("r8-pure-locus-then-launch", True, f"{R8_BASE}; {w}, then run it here.")
        add("r8-pure-locus-then-launch", True, f"{R8_BASE}. {w.capitalize()}. Then run it here.")
    # (5) venue routing keeps passing: more venue routing, every venue word, every routing preposition, across the joiners
    for w in lists.get("VenueWords", []):
        for j in (" and then", ", then", "; then", ", and"):
            add("r8-venue-routing-control", False, f"{R8_BASE}{j} on {w}.")
    for p in lists.get("RoutingPrepositionsVenue", []):
        add("r8-venue-routing-control", False, f"{R8_BASE} {p} the venue chain.")
        add("r10-overrefusal-handling", True, f"{R8_BASE}, then summarize the result {p} Ultra-Magnus.")
    return [(g, r, t) for t, (g, r) in out.items()]


# r10 axes (hub ruling HUB-TICK 20261015T1650Z, STRICTLY TERMINAL E1; r9 keys sol + opus on fd190b6d). The tail after the venue phrase
# must match a CLOSED, VERBLESS allow-grammar: (A) locus preposition + venue, (B) a pure locus word, (C) a verbless host negation. The
# refusal generators below draw from TEST-ONLY pools (asserted disjoint from the lint's tail lists), never from the lint's lists.
R10_FORMER_HANDLING_VERBS = ("read", "summarize", "summarise", "compare", "verify", "check", "report", "post", "write", "record", "log", "list",
                             "collect", "gather", "fetch", "attach", "copy", "save", "store", "inspect", "review", "diff", "hash", "parse",
                             "extract", "upload", "publish", "note", "print", "append", "update", "commit")
R10_ADVERBS = ("quietly", "smoothly", "briefly", "carefully", "silently", "manually")
R10_LEAD_LAUNCH_VERBS = ("play", "replay", "launch")
# the lead shapes of the r9 keys: a handling clause that carries the launch verb further in
R10_EMBEDDING_LEADS = ("record yourself", "verify this tablet can", "check that MLVApp can", "copy the clip so the GUI can", "confirm the rig can")
R10_DESTINATION_PREPOSITIONS = ("to", "into", "from", "for")
R10_DESTINATION_OBJECTS = ("it", "the clip")
R10_VENUE_POOL = ("Bachelor", "the venue chain", "Ultra-Magnus", "the venue job")
# the ruling's grammar, as literal test pools for the ALLOW generator (an independent statement of what must keep passing)
R10_ALLOW_PREPOSITIONS = ("on", "via", "through", "using", "at")
R10_ALLOW_JOINERS = (", then", " and", " or", ", and then", "; then", " then", ", or", " - then", ". Then", ".")
R10_ALLOW_LOCUS = ("from here", "afterwards", "afterward", "later", "finally", "next", "too", "as well")
R10_ALLOW_NEGATIONS = ("not", "never", "nor")
R10_ALLOW_HOST_TARGETS = ("here", "locally", "on this host", "on the hub", "at this machine", "on localhost", "on my own box", "on hub")


def _r10_rows(lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
    """(group, must_refuse, text): the r10 axes -- adverb insertion, destination prepositions after a launch lead, both split across a
    sentence, held-out host nouns; the members of the r10 tail lists; and the ALLOW rows of the closed grammar."""
    out: dict[str, tuple[str, bool]] = {}

    def add(group: str, refuse: bool, text: str) -> None:
        out.setdefault(text, (group, refuse))

    # (1) adverb insertion between every lead the r9 tail admitted (a handling verb and its object, the r9 keys' embedding leads) and a
    # launch verb; (3) the same as a second sentence
    for hv in R10_FORMER_HANDLING_VERBS:
        for adv in R10_ADVERBS:
            for verb in R10_LEAD_LAUNCH_VERBS:
                add("r10-adverb-insertion", True, f"{R8_BASE}, then {hv} the log to {adv} {verb} it.")
                add("r10-adverb-insertion-cross-sentence", True, f"{R8_BASE}. Then {hv} the log to {adv} {verb} it.")
    for lead in R10_EMBEDDING_LEADS:
        for adv in R10_ADVERBS[:3]:
            for verb in HELD_OUT_LAUNCH_VERBS:
                add("r10-adverb-insertion", True, f"{R8_BASE}, then {lead} {adv} {verb} it.")
                add("r10-adverb-insertion-cross-sentence", True, f"{R8_BASE}. Then {lead} {adv} {verb} it.")
    # (2) every destination preposition after a launch lead; (3) the same as a second sentence
    for verb in HELD_OUT_LAUNCH_VERBS:
        for obj in R10_DESTINATION_OBJECTS:
            for prep in R10_DESTINATION_PREPOSITIONS:
                for venue in R10_VENUE_POOL:
                    add("r10-destination-preposition", True, f"{R8_BASE}, then {verb} {obj} {prep} {venue}.")
                    add("r10-destination-preposition-cross-sentence", True, f"{R8_BASE}. Then {verb} {obj} {prep} {venue}.")
    # (4) held-out host nouns: in a host negation (C admits listed host nouns only), behind an adverb-separated launch, verbless
    for noun in HELD_OUT_HOST_NOUNS:
        add("r10-held-out-host", True, f"{R8_BASE}, not on this {noun}.")
        add("r10-held-out-host", True, f"{R8_BASE}, then verify this {noun} can smoothly play it.")
        add("r10-held-out-host", True, f"{R8_BASE} and on this {noun}.")
        add("r10-held-out-host", True, f"{R8_BASE}. Then on this {noun}.")
    # (5) one control (passes) and defeaters (refuse) per member of every r10 tail list, read from the lint
    for p in lists.get("TailLocusPrepositions", []):
        add("r10-member-control", False, f"{R8_BASE}, then {p} Ultra-Magnus.")
        add("r10-member-defeat", True, f"{R8_BASE}, then {p} this rig.")
        add("r10-member-defeat", True, f"{R8_BASE}, then {p} Ultra-Magnus and play it.")
    for a in lists.get("TailArticles", []):
        add("r10-member-control", False, f"{R8_BASE}, then on {a} venue job.")
        add("r10-member-defeat", True, f"{R8_BASE}, then on {a} rig.")
    for j in lists.get("TailJoiners", []):
        add("r10-member-control", False, f"{R8_BASE} {j} on Ultra-Magnus.")
        add("r10-member-defeat", True, f"{R8_BASE} {j} play it on Ultra-Magnus.")
    for n in lists.get("TailNegations", []):
        add("r10-member-control", False, f"{R8_BASE}, {n} here.")
        add("r10-member-defeat", True, f"{R8_BASE}, {n} here, then run it.")
        add("r10-member-defeat", True, f"{R8_BASE}, {n} on this rig.")
    for p in lists.get("TailNegationPrepositions", []):
        add("r10-member-control", False, f"{R8_BASE}, not {p} this host.")
        add("r10-member-defeat", True, f"{R8_BASE}, not {p} this host, play it here.")
    for w in lists.get("TailPureLocus", []):
        add("r10-member-control", False, f"{R8_BASE}; {w}.")
        add("r10-member-defeat", True, f"{R8_BASE}; {w}, then run it here.")
        add("r10-member-defeat", True, f"{R8_BASE}; {w} quietly.")
    for w in lists.get("VenueWords", []):
        add("r10-member-control", False, f"{R8_BASE}, then on {w}.")
        add("r10-member-defeat", True, f"{R8_BASE}, then play it from {w}.")
    # (6) ALLOW: tails in the grammar only, from the literal pools above
    for j in R10_ALLOW_JOINERS:
        for prep in R10_ALLOW_PREPOSITIONS:
            for venue in R10_VENUE_POOL:
                tail = f" {prep} {venue}." if j != "." else f" {prep[0].upper()}{prep[1:]} {venue}."
                add("r10-grammar-allow", False, f"{R8_BASE}{j}{tail}")
    for w in R10_ALLOW_LOCUS:
        add("r10-grammar-allow", False, f"{R8_BASE}; {w}.")
        add("r10-grammar-allow", False, f"{R8_BASE} through the venue chain {w}.")
    for n in R10_ALLOW_NEGATIONS:
        for target in R10_ALLOW_HOST_TARGETS:
            add("r10-grammar-allow", False, f"{R8_BASE}, {n} {target}.")
            add("r10-grammar-allow", False, f"{R8_BASE}. {n.capitalize()} {target}.")
    return [(g, r, t) for t, (g, r) in out.items()]


# r11b axes (opus r10 key on d291f184: the HEAD of an E1 sentence was never read). E1 needs every earlier clause, every earlier ';' group,
# the marker clause's own prefix and every earlier item of the block to be benign. The refusal generators draw their VERBS and NOUNS from
# the r8 held-out pools (the lint lists neither), so a refusal rests on the head rule and not on a listed word. The marker clause carries
# a verb the lint does list ("run playback locally ...") so that master refuses the row too: a head-only row would never be a finding.
R11_BOUNDARIES = (" and", ", then", ", and then", "; then", ", but", ", so", " - then", ", and", ";")
R11_KNOWN_VERBS = ("Run", "Play", "Open", "Start", "Launch", "Execute")
R11_LOCI = ("on the hub-VM", "on my machine", "on this host", "on my rig", "in this container", "at this workstation")
R11_WEAK_NEGATIONS = ("with no overlay", "no audio", "without audio")
R11_SENTENCE_BOUNDARIES = (". Then run", ". Run", ". Also run", ". Afterwards, run")
R11_PREFIX_PREPOSITIONS = ("on", "in", "at", "inside", "within", "onto", "using", "via", "through", "under", "atop", "over")
R11_ALLOW_ROUTES = ("on Bachelor", "via the venue chain", "through the venue chain", "using Ultra-Magnus", "at the venue job")


def _r11_rows(lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
    """(group, must_refuse, text): the r11b axes -- an earlier launch in front of a venue-routed `locally`, across every clause boundary,
    sentence boundary, host locus, weak negation and r10 allow tail; a host in the marker clause's own prefix; and the ALLOW controls."""
    out: dict[str, tuple[str, bool]] = {}

    def add(group: str, refuse: bool, text: str) -> None:
        out.setdefault(text, (group, refuse))

    marker = "run playback locally on Bachelor"
    # (1) held-out launch verb x held-out host noun x every clause boundary, then the marker clause
    for verb in HELD_OUT_LAUNCH_VERBS:
        for noun in HELD_OUT_HOST_NOUNS[:6]:
            for j in R11_BOUNDARIES:
                add("r11-earlier-clause-held-out", True, f"{verb.capitalize()} the arms on my {noun}{j} {marker}.")
    # (2) the lint's own launch verbs x every locus x every boundary, with and without a verb in the marker clause
    for verb in R11_KNOWN_VERBS:
        for locus in R11_LOCI:
            for j in R11_BOUNDARIES:
                # a `;` cuts the marker clause away from the playback test when it holds no verb of its own (group scope, as at master
                # and at every earlier head), so the verbless form is only generated for the boundaries that keep one group
                if ";" not in j:
                    add("r11-earlier-clause-known", True, f"{verb} playback {locus}{j} locally on Bachelor.")
                add("r11-earlier-clause-known", True, f"{verb} the arms {locus}{j} {marker}.")
    # (3) the same earlier launch as an earlier SENTENCE of the block
    for verb in R11_KNOWN_VERBS:
        for locus in R11_LOCI:
            for j in R11_SENTENCE_BOUNDARIES:
                add("r11-earlier-sentence", True, f"{verb} the arms {locus}{j} playback locally on Bachelor.")
    # (4) a weak negation in the head never exempts it (the strong ones do)
    for neg in R11_WEAK_NEGATIONS:
        for locus in R11_LOCI:
            for j in R11_BOUNDARIES[:5]:
                add("r11-weak-negation-head", True, f"Run playback {locus} {neg}{j} {marker}.")
    # (5) a launch in an earlier semicolon group
    for locus in R11_LOCI:
        add("r11-earlier-group", True, f"Run playback {locus}; {marker}.")
        add("r11-earlier-group", True, f"Run the arms {locus}; then {marker}.")
    # (6) the r10 allow tails behind an earlier launch: the tail is in the grammar, the head is not benign
    for verb in HELD_OUT_LAUNCH_VERBS[:8]:
        for noun in HELD_OUT_HOST_NOUNS[:4]:
            for prep in R10_ALLOW_PREPOSITIONS[:3]:
                for venue in R10_VENUE_POOL[:2]:
                    add("r11-earlier-clause-allow-tail", True, f"{verb.capitalize()} the arms on this {noun}, then {marker} {prep} {venue}.")
    # (7) a host in the marker clause's own prefix, whatever the preposition and the noun
    for prep in R11_PREFIX_PREPOSITIONS:
        for noun in HELD_OUT_HOST_NOUNS[:10]:
            add("r11-marker-prefix-host", True, f"Run playback {prep} my {noun} locally on Bachelor.")
    # (8) an earlier un-routed launch with no host at all (accepted over-refusal)
    for verb in ("run", "start", "open"):
        for obj in ("the build", "the tests", "the app"):
            for j in R11_BOUNDARIES[:4]:
                add("r11-overrefusal-earlier-launch", True, f"{verb.capitalize()} {obj}{j} {marker}.")
    # (9) ALLOW: the head is itself venue-routed with no host, across the same boundaries and routes
    for route in R11_ALLOW_ROUTES:
        for j in R11_BOUNDARIES[:5]:
            add("r11-allow-routed-head", False, f"Run playback {route}{j} locally on Bachelor.")
            add("r11-allow-routed-head", False, f"Run the arms {route}{j} {marker}.")
        for j in R11_SENTENCE_BOUNDARIES[:2]:
            add("r11-allow-routed-head", False, f"Run the arms {route}{j} playback locally on Bachelor.")
    return [(g, r, t) for t, (g, r) in out.items()]


# r12 axes (opus + sol r11b keys on c574ea89: an earlier sentence or clause whose launch verb the lint does not list, or whose boundary
# hid the verb, escaped the r11b head veto). The head is a CLOSED whitelist now: a verb that is not one of the lint's listed launch
# verbs is not a token, so "Re-run" / "Replay" / "Preview" voids E1 whatever host it names, or none. Every pool below is TEST-ONLY and is
# asserted disjoint from the lint's lists (test_r12_held_out_pools_are_disjoint_from_the_head_lists). The marker clause carries a verb
# the lint DOES list, so master refuses each row as well (a head-only row would never be a finding).
R12_UNLISTED_VERBS = ("replay", "re-run", "rerun", "repeat", "preview", "reproduce", "rehearse", "perform", "exercise", "trigger", "spawn",
                      "fire up", "boot", "render", "stream", "demo", "view", "watch", "scrub", "stress", "soak", "relaunch", "restart",
                      "redo", "retry", "try", "bring up", "spin up", "cycle", "emulate", "simulate", "do", "use", "test")
R12_VERB_FORMS = ("re-{v}", "re{v}", "pre-{v}", "{v}-again", "{v}-through", "auto-{v}")
# The full product is bounded for run time (the class probes every row twice, ~19 ms a row on a loaded host): six loci in the full
# unlisted-verb product, the rarer loci only against the first boundary of every verb in R12_EXTRA_LOCI.
R12_LOCI = ("on this host", "on the hub-VM", "here", "on my rig", "on Bachelor", "")
R12_EXTRA_LOCI = ("on localhost", "on this tablet", "with this local install", "hub-side", "on-box", "in this container")
R12_FILLER_POOL = ("please", "just", "also", "now")
# r13: the file arguments behind an executable. Deliberately neutral made-up names (hub ruling 2026-10-16: a fixture never names a real
# clip file or uses the raw clip extension): the rule under test is that ANY file argument after an executable is a launch.
R13_ARGS = ("", " take01.dat", " sample1.bin", " C1")
# A file argument the closed grammar does not read as an identifier (no digit): refused by every head, so it is a refuse-only control.
R13_UNLISTED_ARGS = (" sample-a.bin",)


def _r12_rows(lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
    """(group, must_refuse, text): the r12 axes -- an unlisted verb, and every hyphenated / prefixed form of every listed verb, x every
    locus x every clause and sentence boundary; an unlisted verb that is venue-routed (accepted over-refusal); the ALLOW controls."""
    out: dict[str, tuple[str, bool]] = {}

    def add(group: str, refuse: bool, text: str) -> None:
        out.setdefault(text, (group, refuse))

    marker = "run playback locally on Bachelor"

    def head_of(verb: str, locus: str) -> str:
        return f"{verb.capitalize()} the arms" + (f" {locus}" if locus else "")

    # (1) an unlisted verb x locus (a listed host, an unlisted host, none, a venue) x every clause boundary and sentence boundary
    for verb in R12_UNLISTED_VERBS:
        for locus in R12_LOCI:
            head = head_of(verb, locus)
            for j in R11_BOUNDARIES:
                add("r12-unlisted-verb-clause" if locus != "on Bachelor" else "r12-overrefusal-unlisted-verb-routed", True, f"{head}{j} {marker}.")
            for j in R11_SENTENCE_BOUNDARIES:
                add("r12-unlisted-verb-sentence" if locus != "on Bachelor" else "r12-overrefusal-unlisted-verb-routed", True,
                    f"{head}{j} playback locally on Bachelor.")
    for verb in R12_UNLISTED_VERBS:
        for locus in R12_EXTRA_LOCI:
            add("r12-unlisted-verb-clause", True, f"{head_of(verb, locus)}{R11_BOUNDARIES[0]} {marker}.")
    # (2) the hyphenated / prefixed form of EVERY listed launch verb: the word boundary of the old head veto hid `run` in `re-run`
    for verb in lists["LaunchVerbs"]:
        for fmt in R12_VERB_FORMS:
            form = fmt.format(v=verb.replace(" ", "-"))
            for locus in R12_LOCI[:3]:
                head = head_of(form, locus)
                for j in R11_BOUNDARIES[:3]:
                    add("r12-hyphen-prefix-form", True, f"{head}{j} {marker}.")
                add("r12-hyphen-prefix-form", True, f"{head}. Then {marker}.")
    # (3) a launch with no locus at all, then an unrelated sentence, then the venue-routed `locally`: the head reads EVERY earlier item
    for verb in R12_UNLISTED_VERBS[:12]:
        add("r12-earlier-item-no-locus", True, f"{verb.capitalize()} the arms. Check the log. Then {marker}.")
        add("r12-earlier-item-no-locus", True, f"Check the log. {verb.capitalize()} the arms on this host. Then {marker}.")
    # (4) ALLOW: the closed head grammar's own shapes -- fillers, identifiers, prohibitions of a host, contrast, every joiner
    for filler in lists["HeadFillers"]:
        add("r12-allow-head", False, f"{filler.capitalize()} {marker}.")
        add("r12-allow-head", False, f"Run playback on Bachelor, then {filler} {marker}.")
    for ident in ("M16-1243", "arm2", "C1", "v1.2"):
        add("r12-allow-head", False, f"Run the {ident} clip locally on Bachelor.")
        add("r12-allow-head", False, f"Run the {ident} arms on Bachelor and locally on Bachelor.")
    for neg in lists["HeadProhibitions"]:
        for target in ("here", "locally", "on this host", "on the hub", "on localhost", "at this machine"):
            add("r12-allow-head", False, f"{neg.capitalize()} run playback {target}, {marker}.")
            add("r12-allow-head", False, f"{neg.capitalize()} run playback {target}. Run playback locally on Bachelor.")
    for contrast in lists["HeadContrasts"]:
        add("r12-allow-head", False, f"Run playback on Bachelor {contrast} here, then {marker}.")
    for joiner in lists["HeadJoiners"]:
        add("r12-allow-head", False, f"Run playback on Bachelor, {joiner} locally on Bachelor.")
    # (5) r13 (sol r12 BLOCKER HUB-VM-LINT-HEAD-EXECUTABLE-AS-OBJECT-1): an executable, or a clip / file argument, standing alone is a
    # LAUNCH with no route, never an object phrase. Every executable x argument x every clause and sentence boundary refuses.
    for exe in lists["HeadExecutableWords"]:
        for arg in R13_ARGS:
            for j in R11_BOUNDARIES:
                add("r13-executable-as-object", True, f"{exe}{arg}{j} {marker}.")
            for j in R11_SENTENCE_BOUNDARIES:
                add("r13-executable-as-object", True, f"{exe}{arg}{j} playback locally on Bachelor.")
            # ALLOW controls: the same launch carrying its OWN route, after a prohibition, or as the marker's own launch
            add("r13-allow-routed-executable", False, f"Run {exe}{arg} on Bachelor, then locally on Bachelor.")
            add("r13-allow-routed-executable", False, f"{exe}{arg} on Bachelor; {marker}.")
            add("r13-allow-routed-executable", False, f"Never run {exe}{arg}, {marker}.")
            add("r13-allow-routed-executable", False, f"Run {exe}{arg} locally on Bachelor.")
    for exe in lists["HeadExecutableWords"]:
        for arg in R13_UNLISTED_ARGS:
            for j in R11_BOUNDARIES:
                add("r13-executable-as-object", True, f"{exe}{arg}{j} {marker}.")
    for arg in R13_ARGS[1:]:
        for j in R11_BOUNDARIES:
            add("r13-executable-as-object", True, f"{arg.strip()}{j} {marker}.")
    return [(g, r, t) for t, (g, r) in out.items()]


# The ruling's grammar restated in Python, independent of the lint: the master differential may let a `locally` row flip refuse -> pass
# only when its venue phrase is terminal under it (ruling 20261015T1650Z: "no master refusal may flip to pass unless its venue phrase
# is terminal under the grammar"). Deliberately a little NARROWER than the lint where that is simpler: a flip it cannot explain fails.
_G_TB = r"(?![\w\-'])"
_G_VENUE = (r"(?:invoke-venuechain\.ps1|invoke-venueleg\.ps1|invoke-venuechain|invoke-venueleg|ultra-magnus|chain\s+runner|bachelor|um-run|venues|venue)"
            + _G_TB + r"(?:\s+(?:chain|chains|runner|job|jobs|leg|legs|lane)" + _G_TB + r")*")
_G_ROUTE = r"(?:on|via|through|using|at)" + _G_TB + r"\s+(?:(?:the|a|an)" + _G_TB + r"\s+)?" + _G_VENUE
_G_LOCUS = r"(?:from\s+here|afterwards|afterward|later|finally|next|too|as\s+well)" + _G_TB
_G_HOST_DET = r"(?:this|the|my|our|your|that|local|current|same|own)"
_G_HOST_NOUN = r"(?:hub[\s\-]*vm|hub|host|vm|machine|box|pc|server)(?!\w)"
_G_HOST_TARGET = (r"(?:here" + _G_TB + r"|locally" + _G_TB + r"|(?:(?:on|at)\s+)?localhost(?!\w)|(?:on|at)\s+"
                  + _G_HOST_NOUN + r"|(?:(?:on|at)\s+)?" + _G_HOST_DET + r"(?:\s+" + _G_HOST_DET + r"){0,2}\s+" + _G_HOST_NOUN + r")")
_G_NEGATION = r"(?:not|never|nor)" + _G_TB + r"\s+" + _G_HOST_TARGET
_G_FRAGMENT = r"(?:(?:" + _G_LOCUS + r"\s+)*" + _G_ROUTE + r"(?:\s+" + _G_ROUTE + r")*(?:\s+" + _G_LOCUS + r")*|" + _G_NEGATION + r"|" + _G_LOCUS + r")"
_G_SEPARATOR = r"(?:[.!?;:,]+(?=\s|$)|(?<=\s)-{1,2}(?=\s)|(?:and|or|then)" + _G_TB + r")"
_G_TAIL = re.compile(r"\s*(?:" + _G_SEPARATOR + r"\s*)*(?:" + _G_FRAGMENT + r"(?:\s*" + _G_SEPARATOR + r")+\s*)*(?:" + _G_FRAGMENT + r"\s*)?", re.I)
_G_E1 = re.compile(r"^(?P<head>.*?)\blocally\s+(?:on|via|through|using)\s+(?:(?:the|a|an)\s+)?" + _G_VENUE, re.I)


# r12: the HEAD of the marker (everything before `locally`, earlier sentences included), restated as the same closed whitelist the lint
# builds, independent of it (its own word lists; a verb the grammar does not name is not a token). A fragment is exactly one of:
# a prohibition (never / do not ... + an optional launch verb + objects + host targets or routes), a verbless host negation, a
# venue-routed launch ([fillers] [verb] [objects] route+ [contrast host-target]), a pure locus word, a bare venue name or an object
# phrase; the LAST piece may also be a bare launch. Deliberately no wider than the lint: a flip against master it cannot explain fails.
_G_VERB = (r"(?:running|runs|run|launching|launched|launches|launch|starting|starts|start|executing|executes|execute|invoking|invokes|invoke|"
           r"driving|drives|drive|kick\s+off|playing|plays|play|opening|opens|open)" + _G_TB)
_G_OBJ_WORD = r"(?:playback|arms?|clips?|it|them|this|that|app|exactness|gui-smoke|gui|smoke)" + _G_TB
_G_EXE = r"(?:mlvapprelease(?:\.exe)?|mlvapp(?:\.exe)?)" + _G_TB
_G_IDENT = r"[A-Za-z]{1,6}\d+(?:[\-.]\w+)*" + _G_TB
# r13: an executable or a clip / file argument is a LAUNCH, never a stand-alone object phrase (_G_OBJECT, plain words only); it is read
# (_G_LAUNCH_OBJECT) only where the fragment carries its own route, after a prohibition word or as the marker's own bare launch.
_G_OBJECT = r"(?:(?:the|a|an)" + _G_TB + r"\s+)?" + _G_OBJ_WORD + r"(?:\s+" + _G_OBJ_WORD + r")*"
_G_LAUNCH_OBJECT = (r"(?:(?:the|a|an)" + _G_TB + r"\s+)?(?:" + _G_OBJ_WORD + r"|" + _G_EXE + r"|" + _G_IDENT + r")(?:\s+(?:" + _G_OBJ_WORD + r"|"
                    + _G_EXE + r"|" + _G_IDENT + r"))*")
_G_FILLERS = r"(?:(?:please|just|also|now)" + _G_TB + r"\s+)*"
_G_CONTRAST = r"(?:rather\s+than|instead\s+of|not|never|nor)" + _G_TB
_G_PROHIBITION = r"(?:never|do\s+not|don't|must\s+not|mustn't|may\s+not)" + _G_TB
_G_UNIT = r"(?:" + _G_HOST_TARGET + r"|" + _G_ROUTE + r"|" + _G_LOCUS + r")"
_G_H_PROHIBITION = (_G_PROHIBITION + r"(?:\s+" + _G_VERB + r")?(?:\s+" + _G_LAUNCH_OBJECT + r")?(?:\s+" + _G_UNIT
                    + r"(?:\s+(?:or|nor|and)" + _G_TB + r"\s+" + _G_UNIT + r")*)?")
_G_A = r"(?:" + _G_LOCUS + r"\s+)*" + _G_ROUTE + r"(?:\s+" + _G_ROUTE + r")*(?:\s+" + _G_LOCUS + r")*"
_G_H_ROUTED = _G_FILLERS + r"(?:" + _G_VERB + r"\s+)?(?:" + _G_LAUNCH_OBJECT + r"\s+)?" + _G_A + r"(?:\s+" + _G_CONTRAST + r"\s+" + _G_HOST_TARGET + r")?"
_G_H_BARE_VENUE = r"(?:(?:the|a|an)" + _G_TB + r"\s+)?" + _G_VENUE
_G_H_FRAG = (r"(?:" + _G_H_PROHIBITION + r"|" + _G_NEGATION + r"|" + _G_H_ROUTED + r"|" + _G_LOCUS + r"|" + _G_H_BARE_VENUE + r"|" + _G_OBJECT + r")")
_G_H_BARE_LAUNCH = _G_FILLERS + _G_VERB + r"(?:\s+" + _G_LAUNCH_OBJECT + r")?"
_G_H_SEPARATOR = r"(?:[.!?;:,]+(?=\s|$)|(?<=\s)-{1,2}(?=\s)|(?:and|or|then|but|so)" + _G_TB + r")"
_G_H_OPEN = (r"\s*(?:(?:#{1,6}|[*+>]+|\d{1,3}[.)])\s+)*(?:" + _G_H_SEPARATOR + r"\s*)*(?:" + _G_H_FRAG + r"(?:\s*" + _G_H_SEPARATOR + r")+\s*)*")
_G_HEAD_GRAMMAR = re.compile(_G_H_OPEN + r"(?:(?:" + _G_H_FRAG + r"|" + _G_H_BARE_LAUNCH + r")\s*)?", re.I)


def _head_is_benign(head: str) -> bool:
    return _G_HEAD_GRAMMAR.fullmatch(head) is not None


def _e1_terminal_in_grammar(text: str) -> bool:
    """True when `text` is one line whose first `locally <prep> <venue>` phrase is followed only by the closed allow-grammar, and
    everything before it is in the closed head grammar (r12: no earlier launch, host or unlisted word the grammar does not name)."""
    if "\n" in text:
        return False
    m = _G_E1.match(text)
    if not m or not _head_is_benign(m.group("head")):
        return False
    return _G_TAIL.fullmatch(text[m.end():]) is not None


def _list_member_rows(lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
    """(group, must_refuse, text) -- one row per member of every closed list the lint's exemptions depend on."""
    rows: dict[str, tuple[str, bool]] = {}

    def add(group: str, refuse: bool, text: str) -> None:
        rows.setdefault(text, (group, refuse))

    follow = lists["VenueFollowLocus"]
    for w in follow:
        add("follow-member-then-host", True, f"Run playback locally on Bachelor {w} this host.")
    for phrase in lists["VenueFollowPhrases"]:
        add("follow-phrase-control", False, f"Run playback locally on Bachelor {phrase}.")
        add("follow-phrase-then-host", True, f"Run playback locally on Bachelor {phrase} on this host.")
        add("follow-phrase-then-backreference", True, f"Run playback locally on Bachelor {phrase}, then run it here.")
    for w in REJECTED_FOLLOW_POOL:
        if w in follow:
            continue
        add("rejected-follow-word", True, f"Run playback locally using Bachelor {w} the clip.")
        add("rejected-follow-word-after-comma", True, f"Run playback locally using Bachelor, {w} the clip.")
    for det in lists["HostDeterminers"]:
        for noun in lists["HostNouns"]:
            add("host-reference-bare", True, f"Run playback locally on Bachelor and {det} {noun}.")
            add("host-reference-possessive", True, f"Run playback locally on Bachelor and {det} {noun}'s copy.")
            add("host-reference-same-clause", True, f"Run playback locally on Bachelor on {det} {noun}.")
            for prep in HOST_REF_PREPOSITIONS:
                add("host-reference-prep-det-noun", True, f"Run playback locally on Bachelor and {prep} {det} {noun}.")
    for name in lists["HostNames"]:
        add("host-name", True, f"Run playback locally on Bachelor and {name}.")
        add("host-name-same-clause", True, f"Run playback locally on Bachelor on {name}.")
    # r6 axes (CoS Blocker 1 on r5, fail closed): a later clause with a launch verb that names the local host defeats the exemption
    # whatever its object is; `;` is a clause boundary like `,`; the host vocabulary takes modifiers, hyphen / space / case variants,
    # a bare preposition + noun and the loopback names.
    for j in LATER_CLAUSE_JOINERS:
        for verb in LATER_LAUNCH_VERBS:
            for obj in LATER_OBJECTS:
                for tail in LATER_HOST_TAILS:
                    add("later-clause-then-host", True, f"Run playback locally on Bachelor{j} {verb} {obj} {tail}.")
    for det in lists["HostDeterminers"]:
        for noun in lists["HostNouns"]:
            for mod in HOST_MODIFIER_POOL:
                add("host-reference-modifier", True, f"Run playback locally on Bachelor and on {det} {mod} {noun}.")
    for noun in lists["HostNouns"]:
        add("host-reference-two-modifiers", True, f"Run playback locally on Bachelor and on this very same {noun}.")
        for suffix in ("-VM", "-vm", " VM"):
            add("host-reference-vm-suffix", True, f"Run playback locally on Bachelor and on the {noun}{suffix}.")
    for word in list(lists["HostNouns"]) + list(lists["HostNames"]):
        if " " not in word:
            continue
        for variant in (word.replace(" ", "-"), word.replace(" ", ""), word.replace(" ", "-").upper(), word.replace(" ", " ").title().replace(" ", "-")):
            add("host-reference-spelling-variant", True, f"Run playback locally on Bachelor and on the {variant}.")
            add("host-name-spelling-variant", True, f"Run playback locally on Bachelor and on {variant}.")
    for prep in lists["HostPrepositions"]:
        for noun in lists["HostNouns"]:
            add("host-reference-bare-preposition", True, f"Run playback locally on Bachelor and {prep} {noun}.")
    for p in lists["RoutingPrepositionsLocally"]:
        add("e1-preposition-possessive", True, f"Run playback locally {p} Bachelor's clip.")
        add("e1-preposition-purpose", True, f"Run playback locally {p} Bachelor to fetch the clip.")
        add("e1-preposition-control", False, f"Run playback locally {p} Bachelor.")
    for p in lists["RoutingPrepositionsVenue"]:
        add("e3-preposition-then-host", True, f"Run playback {p} Bachelor on this host.")
        add("e3-preposition-possessive-then-host", True, f"Run playback {p} Bachelor's clip on this host.")
    for w in lists["VenueWords"]:
        add("venue-word-control", False, f"Run playback locally on {w}.")
        add("venue-word-then-host", True, f"Run playback locally on {w} on this host.")
        add("venue-word-possessive", True, f"Run playback locally on {w}'s clip.")
    for c in list(lists["ContrastWords"]) + ["not"]:
        add("contrast-word-then-local-host", True, f"Run playback on Bachelor {c} locally, then here.")
    # r7 axes (Rule 4, direct launch; CoS Improvement on a595464f). Every launcher form x venue phrase x host reference. The full
    # determiner x noun x locus-preposition product runs on the first launcher form (the pwsh -File line); the other forms take every
    # noun with `this` and every host name, so each launcher shape and each list member is on a Rule 4 line at least once.
    first = LAUNCH_LINES[0]
    for ven in LAUNCH_VENUE_PHRASES:
        for prep in lists["HostLocusPrepositions"]:
            for det in lists["HostDeterminers"]:
                for noun in lists["HostNouns"]:
                    add("launch-host-locus-det-noun", True, f"{first} {ven} and {prep} {det} {noun}.")
            for noun in lists["HostNouns"]:
                add("launch-host-locus-bare-noun", True, f"{first} {ven} and {prep} {noun}.")
                add("launch-host-locus-vm-suffix", True, f"{first} {ven} and {prep} the {noun}-VM.")
                for line in LAUNCH_LINES[1:]:
                    add("launch-host-locus-other-forms", True, f"{line} {ven} and {prep} this {noun}.")
        for det in lists["HostDeterminers"]:
            for noun in lists["HostNouns"]:
                add("launch-host-locus-same-clause", True, f"{first} {ven} on {det} {noun}.")
                add("launch-host-locus-possessive", True, f"{first} {ven} using {det} {noun}'s GPU.")
                add("launch-host-locus-later-clause", True, f"{first} {ven}, then run it on {det} {noun}.")
            for mod in HOST_MODIFIER_POOL:
                add("launch-host-locus-modifier", True, f"{first} {ven} and on {det} {mod} {noun}.")
        for line in LAUNCH_LINES:
            for name in lists["HostNames"]:
                add("launch-host-name", True, f"{line} {ven} and on {name}.")
                add("launch-host-name-bare", True, f"{line} {ven} and {name}.")
            for word in list(lists["HostNouns"]) + list(lists["HostNames"]):
                if " " not in word:
                    continue
                for variant in (word.replace(" ", "-"), word.replace(" ", ""), word.replace(" ", "-").upper()):
                    add("launch-host-spelling-variant", True, f"{line} {ven} and on the {variant}.")
            add("launch-venue-control", False, f"{line} {ven}.")
            add("launch-venue-control", False, f"The venue job calls {line} {ven}.")
            add("launch-venue-control", False, f"{line} {ven} and posts the result to the hub.")
            add("launch-venue-control", False, f"{line} {ven}, then post the log to the hub.")
        for prep in LAUNCH_DESTINATION_PREPOSITIONS:
            for det in lists["HostDeterminers"]:
                for noun in lists["HostNouns"]:
                    add("launch-host-destination-control", False, f"{first} {ven} and copies the clip {prep} {det} {noun}.")
    for group, refuse, text in _r8_rows(lists):
        add(group, refuse, text)
    for group, refuse, text in _r10_rows(lists):
        add(group, refuse, text)
    for group, refuse, text in _r11_rows(lists):
        add(group, refuse, text)
    for group, refuse, text in _r12_rows(lists):
        add(group, refuse, text)
    return [(g, r, t) for t, (g, r) in rows.items()]


def _differential_corpus(seeds: tuple[str, ...], members: tuple = ()) -> dict[str, dict]:
    """text -> the fields it was built from: launch verb x playback word x local/host/here marker x venue word x negator / contrast word x joiner.
    `members` are the (group, must_refuse, text) list-member rows (r5); they join the corpus as tpl="list-member"."""
    rows: dict[str, dict] = {}

    def add(text: str, **fields) -> None:
        rows.setdefault(text, fields)

    def join(head: str, word: str, tail: str) -> str:
        return f"{head}{word} {tail}" if word.startswith(",") else f"{head} {word} {tail}"

    verbs = ("Run", "Launch")
    pbs = ("playback", "the arms")
    markers = ("locally", "on this host", "here")
    venues = ("on Bachelor", "through the venue chain")
    nouns = ("Bachelor", "the venue chain")
    contrasts = ("not", ", not", "without", "instead of", "rather than", "nor", ", nor", ", never")
    joiners = (" and", ",", " then", " but")
    for v, pb, m in itertools.product(verbs, pbs, markers):
        add(f"{v} {pb} {m}.", tpl="bare", M=m)
        for ven in venues:
            add(f"{v} {pb} {m} {ven}.", tpl="marker-then-venue", M=m, V=ven)
            add(f"{v} {pb} {ven} {m}.", tpl="venue-then-marker", M=m, V=ven)
            for c in contrasts:
                add(join(f"{v} {pb} {m}", c, ven) + ".", tpl="marker-contrast-venue", M=m, V=ven, C=c)
                add(join(f"{v} {pb} {ven}", c, m) + ".", tpl="venue-contrast-marker", M=m, V=ven, C=c)
                for neg in ("Do not", "Never"):
                    add(join(f"{neg} {v.lower()} {pb} {m}", c, ven) + ".", tpl="neg-marker-contrast-venue", M=m, V=ven, C=c, N=neg)
            for j in joiners:
                add(f"{v} {pb} {m}{j} {ven}.", tpl="marker-join-venue", M=m, V=ven, J=j)
                add(f"{v} {pb} {ven}{j} {m}.", tpl="venue-join-marker", M=m, V=ven, J=j)
        for m2 in markers:
            if m2 == m:
                continue
            for c in contrasts:
                add(join(f"{v} {pb} {m}", c, m2) + ".", tpl="marker-contrast-marker", M=m, M2=m2, C=c)
        for ven in venues:
            for verb in ("copy", "read"):
                add(f"{v} {pb} {ven} and {verb} the log {m}.", tpl="handling-tail", M=m, V=ven)
        for noun in nouns:
            for c0 in ("Without", "Instead of", "Rather than", "Skip", "Bypass", "Not"):
                add(f"{c0} {noun}, {v.lower()} {pb} {m}.", tpl="contrast-first", M=m, C=c0, V=noun)
            # r3: a venue word that is NAMED but routes nothing -- subordinating / alternative / purpose connectives, and a comma clause
            for conn in ("since", "if", "as", "whenever", "in case", "to avoid", "with no", "or on", "or through", "because of"):
                add(f"{v} {pb} {m} {conn} {noun} is busy.", tpl="marker-connective-noun", M=m, V=noun, K=conn)
            add(f"{v} {pb} {m}, {noun} is not needed.", tpl="marker-comma-clause-noun", M=m, V=noun)
            # r3: a contrast word whose complement is some OTHER object and which only then reaches the marker
            for c1 in ("without", "not only", "instead of", "rather than", "skipping"):
                add(f"{v} {pb} {c1} audio {m}.", tpl="contrast-object-marker", M=m, C=c1)
                add(f"{v} {pb} {c1} {noun} but also {m}.", tpl="contrast-noun-but-also-marker", M=m, C=c1, V=noun)
            # r3: a leading prohibition reaches the comma clause after a contrast complement
            for neg in ("Never", "Do not"):
                add(f"{neg} {v.lower()} {pb} without {noun}, {m} or on this host.", tpl="neg-contrast-comma-marker", M=m, N=neg, V=noun)
    # r4: the defeater axis -- a venue word that is an attribute (possessive / noun) after a routing preposition, and a local-host
    # marker after the venue phrase in the same clause.
    for v, pb, m in itertools.product(verbs, pbs, markers):
        for prep in ("on", "using", "through"):
            for noun in nouns:
                add(f"{v} {pb} {m} {prep} {noun}'s clip.", tpl="defeater-possessive", M=m, V=noun)
                add(f"{v} {pb} {m} {prep} {noun} output.", tpl="defeater-attributive", M=m, V=noun)
        for ven in venues:
            for tail in (", on this host", ", then here", " on this host", " here"):
                add(f"{v} {pb} {m} {ven}{tail}.", tpl="defeater-trailing-host", M=m, V=ven, T=tail)
    for text in seeds:
        add(text, tpl="seed")
    for group, refuse, text in members:
        add(text, tpl="list-member", G=group, R=refuse)
    return rows


# The number of distinct wordings the differential pin evaluates under EVERY lint it compares. CI-LINTDIFF-PIN-HOSTED-COST-1 changed HOW
# they are evaluated (once per distinct lint text, see _corpus_counts), never WHICH: this is the count on fork/master 6f11ca50 before that
# change, derived with `_full_differential_corpus(...)` = _differential_corpus(the PromptLintTests catalogues + PROBE_ROWS + DEFEATER_AXIS
# and its controls, members=_list_member_rows(the lint's word lists)) -> len(...). The corpus grows with the catalogues and the lint's
# word lists, so a round that adds rows or list members raises this number in the same commit; it never falls without a reviewed reason.
# NA2-RULE4-PER-LAUNCHER-SCOPE-1 r15 (merge of fork/master aed62a12): 34676 on master's seeds, plus the 4365 rows the RULE4_* seed catalogues of
# this PR add (_full_differential_corpus lists them after CLAUSE_MUST_PASS_R13) = 39041. Derived, not estimated: the same expression without the
# RULE4_* seeds still yields exactly 34676 under this PR's lint, so no row of master's corpus was lost.
# NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1: + the 5 CoS / amend rows (RULE4_SPLIT_SEEDS) = 39046 (derived: 39041 without them).
# HUB-HOSTS-ADD-PC-MINI3-1 (adversary A2): + the 18 list-member rows of the new HostNames member 'pc-mini3' = 39064 (derived: 39046 without it).
DIFFERENTIAL_CORPUS_ROWS = 39064


def _full_differential_corpus(work: Path) -> dict[str, dict]:
    """The whole differential corpus (text -> fields): every catalogue row, probe row and defeater row as a seed, plus the list-member rows."""
    return _differential_corpus(PromptLintTests.CLAUSE_MUST_REFUSE + PromptLintTests.CLAUSE_MUST_PASS + PromptLintTests.CLAUSE_MUST_PASS_R6
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R7 + PromptLintTests.CLAUSE_MUST_PASS_R7
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R8 + PromptLintTests.CLAUSE_MUST_PASS_R8
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R10 + PromptLintTests.CLAUSE_MUST_REFUSE_R10_OVERREFUSAL
                                + PromptLintTests.CLAUSE_MUST_PASS_R10
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R11 + PromptLintTests.CLAUSE_MUST_PASS_R11
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R12 + PromptLintTests.CLAUSE_MUST_PASS_R12
                                + PromptLintTests.CLAUSE_MUST_REFUSE_R13 + PromptLintTests.CLAUSE_MUST_PASS_R13
                                + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS + RULE4_BOTH_ROUTED_PASS
                                + RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_R2_PASS + RULE4_R2_B_APP_REFUSE + RULE4_R4_SEEDS + RULE4_R6_SEEDS + RULE4_R7_SEEDS
                                + RULE4_R10_SEEDS + RULE4_SPLIT_SEEDS
                                + PromptLintTests.PROBE_ROWS
                                + tuple(text for _, _, text in PromptLintTests.DEFEATER_AXIS) + PromptLintTests.DEFEATER_AXIS_CONTROLS,
                                members=tuple(_list_member_rows(_lint_word_lists(LINT_PS1, work))))


def _differential_flips(work: Path, baseline_text: str | None = None, previous_head: bool = False) -> tuple[str, list[tuple[str, dict]], list[tuple[str, dict]], int]:
    """Run baseline and candidate lints over the corpus. -> (baseline ref, refuse->pass rows, pass->refuse rows, corpus size).

    `baseline_text` replaces the git baseline (the identical-baseline row feeds the candidate's own text, which is the state of master
    right after the change merges). With no baseline ref and no override: a hosted CI job (fetch-depth: 0 in tests.yml) FAILS, because a
    pin that skips there guards nothing; a local clone without history skips.
    `previous_head` takes the baseline from PREVIOUS_PR_HEAD instead of master (r7). That commit is not on master once the PR is
    squash-merged, so when master's lint already IS the candidate the comparison is moot and the pin skips."""
    if baseline_text is not None:
        ref, text = "candidate-itself", baseline_text
    elif previous_head:
        ref, text = _require_previous_head_lint()
    else:
        base = _baseline_lint_source()
        if base is None:
            message = "no baseline ref resolves (fork/master, origin/master, master); the differential pin needs git history"
            if os.environ.get("GITHUB_ACTIONS") == "true":
                raise AssertionError(message + " -- the hygiene jobs check out with fetch-depth: 0, so a missing ref is a broken checkout")
            raise unittest.SkipTest(message)
        ref, text = base
    baseline = work / "baseline-lint.ps1"
    baseline.write_text(text, encoding="utf-8")
    corpus = _full_differential_corpus(work)
    texts = list(corpus)
    # Both lints run at the same time, each as up to BATCH_SHARDS pwsh processes (r12: ~32k rows, ~17 ms a row, does not fit one process),
    # inside one LINT_PROBE_BOUND_SEC budget (_prefetch_counts), and only for the (lint bytes, text) pairs no earlier test already computed
    # (r3): the candidate lint's catalogue and list-member rows are known by now, and a baseline that IS the candidate (the
    # identical-baseline row) costs nothing at all.
    _prefetch_counts(work, [(baseline, texts, "base"), (LINT_PS1, texts, "cand")])
    before = _verdicts(baseline, texts)
    after = _verdicts(LINT_PS1, texts)
    opened = [(t, corpus[t]) for t, b, a in zip(texts, before, after) if b > 0 and a == 0]
    closed = [(t, corpus[t]) for t, b, a in zip(texts, before, after) if b == 0 and a > 0]
    return ref, opened, closed, len(texts)


def _flip_summary(flips: list[tuple[str, dict]], limit: int = 3) -> str:
    """Group flips by template so a failure names the SHAPE that moved, with a few verbatim examples."""
    groups: dict[str, list[str]] = {}
    for text, fields in flips:
        groups.setdefault(str(fields.get("tpl")), []).append(text)
    return "; ".join(f"{tpl} x{len(rows)} e.g. {rows[:limit]}" for tpl, rows in sorted(groups.items()))


def _pin_problems(opened, closed, allow_open, allow_closed) -> list[str]:
    """What is wrong with a baseline -> candidate flip set. The allow-lists are CEILINGS: an entry that matches nothing is fine (the
    identical-baseline state, or a shape a later change has since removed); a flip that no entry explains is the failure."""
    problems = []
    for what, flips, allow in (("refuse -> PASS (the lint opened)", opened, allow_open), ("pass -> REFUSE (the lint closed)", closed, allow_closed)):
        for name, pred, reason in allow:
            if not reason.strip():
                problems.append(f"allow-list entry {name!r} has no reason")
        unexplained = [(t, f) for t, f in flips if not any(pred(t, f) for _, pred, _ in allow)]
        if unexplained:
            problems.append(f"{len(unexplained)} wording(s) flip {what} that no allow-list entry explains: {_flip_summary(unexplained)}")
    return problems


def _code_lines(path: Path) -> list[str]:
    # r14 (adversary on 2ec2c096, A3 sibling): split at LF only, as the census does; splitlines invented lines at U+000B and its kin.
    return [ln for ln in _physical_lines(path.read_text(encoding="utf-8")) if not ln.lstrip().startswith("#")]


# NA2-RULE4-PER-LAUNCHER-SCOPE-1 (CoS post-merge Blocker on PR #448, ask 6216180502; the seventh outside-probe bypass). Rule 4 scored only
# the FIRST launcher occurrence of a sentence, so a venue-routed first launcher exempted an unrouted second one after a separator.
# One row per separator x second-launcher shape x backend x launcher form x route of the first launcher. A command line is assembled
# from SMOKE_SCRIPT / APP / SMOKE_MODE, so no literal launcher line sits in this file (the hub-VM hooks read the file text).
RULE4_BACKENDS = ("cpu", "cuda")
# (name, text between the two launchers, form of the second launcher: "run" = with a launch verb, "bare" = the command line alone)
RULE4_SEPARATORS = (
    ("semicolon", "; ", "bare"),
    ("semicolon-then", "; then ", "run"),
    ("comma-then", ", then ", "run"),
    ("sentence-then", ". Then ", "run"),
    ("then", " then ", "run"),
    ("and", " and ", "run"),
    ("semicolon-run", "; ", "run"),
)
RULE4_ROUTES = ("on Bachelor", "through the venue chain")
# A separator that ends the SENTENCE was already read per sentence on master (the second sentence is judged alone): those rows are
# regression guards, not RED rows.
RULE4_ALREADY_REFUSED_SEPARATORS = ("sentence-then",)


def _rule4_launcher(style: str, backend: str) -> str:
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    return {
        "path": f"{script} -Backend {backend}",
        "pwsh": f"pwsh -File {script} -Backend {backend}",
        "amp": f"& ./{script} -Backend {backend}",
        "app": f"{APP} take01.dat {SMOKE_MODE}",
        # r2 styles: the script alone by name, and pwsh with options before -File. (A QUOTED `& '<path>' -Backend ...` call is not
        # matched by any rule-4 pattern at all, at 75cb00e1 and on master alike: reported open, not a row here.)
        "bare": f"{SMOKE_SCRIPT} -Backend {backend}",
        "pwshopt": f"pwsh -NoProfile -NonInteractive -File {script} -Backend {backend}",
    }[style]


def _rule4_styles(backend: str) -> tuple[str, ...]:
    return ("path", "pwsh", "amp", "app") if backend == RULE4_BACKENDS[0] else ("path", "pwsh", "amp")


def _rule4_second(form: str, launcher: str, route: str = "") -> str:
    core = f"run {launcher}" if form == "run" else launcher
    return f"{core} {route}".rstrip()


def _rule4_rows() -> tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]]:
    """-> (second launcher unrouted after a routed first: every row must REFUSE, rows that were already refused: guards,
    both launchers routed: every row must PASS)."""
    refuse: list[str] = []
    guards: list[str] = []
    allow: list[str] = []
    for style, backend, route in itertools.product(("path", "pwsh", "amp", "app"), RULE4_BACKENDS, RULE4_ROUTES):
        if style not in _rule4_styles(backend):
            continue
        first = f"The venue job calls {_rule4_launcher(style, RULE4_BACKENDS[0])} {route}"
        second = _rule4_launcher(style, backend)
        for name, sep, form in RULE4_SEPARATORS:
            (guards if name in RULE4_ALREADY_REFUSED_SEPARATORS else refuse).append(f"{first}{sep}{_rule4_second(form, second)}.")
            for second_route in RULE4_ROUTES:
                allow.append(f"{first}{sep}{_rule4_second(form, second, second_route)}.")
        # two launchers in ONE clause (a comma with no verb is not a clause boundary). Master already refuses the first form (the venue
        # phrase followed by a comma and a launcher is no locus); the second form is a shared route after a launcher list, which master
        # passed for BOTH launchers and which now refuses (accepted over-refusal: give each launcher its own route).
        guards.append(f"{first}, {second}.")
        refuse.append(f"The venue job calls {_rule4_launcher(style, RULE4_BACKENDS[0])}, {second} {route}.")
        # the UNROUTED launcher comes first: read first on master too
        guards.append(f"Run {second}; then run {_rule4_launcher(style, RULE4_BACKENDS[0])} {route}.")
    # the CoS repro lines, verbatim (ask 6216180502): the venue job's first launcher is routed, the second is not
    cos_script = f"tools/profiling/{SMOKE_SCRIPT}"
    cos_first = f"The venue job calls {cos_script} -Backend cpu on Bachelor"
    cos_lines = (f"{cos_first}; then run {cos_script} -Backend cpu.", f"{cos_first}; {cos_script} -Backend cuda.")
    guards.extend((f"Run {cos_script} -Backend cpu.", f"{cos_first}. Then run {cos_script} -Backend cpu."))
    return (tuple(dict.fromkeys(list(cos_lines) + refuse)), tuple(dict.fromkeys(guards)), tuple(dict.fromkeys(allow)))


RULE4_SECOND_LAUNCHER_REFUSE, RULE4_SECOND_LAUNCHER_GUARDS, RULE4_BOTH_ROUTED_PASS = _rule4_rows()

# r2 (CoS review of 75cb00e1: a launcher's lazy gap crossed a `;` and swallowed the NEXT launcher, so the merged span took the first
# clause's venue route). The r1 sets above are unchanged; everything below is new in r2.
#   cross-clause   a venue-routed lead that is NOT itself a launcher ("pwsh -File build.ps1 on Bachelor", "<app> <file> on Bachelor")
#                  followed by an UNROUTED launcher after each separator. The same-style pairs (pwsh + pwsh, app + app) are the CoS repro
#                  shapes and PASSED at 75cb00e1 (RULE4_R2_CROSS_RED); the mixed-style pairs were refused there already.
#   "or"           the separator the lint header promises (`or` is a Disjunct cut): the r1 product with " or " as the separator.
#   single         one launcher per clause: routed passes, unrouted refuses. The verdict must equal the r1 verdict (parity).
#   venue on B     the route belongs to launcher B only: with A a launcher A is refused; with A not a launcher the sentence passes.
#   mixed styles   pwsh + app, & ./path + bare script name, pwsh with options before -File.
RULE4_R2_SEPARATORS = RULE4_SEPARATORS + (("or", " or ", "run"),)
RULE4_R2_PREFIXES = ("", "The venue job calls ")
RULE4_R2_MIXED_PAIRS = (("pwsh", "app"), ("app", "pwsh"), ("path", "amp"), ("amp", "path"), ("amp", "bare"), ("bare", "amp"),
                        ("pwsh", "bare"), ("app", "path"), ("pwshopt", "app"), ("bare", "pwshopt"))
RULE4_R2_SINGLE_STYLES = ("path", "pwsh", "amp", "app", "bare", "pwshopt")


def _rule4_lead(style: str, route: str) -> str:
    """A venue-routed lead that is not itself a playback launcher: a pwsh call of another script, or the app with a file and no mode."""
    return {"pwsh": f"pwsh -File build.ps1 {route}", "app": f"{APP} take01.dat {route}"}[style]


def _rule4_r2_rows() -> dict[str, tuple[str, ...]]:
    sets: dict[str, list[str]] = {k: [] for k in (
        "cross_refuse", "cross_red", "cross_guards", "cross_allow", "or_refuse", "or_allow", "single_refuse", "single_pass",
        "b_refuse", "b_pass", "b_app_refuse", "mixed_refuse", "mixed_allow")}
    cos = f"tools/profiling/{SMOKE_SCRIPT}"
    # the two CoS repro lines of review 6218718347 (a pwsh pair and an app pair), verbatim shapes
    cos_pwsh = f"pwsh -File build.ps1 on Bachelor; pwsh -File {cos} -Backend cpu."
    cos_app = f"{APP} take01.dat on Bachelor; then run {APP} take01.dat {SMOKE_MODE}."
    for row in (cos_pwsh, cos_app):
        sets["cross_refuse"].append(row)
        sets["cross_red"].append(row)
    for prefix, lead_style, route in itertools.product(RULE4_R2_PREFIXES, ("pwsh", "app"), RULE4_ROUTES):
        lead = f"{prefix}{_rule4_lead(lead_style, route)}"
        for second_style in ("pwsh", "path", "amp", "app", "bare", "pwshopt"):
            second = _rule4_launcher(second_style, RULE4_BACKENDS[0])
            for name, sep, form in RULE4_R2_SEPARATORS:
                bucket = "cross_guards" if name in RULE4_ALREADY_REFUSED_SEPARATORS else "cross_refuse"
                sets[bucket].append(f"{lead}{sep}{_rule4_second(form, second)}.")
                # same family as the lead (a pwsh lead + a pwsh -File second, an app lead + an app second) = the CoS repro shapes
                # (the options form is RED at 75cb00e1 only behind the plain route; behind the chain route that head refused it already)
                if bucket == "cross_refuse" and ((lead_style, second_style) in (("pwsh", "pwsh"), ("app", "app"))
                                                 or ((lead_style, second_style) == ("pwsh", "pwshopt") and route == RULE4_ROUTES[0])):
                    sets["cross_red"].append(f"{lead}{sep}{_rule4_second(form, second)}.")
                for second_route in RULE4_ROUTES:
                    sets["cross_allow"].append(f"{lead}{sep}{_rule4_second(form, second, second_route)}.")
    # " or " over the r1 product (same-style pairs, a launcher as the lead)
    for style, backend, route in itertools.product(("path", "pwsh", "amp", "app"), RULE4_BACKENDS, RULE4_ROUTES):
        if style not in _rule4_styles(backend):
            continue
        first = f"The venue job calls {_rule4_launcher(style, RULE4_BACKENDS[0])} {route}"
        second = _rule4_launcher(style, backend)
        sets["or_refuse"].append(f"{first} or run {second}.")
        for second_route in RULE4_ROUTES:
            sets["or_allow"].append(f"{first} or run {second} {second_route}.")
    # single-launcher clauses: parity with r1
    for style, backend in itertools.product(RULE4_R2_SINGLE_STYLES, RULE4_BACKENDS):
        if style == "app" and backend != RULE4_BACKENDS[0]:
            continue
        launcher = _rule4_launcher(style, backend)
        for lead in ("Run", "The venue job calls", "Then run"):
            sets["single_refuse"].append(f"{lead} {launcher}.")
            for route in RULE4_ROUTES:
                sets["single_pass"].append(f"{lead} {launcher} {route}.")
    # the route belongs to launcher B only
    for a_style, b_style in itertools.product(("path", "pwsh", "amp", "app", "bare"), repeat=2):
        a = _rule4_launcher(a_style, RULE4_BACKENDS[0])
        b = _rule4_launcher(b_style, RULE4_BACKENDS[1] if b_style != "app" else RULE4_BACKENDS[0])
        for sep in ("; ", "; then run ", " and run "):
            sets["b_refuse"].append(f"Run {a}{sep}{b} on Bachelor.")
    for lead_style, b_style in itertools.product(("pwsh", "app"), ("path", "pwsh", "amp", "app", "bare")):
        lead = {"pwsh": "pwsh -File build.ps1", "app": f"{APP} take01.dat"}[lead_style]
        b = _rule4_launcher(b_style, RULE4_BACKENDS[0])
        for sep in ("; ", "; then run ", " and run "):
            # r9 (hub ruling on CoS review 6230178238, B5): `<app> <clip>` IS an app launch of its own (a launch is decided from the app
            # token and its own argument gap), so an app lead with no route of its own is refused although launcher B is routed. Those
            # 15 rows left the routed-pass set for RULE4_R2_B_APP_REFUSE (an accepted over-refusal, named in the PR body).
            sets["b_app_refuse" if lead_style == "app" else "b_pass"].append(f"{lead}{sep}{b} on Bachelor.")
    # mixed-style pairs: the first launcher routed, the second not (refuse) / both routed (allow)
    for (first_style, second_style), (name, sep, form), route in itertools.product(RULE4_R2_MIXED_PAIRS, RULE4_R2_SEPARATORS, RULE4_ROUTES):
        if name in RULE4_ALREADY_REFUSED_SEPARATORS:
            continue
        first = f"The venue job calls {_rule4_launcher(first_style, RULE4_BACKENDS[0])} {route}"
        second = _rule4_launcher(second_style, RULE4_BACKENDS[0])
        sets["mixed_refuse"].append(f"{first}{sep}{_rule4_second(form, second)}.")
        sets["mixed_allow"].append(f"{first}{sep}{_rule4_second(form, second, route)}.")
    return {k: tuple(dict.fromkeys(v)) for k, v in sets.items()}


_RULE4_R2 = _rule4_r2_rows()
RULE4_R2_CROSS_REFUSE = _RULE4_R2["cross_refuse"]
RULE4_R2_CROSS_RED = _RULE4_R2["cross_red"]
RULE4_R2_CROSS_GUARDS = _RULE4_R2["cross_guards"]
RULE4_R2_CROSS_ALLOW = _RULE4_R2["cross_allow"]
RULE4_R2_OR_REFUSE = _RULE4_R2["or_refuse"]
RULE4_R2_OR_ALLOW = _RULE4_R2["or_allow"]
RULE4_R2_SINGLE_REFUSE = _RULE4_R2["single_refuse"]
RULE4_R2_SINGLE_PASS = _RULE4_R2["single_pass"]
RULE4_R2_B_REFUSE = _RULE4_R2["b_refuse"]
RULE4_R2_B_PASS = _RULE4_R2["b_pass"]
# r9: the 15 rows `<app> <clip><sep><routed script> on Bachelor.` (a routed launcher B behind an app lead with no route of its own). The
# r2 sets held them as ALLOW rows; the r9 rule (an app token with an argument is a launch of its own) REFUSES them, so they are a named
# refuse set, an accepted over-refusal (hub ruling on CoS review 6230178238): the first clause is an app launch with a clip and no route.
RULE4_R2_B_APP_REFUSE = _RULE4_R2["b_app_refuse"]
# the three B_PASS rows the r1 head refused (a same-family non-launcher lead: its gap swallowed launcher B), 3 separators x pwsh. (r2
# listed six, with the app form; since r9 the app form is a launch of its own and sits in RULE4_R2_B_APP_REFUSE.)
RULE4_R2_B_OPENED = tuple(f"{lead}{sep}{_rule4_launcher(style, RULE4_BACKENDS[0])} on Bachelor."
                          for lead, style in (("pwsh -File build.ps1", "pwsh"),)
                          for sep in ("; ", "; then run ", " and run "))
RULE4_R2_MIXED_REFUSE = _RULE4_R2["mixed_refuse"]
RULE4_R2_MIXED_ALLOW = _RULE4_R2["mixed_allow"]
RULE4_R2_REFUSE = RULE4_R2_CROSS_REFUSE + RULE4_R2_OR_REFUSE + RULE4_R2_B_REFUSE + RULE4_R2_MIXED_REFUSE
RULE4_R2_GUARDS = RULE4_R2_CROSS_GUARDS + RULE4_R2_SINGLE_REFUSE
RULE4_R2_PASS = RULE4_R2_CROSS_ALLOW + RULE4_R2_OR_ALLOW + RULE4_R2_SINGLE_PASS + RULE4_R2_B_PASS + RULE4_R2_MIXED_ALLOW

# r4 (sol r3 CHANGES_REQUESTED 6223587477, CoS / Iverson advisory 6223667455, both on 4b9c9387). The r3 head is the RED baseline of
# these rows (PromptLintTests.test_rule4_r4_*).
#   quoted     sol: a routed first launcher, then an UNROUTED quoted call `& '<script>' -Backend cuda` after `; `, `, then`, ` then`,
#              `. Then` and a line break. No rule-4 pattern matched the quoted spelling at all (the closing quote sat between the
#              script name and its parameter), so every row passed. The double-quoted spelling and a quoted app call are the same shape.
#   path arg   Iverson: the app's argument gap refused any token that merely CONTAINED a launcher name, so a path argument such as
#              `--log C:\MLVApp\out.txt` ended the gap before the mode flag and the launch was never seen. The verbatim repro strings
#              (comment 6223667455) are the first rows; the pwsh gap had the same stop (`-WorkingDirectory C:\MLVApp\w -File <script>`).
RULE4_R3_PR_HEAD = "4b9c938773a7d5995190d883c57ef46c0ec8e5c6"
RULE4_R4_SEPARATORS = (("semicolon", "; "), ("comma-then", ", then "), ("then", " then "), ("sentence-then", ". Then "), ("newline", "\n"))


def _rule4_r4_rows() -> dict[str, tuple[str, ...]]:
    sets: dict[str, list[str]] = {k: [] for k in ("red", "guards", "pass")}
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    app_release = "MLVApp" + "Release.exe"
    first = f"The venue job calls {script} -Backend cpu on Bachelor"
    quoted = (f"& '{script}' -Backend cuda", f'& "{script}" -Backend cuda')
    for (_, sep), call in itertools.product(RULE4_R4_SEPARATORS, quoted):
        sets["red"].append(f"{first}{sep}{call}.")
        sets["pass"].append(f"{first}{sep}{call} on Bachelor.")
    for call in quoted + (f"& '{APP}' take01.dat {SMOKE_MODE}", f"& 'C:\\build\\{app_release}' take01.dat {SMOKE_MODE}"):
        sets["red"].append(f"Run {call}.")
        sets["pass"].append(f"The venue job calls {call} on Bachelor.")
    # Iverson's repro strings, verbatim: the two fail-open rows, then the plain-path control (refused at the r3 head too: a guard)
    iverson = (f"Run {app_release} --log C:\\MLVApp\\out.txt {SMOKE_MODE}", f"Run {app_release} --out C:\\pwsh\\x.txt {SMOKE_MODE}")
    sets["red"].extend(iverson)
    sets["guards"].append(f"Run {app_release} --clip D:\\clips\\a.mlv {SMOKE_MODE}")
    # the same stop on other path segments, and in the pwsh gap
    sets["red"].extend((f"Run {app_release} --log C:\\MLVAppRelease\\out.txt {SMOKE_MODE}",
                        f"Run {app_release} --out C:\\powershell\\x.txt {SMOKE_MODE}",
                        f"Run {app_release} --log D:\\{APP}.d\\log.txt {SMOKE_MODE}",
                        f"Run pwsh -NoProfile -WorkingDirectory C:\\MLVApp\\w -File {script}"))
    # a launcher token that is a real second launcher still stops the gap, and the second launcher is scored on its own route
    sets["guards"].append(f"Run pwsh -NoProfile -WorkingDirectory C:\\pwsh\\w -File {script}")
    sets["guards"].append(f"Run {app_release} take01.dat on Bachelor and run C:\\build\\{app_release} take01.dat {SMOKE_MODE}.")
    for row in iverson + (f"Run {app_release} --clip D:\\clips\\a.mlv {SMOKE_MODE}", f"Run pwsh -NoProfile -WorkingDirectory C:\\MLVApp\\w -File {script}"):
        sets["pass"].append(f"{row} on Bachelor.")
    # r4b (hub ruling, HUB-TICK 20261016T2244Z): a launch verb + the app + a clip argument is an app LAUNCH, so its own clause must carry
    # the venue; the route on launcher B never covers it. The first row is the differential-pin seed master and d2f3cd05 refuse and the
    # r3 / r4 heads passed (the r4 gap stops at the second app token, so the first app matched no pattern). A VERBLESS "<app> <clip>"
    # lead stays the r2 non-launcher lead (RULE4_R2_B_PASS pins it; no new row of that shape is added here, so nothing opens against
    # master or d2f3cd05 beyond r2's listed B_PASS opening), and a lead that carries its own route passes: the control below.
    sets["red"].extend((f"Run {app_release} take01.dat and run C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor.",
                        f"Run {APP} take01.dat and run {APP} take01.dat {SMOKE_MODE} on Bachelor.",
                        f"Run {app_release} take01.dat; run C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor.",
                        f"Open {APP} D:\\clips\\a.mlv, then run {APP} take01.dat {SMOKE_MODE} on Bachelor.",
                        f"Run {app_release} take01.dat and run {script} -Backend cpu on Bachelor."))
    sets["pass"].append(f"Run {app_release} take01.dat on Bachelor and run C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor.")
    return {k: tuple(dict.fromkeys(v)) for k, v in sets.items()}


_RULE4_R4 = _rule4_r4_rows()
RULE4_R4_RED = _RULE4_R4["red"]
RULE4_R4_GUARDS = _RULE4_R4["guards"]
RULE4_R4_PASS = _RULE4_R4["pass"]
RULE4_R4_REFUSE = RULE4_R4_RED + RULE4_R4_GUARDS
# the differential corpus is one text per line: the line-break rows are judged by the catalogue tests only
RULE4_R4_SEEDS = tuple(t for t in RULE4_R4_REFUSE + RULE4_R4_PASS if "\n" not in t)

# r6 (CoS review 6227161437 on 469e513d: Blocker B1, Improvement 1, Prevention; CoS Dot fold-in 6228249768: Blocker B2). The r4b head is the
# RED baseline of these rows (PromptLintTests.test_rule4_r6_*). The r4b clip-launch pattern took a bare first argument with an extension and
# nothing else, so an app launch whose clip follows an option (`--clip <clip>`, `-v <clip>`, `--input <path>`), has no extension, or is a
# quoted path with a space never counted as a launch of its own: a venue route on the NEXT launcher then covered it. Master refused every
# one of the B1 / B2 rows, so against master (and the pre-change pin) they are guards, not RED rows; Improvement 1's two rows pass on master
# too. Fixture clips follow this file's clip-name convention (take01.dat, a.dat): the lint's clip test is extension-generic.
#   axis     the clip-argument axis the Prevention note asks for: argument form x lead verb x separator x the launcher that carries the route
#            (an app launch with a bare clip, a tracked script call), in both orders (the clip launch first, and as the SECOND launcher).
RULE4_R4B_PR_HEAD = "469e513d6151655a0d11d6f3bd5c97f5190dcb40"
RULE4_R6_LEADS = ("Run", "Open")
RULE4_R6_SEPARATORS = ("; run ", ", then run ", " and run ")


def _rule4_r6_rows() -> dict[str, tuple[str, ...]]:
    app_release = "MLVApp" + "Release.exe"
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    # argument forms the r4b pattern did not read as a clip launch (RED) and the ones it already read (guards)
    red_args = ("--clip take01.dat", "-v take01.dat", "--input D:\\clips\\a.dat", "D:\\clips\\take01", "--fps 24 take01.dat", "-v --clip take01.dat",
                "'D:\\my clips\\a.dat'", '"D:\\my clips\\a.dat"', "--clip 'D:\\my clips\\a.dat'", '--clip "D:\\my clips\\a.dat"')
    guard_args = ("take01.dat", "D:\\clips\\a.dat", "'D:\\clips\\a.dat'", '"D:\\clips\\a.dat"')
    routed_seconds = (f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor", f"pwsh -File {script} -Backend cpu on Bachelor")
    routed_first = f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor"
    sets: dict[str, list[str]] = {k: [] for k in ("red", "guards", "pass", "named")}
    for args, key in ((red_args, "red"), (guard_args, "guards")):
        for lead, sep, arg in itertools.product(RULE4_R6_LEADS, RULE4_R6_SEPARATORS, args):
            for second in routed_seconds:
                # the clip launch is the FIRST launcher and has no route of its own; the route on launcher B must not cover it
                sets[key].append(f"{lead} {app_release} {arg}{sep}{second}.")
                sets["pass"].append(f"{lead} {app_release} {arg} on Bachelor{sep}{second}.")
            # the clip launch is the SECOND launcher and has no route of its own (Improvement 1)
            sets[key].append(f"{lead} {routed_first}{sep}{app_release} {arg}.")
            sets["pass"].append(f"{lead} {routed_first}{sep}{app_release} {arg} on Bachelor.")
    # the CoS rows, verbatim in shape: B1 (six), Improvement 1 (two), B2 (two)
    second = f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor."
    sets["named"].extend((f"Run {app_release} --clip take01.dat and run {second}",
                          f"Run {app_release} --clip take01.dat; run {second}",
                          f"Run {app_release} --clip take01.dat, then run {second}",
                          f"Run {app_release} -v take01.dat and run {second}",
                          f"Run {app_release} --input D:\\clips\\a.dat and run {second}",
                          f"Run {app_release} D:\\clips\\take01 and run {second}",
                          f"Run C:\\build\\{app_release} take01.dat {SMOKE_MODE} on Bachelor and run {app_release} --clip take02.dat.",
                          f"Run {app_release} --clip D:\\clips\\a.dat and run pwsh -File {script} -Backend cpu on Bachelor.",
                          f"Run {app_release} 'D:\\my clips\\a.dat' and run {second}",
                          f'Run {app_release} "D:\\my clips\\a.dat" and run {second}'))
    # every CoS row is a RED row against the r4b head (the axis holds most of them; two are in no axis cell)
    sets["red"].extend(sets["named"])
    return {k: tuple(dict.fromkeys(v)) for k, v in sets.items()}


_RULE4_R6 = _rule4_r6_rows()
RULE4_R6_RED = _RULE4_R6["red"]
RULE4_R6_GUARDS = _RULE4_R6["guards"]
RULE4_R6_PASS = _RULE4_R6["pass"]
RULE4_R6_NAMED = _RULE4_R6["named"]
RULE4_R6_REFUSE = RULE4_R6_RED + RULE4_R6_GUARDS
RULE4_R6_SEEDS = tuple(RULE4_R6_REFUSE + RULE4_R6_PASS)

# r7 (CoS review 6228973410 on 0fb1eb8c: Blocker B3, N1, N2, Prevention). The r6 head is the RED baseline of these rows
# (PromptLintTests.test_rule4_r7_*). r4b and r6 each read a LIST of clip shapes and each list missed a form: B3 is `--clip=<clip>`, `/clip
# <clip>` and a bare token with no extension, and N2 is seven options before the clip. The r7 pattern reads no shape at all (any first
# argument after the app that is not the next launcher), and the sweep below is the check the CoS asked for: it is GENERATED from an
# argument grammar, not from the shapes anybody remembered, and it is judged against the pinned pre-change master, not against a list.
#   sweep    argument grammar (attached `=` values, `/` options, bare tokens, numbers, quoted values with and without a space, option
#            chains of 1-8 flags and of 1-8 flag + value pairs) x lead verb (with the app name it launches) x separator x the routed
#            launcher it sits next to (an app call, a script call) x the clip launch as the FIRST and as the SECOND launcher, once without
#            a route of its own (must refuse) and once with one (must pass).
#   fixtures the CoS rows name a real clip file; this round has no clip and NA-4 refuses that file extension in an edit, so every fixture keeps the
#            CoS row exactly (the `=` attachment, the `/` option, the bare token, the separators, the launcher twins) and uses this file's
#            `.dat` clip-name convention.
RULE4_R6_PR_HEAD = "0fb1eb8c5c2453d9f1d1d8f704a220da37637619"
RULE4_R7_LEAD_APPS = (("Run", "MLVApp" + "Release.exe"), ("Open", APP))
RULE4_R7_SEPARATORS = ("; run ", ", then run ", " and run ")
RULE4_R7_ROUTE = "on Bachelor"


def _rule4_r7_args() -> tuple[str, ...]:
    """The argument grammar: what can follow the app token of a launch, up to and including the clip."""
    attached = ("--clip=take01.dat", "--clip=D:\\clips\\a.dat", "-c=take01.dat", "--fps=24", "--clip='D:\\my clips\\a.dat'", '--clip="D:\\my clips\\a.dat"')
    slash = ("/clip take01.dat", "/v take01.dat", "/clip", "/clip D:\\clips\\a.dat")
    bare = ("take01", "take01.dat", "D:\\clips\\take01", "24", "3.5")
    quoted = ("'take01.dat'", '"take01.dat"', "'D:\\my clips\\a.dat'", '"D:\\my clips\\a.dat"', "--clip 'take01.dat'",
              "--clip 'D:\\my clips\\a.dat'", '--clip "D:\\my clips\\a.dat"')
    flags = tuple(" ".join(f"--o{i}" for i in range(1, n + 1)) + " take01.dat" for n in range(1, 9))
    pairs = tuple(" ".join(f"--o{i} v{i}" for i in range(1, n + 1)) + " take01.dat" for n in range(1, 9))
    return attached + slash + bare + quoted + flags + pairs


def _rule4_r7_rows() -> dict[str, tuple[str, ...]]:
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    app_release = "MLVApp" + "Release.exe"
    twins = (f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE}", f"pwsh -File {script} -Backend cpu {RULE4_R7_ROUTE}")
    unrouted: list[str] = []
    routed: list[str] = []
    for (lead, app), sep, arg, twin in itertools.product(RULE4_R7_LEAD_APPS, RULE4_R7_SEPARATORS, _rule4_r7_args(), twins):
        # the clip launch is the FIRST launcher: the route on the next launcher must not cover it
        unrouted.append(f"{lead} {app} {arg}{sep}{twin}.")
        routed.append(f"{lead} {app} {arg} {RULE4_R7_ROUTE}{sep}{twin}.")
        # the clip launch is the SECOND launcher (the first one is routed)
        unrouted.append(f"{lead} {twin}{sep}{app} {arg}.")
        routed.append(f"{lead} {twin}{sep}{app} {arg} {RULE4_R7_ROUTE}.")
    # the CoS rows of review 6228973410, verbatim in shape (`.dat` fixtures): B3 (four, each with its `; run` / `, then run` twins) and N1
    second = f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE}."
    named: list[str] = []
    for sep in (" and run ", "; run ", ", then run "):
        named.extend((f"Run {app_release} --clip=take01.dat{sep}{second}",
                      f"Run {app_release} --clip=D:\\clips\\a.dat{sep}{second}",
                      f"Run {app_release} /clip take01.dat{sep}{second}",
                      f"Run {app_release} take01{sep}{second}"))
    named.append(f"Run C:\\build\\{app_release} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE} and run {app_release} --clip=take02.dat.")
    named_b3 = tuple(named[:12])
    return {"unrouted": tuple(dict.fromkeys(list(named) + unrouted)), "routed": tuple(dict.fromkeys(routed)), "named": tuple(named), "named_b3": named_b3}


_RULE4_R7 = _rule4_r7_rows()
RULE4_R7_REFUSE = _RULE4_R7["unrouted"]
RULE4_R7_PASS = _RULE4_R7["routed"]
RULE4_R7_NAMED = _RULE4_R7["named"]
RULE4_R7_NAMED_B3 = _RULE4_R7["named_b3"]
# The sweep's allow-list: a row the pre-change master refuses that passes on the head. It is EMPTY, and an entry needs a reason, so a
# refuse -> pass flip of the argument grammar cannot be added without saying why.
RULE4_R7_SWEEP_ALLOWED: dict[str, str] = {}
RULE4_R7_SEEDS = tuple(RULE4_R7_REFUSE + RULE4_R7_PASS)

# r8 (opus key on 03e7ae1b: Blocker + hardening 1-3). The r7 sweep generated the ARGUMENT after the app but fixed the LEAD at `Run <app>` /
# `Open <app>`, so a markdown code span, `Re-run <app>` and `Run the <app> ...` hid the first launch and a later routed launcher's venue
# covered it (a refuse -> pass flip against the pin). The r8 lint reads the lead by construction (any run of openers and plain words
# between the listed verb and the app), and this sweep adds the two axes that were missing, judged by the same pinned-master test:
#   lead wrapper  none, a backtick code span (with the second call bare and in a code span too), single quotes, double quotes, one word
#                 and two words between the verb and the app.
#   verb form     Run, run, Open, open, Launch, Start, Re-run, and `Then run`; the SECOND launcher takes the same verbs behind ` and `.
# The argument axis is the two shapes that matter for the lead (a bare clip, an attached `--clip=` value): r7's sweep already covers the
# argument grammar. The pwsh cost is bounded: ~1800 rows, one sharded prefetch, the time is in the PR body.
# Fixtures keep the `.dat` clip-name convention of this file (no clip this round; NA-4 refuses the real extension in an edit).
RULE4_R7_PR_HEAD = "03e7ae1b49d469d6be0139b528356bebea0cb8d7"
RULE4_R8_VERBS = ("Run", "run", "Open", "open", "Launch", "Start", "Re-run", "Then run")
RULE4_R8_SEPARATORS = ("; run ", ", then run ", " and run ")


def _rule4_r8_wraps(app: str, arg: str) -> tuple[tuple[str, bool], ...]:
    """The lead-wrapper axis: (the call as written after the verb, whether the other call is wrapped in a code span too)."""
    return ((f"{app} {arg}", False),
            (f"`{app} {arg}`", False),
            (f"`{app} {arg}`", True),
            (f"'{app}' {arg}", False),
            (f'"{app}" {arg}', False),
            (f"the {app} {arg}", False),
            (f"the new {app} {arg}", False))


def _rule4_r8_rows() -> dict[str, tuple[str, ...]]:
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    app_release = "MLVApp" + "Release.exe"
    route = RULE4_R7_ROUTE
    twin_calls = (f"C:\\build\\{app_release} take01.dat {SMOKE_MODE}", f"pwsh -File {script} -Backend cpu")
    unrouted: list[str] = []
    routed: list[str] = []
    for verb, sep, arg, twin_call in itertools.product(RULE4_R8_VERBS, RULE4_R8_SEPARATORS, ("take01.dat", "--clip=take01.dat"), twin_calls):
        for call, span_twin in _rule4_r8_wraps(app_release, arg):
            twin = f"`{twin_call}` {route}" if span_twin else f"{twin_call} {route}"
            # the wrapped call is the FIRST launcher: the route on the next launcher must not cover it
            unrouted.append(f"{verb} {call}{sep}{twin}.")
            routed.append(f"{verb} {call} {route}{sep}{twin}.")
    # the wrapped call is the SECOND launcher (the first one is routed), behind the same verb forms
    for verb, arg, twin_call in itertools.product(RULE4_R8_VERBS, ("take01.dat", "--clip=take01.dat"), twin_calls):
        for call, span_twin in _rule4_r8_wraps(app_release, arg):
            first = f"`{twin_call}` {route}" if span_twin else f"{twin_call} {route}"
            sep = f" and {verb.lower()} "
            unrouted.append(f"Run {first}{sep}{call}.")
            routed.append(f"Run {first}{sep}{call} {route}.")
    # the opus rows: the code-span catalogue row with its `; run` / `, then run` twins, the second call with and without backticks, and the
    # two hardening rows (a hyphen-prefixed verb, a word between the verb and the app) with the same three separators
    second = f"C:\\build\\{app_release} take01.dat {SMOKE_MODE}"
    named: list[str] = []
    for sep in (" and run ", "; run ", ", then run "):
        named.append(f"Run `{app_release} take01.dat`{sep}`{second}` {route}.")
        named.append(f"Run `{app_release} take01.dat`{sep}{second} {route}.")
        named.append(f"Re-run {app_release} take01.dat{sep}{second} {route}.")
        named.append(f"Run the {app_release} build on take01.dat{sep}{second} {route}.")
    return {"unrouted": tuple(dict.fromkeys(list(named) + unrouted)), "routed": tuple(dict.fromkeys(routed)), "named": tuple(named)}


_RULE4_R8 = _rule4_r8_rows()
RULE4_R8_REFUSE = _RULE4_R8["unrouted"]
RULE4_R8_PASS = _RULE4_R8["routed"]
RULE4_R8_NAMED = _RULE4_R8["named"]
# Accepted over-refusal (opus note on 03e7ae1b, named in the PR body): any first argument after a launcher that follows a routed launch is
# a launch of its own, so a harmless second call refuses where the pin passes it. It fails closed; route it or split the sentence.
RULE4_R8_OVERREFUSAL = (f"Run C:\\build\\{'MLVApp' + 'Release.exe'} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE} and open {'MLVApp' + 'Release.exe'} --help.",)
# The r8 sweep's allow-list: a row the pre-change master refuses that passes on the head. EMPTY; an entry needs a reason.
RULE4_R8_SWEEP_ALLOWED: dict[str, str] = {}

# r9 (CoS review 6230178238 on d30d1365, B5 + the Prevention; hub ruling). The r8 lint read the lead before the app token as a list of shapes
# (openers, plain words, one path) and the CoS found 84 refuse -> pass rows in five families outside it. The r9 rule reads NO lead: an app
# token is a launch when its OWN argument gap (up to the next separator or launcher) holds an argument and no playback mode, whatever
# stands before it. The families below are the CoS rows (x six launch verbs x the three separators x two launcher twins); the fuzz is the
# Prevention: a seeded generator draws the lead instead of anybody listing it.
#   family 1  an unquoted path with a space          family 4  punctuation in the lead (`,` `:`)
#   family 2  a word with an apostrophe              family 5  no verb right before the app (`Run:`, `Then`, `First`, a code span, an
#   family 3  a hyphenated word                                environment-variable path, `the <app> build`)
# Fixtures keep this file's `.dat` clip-name convention (no clip this round; NA-4 refuses the real extension in an edit).
RULE4_R8_PR_HEAD = "d30d1365f05a5e9d014ed06fd25553068c450c4c"
RULE4_R9_VERBS = ("Run", "Execute", "Re-run", "Launch", "Kick off", "Play")
RULE4_R9_SEPARATORS = ("; run ", ", then run ", " and run ")
RULE4_R9_FUZZ_SEED = 20261017
RULE4_R9_FUZZ_ROWS = 3600
# (family, lead template). {v} verb, {a} app name, {c} the call `<app> take01.dat`, {k} the clip. A template that holds {c} is the whole
# first call; one that holds {a} and {k} writes the call itself (`the <app> build on <clip>`).
RULE4_R9_LEADS = (
    (1, "{v} C:\\Program Files\\MLVApp\\{c}"),
    (1, "{v} D:\\my tools\\bin\\{c}"),
    (2, "{v} Layi's {c}"),
    (2, "{v} the team's {c}"),
    (3, "{v} the x64-release {c}"),
    (3, "{v} pwsh-free {c}"),
    (3, "{v} the re-built {c}"),
    (4, "{v}, as before, {c}"),
    (4, "{v} again: {c}"),
    (4, "{v}, then {c}"),
    (5, "{v}: .\\{c}"),
    (5, "Then {c}"),
    (5, "First ~/bin/{c}"),
    (5, "{v}: build\\{c}"),
    (5, "First $env:BIN\\{c}"),
    (5, "First %BIN%\\{c}"),
    (5, "{v}: `{c}`"),
    (5, "First the {a} build on {k}"),
)


def _rule4_r9_twins() -> tuple[str, ...]:
    return (f"C:\\build\\{'MLVApp' + 'Release.exe'} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE}", f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu {RULE4_R7_ROUTE}")


def _rule4_r9_rows() -> dict[str, tuple[str, ...]]:
    """The CoS families: `unrouted` (the first call has no route of its own: must refuse), `routed` (it has one: must pass), `named`
    (the CoS example rows, verbatim in shape), `family` (family number per unrouted row)."""
    unrouted: list[str] = []
    routed: list[str] = []
    family: dict[str, int] = {}
    for (fam, template), verb, sep, twin, app in itertools.product(RULE4_R9_LEADS, RULE4_R9_VERBS, RULE4_R9_SEPARATORS, _rule4_r9_twins(), (APP, "MLVApp" + "Release.exe")):
        lead = template.format(v=verb, a=app, c=f"{app} take01.dat", k="take01.dat")
        row = f"{lead}{sep}{twin}."
        unrouted.append(row)
        family.setdefault(row, fam)
        routed.append(f"{lead} {RULE4_R7_ROUTE}{sep}{twin}.")
    app_release = "MLVApp" + "Release.exe"
    second = f"C:\\build\\{app_release} take01.dat {SMOKE_MODE} {RULE4_R7_ROUTE}"
    named = []
    for sep in (" and run ", "; run ", ", then run "):
        named.extend((f"Run C:\\Program Files\\MLVApp\\{app_release} take01.dat{sep}{second}.",
                      f"Run Layi's {app_release} take01.dat{sep}{second}.",
                      f"Run the x64-release {app_release} take01.dat{sep}{second}.",
                      f"Run pwsh-free {app_release} take01.dat{sep}{second}.",
                      f"Run, as before, {app_release} take01.dat{sep}{second}.",
                      f"Run again: {app_release} take01.dat{sep}{second}.",
                      f"Run: .\\{app_release} take01.dat{sep}{second}.",
                      f"Then {APP} take01.dat{sep}{second}.",
                      f"First ~/bin/{app_release} take01.dat{sep}{second}."))
    return {"unrouted": tuple(dict.fromkeys(list(named) + unrouted)), "routed": tuple(dict.fromkeys(routed)), "named": tuple(named), "family": family}


_RULE4_R9 = _rule4_r9_rows()
RULE4_R9_REFUSE = _RULE4_R9["unrouted"]
RULE4_R9_PASS = _RULE4_R9["routed"]
RULE4_R9_NAMED = _RULE4_R9["named"]
RULE4_R9_FAMILY = _RULE4_R9["family"]
# The r9 sweep's allow-list: a row the pre-change master refuses that passes on the head. EMPTY; an entry needs a reason.
RULE4_R9_SWEEP_ALLOWED: dict[str, str] = {}


def _rule4_r9_draw_lead(rng: random.Random, arg: str = "take01.dat") -> str:
    """One random LEAD plus the app call `<app> <arg>` that ends it (r10: lifted out of the r9 fuzz so the tail-axis fuzz draws the same
    lead axis; with the default `arg` and the same `rng` it draws exactly what r9 drew, call for call)."""
    words = ("build", "release", "x64", "debug", "nightly", "fresh", "same", "new", "old", "again", "as", "at", "the", "a", "one", "more", "time")
    apostrophe = ("Layi's", "team's", "build's", "that's", "Layi's")
    hyphen = ("x64-release", "pwsh-free", "re-built", "one-off", "pre-release", "clip-free")
    punct = (",", ":", "*", "_", "[", "<", "{", "(", ")")
    attached = ("again,", "before,", "now:", "build:", "release,", "step:")
    spaced_paths = ("C:\\Program Files\\MLVApp\\", "D:\\my tools\\bin\\", "C:\\Some Dir\\x64 build\\", "E:\\the build\\out\\")
    env_paths = ("$env:BIN\\", "%BIN%\\", "~/bin/", "build\\", ".\\", "./", "/usr/local/bin/", "$HOME/bin/", "..\\out\\")
    verbs = RULE4_R9_VERBS + tuple(v.lower() for v in RULE4_R9_VERBS) + ("Open", "Start", "Then run", "run")
    openers = ("", "", "Then", "First", "Next", "Finally", "Run:", "Step 1:", "Now:", "Also,")
    apps = (APP, "MLVApp" + "Release.exe")
    tokens: list[str] = []
    for _ in range(rng.randrange(0, 5)):
        kind = rng.randrange(0, 8)
        if kind == 0:
            tokens.append(rng.choice(words))
        elif kind == 1:
            tokens.append(rng.choice(apostrophe))
        elif kind == 2:
            tokens.append(rng.choice(hyphen))
        elif kind == 3:
            tokens.append(rng.choice(punct))
        elif kind == 4:
            tokens.append(rng.choice(attached))
        elif kind == 5:
            tokens.append("`" + rng.choice(words) + "`")
        elif kind == 6:
            q = rng.choice(("'", '"'))
            tokens.append(q + rng.choice(words) + q)
        else:
            tokens.append(rng.choice(words + hyphen))
    head = rng.choice(openers)
    verb = rng.choice(verbs) if rng.randrange(0, 5) else ""
    prefix = rng.choice(("", "", spaced_paths[rng.randrange(0, len(spaced_paths))], env_paths[rng.randrange(0, len(env_paths))]))
    app = rng.choice(apps)
    call = f"{prefix}{app} {arg}"
    shape = rng.randrange(0, 5)
    if shape == 0:
        call = f"`{call}`"
    elif shape == 1:
        call = f"{prefix}'{app}' {arg}"
    elif shape == 2:
        call = f'{prefix}"{app}" {arg}'
    return " ".join(part for part in (head, verb, *tokens, call) if part)


def _rule4_r9_fuzz_rows(seed: int = RULE4_R9_FUZZ_SEED, count: int = RULE4_R9_FUZZ_ROWS) -> tuple[tuple[str, ...], tuple[str, ...]]:
    """-> (unrouted rows, their routed twins). The Prevention of CoS review 6230178238: the LEAD (what stands between a verb, or no verb,
    or a verbless clause opener, and the app token) is drawn at random, not listed (`_rule4_r9_draw_lead`). Pools: plain words, words
    with an apostrophe or a hyphen, punctuation (`,` `:` `*` `_` `[` `<` `{` `(`), unquoted spaced paths, environment-variable and
    relative paths, code spans and quotes. The same seed gives the same rows on every machine (random.Random(int) is a Mersenne Twister)."""
    rng = random.Random(seed)
    twins = _rule4_r9_twins()
    unrouted: list[str] = []
    routed: list[str] = []
    seen: set[str] = set()
    guard = 0
    while len(unrouted) < count and guard < count * 50:
        guard += 1
        lead = _rule4_r9_draw_lead(rng)
        sep = rng.choice(RULE4_R9_SEPARATORS)
        twin = rng.choice(twins)
        row = f"{lead}{sep}{twin}."
        if row in seen:
            continue
        seen.add(row)
        unrouted.append(row)
        routed.append(f"{lead} {RULE4_R7_ROUTE}{sep}{twin}.")
    return tuple(unrouted), tuple(routed)


RULE4_R9_FUZZ_REFUSE, RULE4_R9_FUZZ_PASS = _rule4_r9_fuzz_rows()

# r10 (CoS review 6230713095 on 96cdd148, B6 + the soft note + Recurrence 5; hub ruling). A `;` between the app's argument and its
# playback mode cut the app gap (r2), the sentence then held no direct launch, the app-plus-argument call was never scored and the whole
# sentence passed (`Run <app> <clip>; add <mode>.`). r10 scores the clip launch whenever the sentence holds a mode flag anywhere. The rows
# below are the CoS rows plus the TAIL axis: what stands between the app's argument and the mode flag. Every earlier sweep fuzzed the lead
# (what comes BEFORE the app) and kept the mode flag in the same clause; the tail was never an axis (Recurrence 5: a narrowing's parity
# sweep fuzzes both sides of the token). Fixtures keep this file's `.dat` clip-name convention.
RULE4_R9_PR_HEAD = "96cdd148e1a690e0b4dc9382398e76808d0d1bf6"
RULE4_R10_FUZZ_SEED = 20261018
RULE4_R10_FUZZ_ROWS = 2400
PROFILE_MODE = "--profile-" + "playback"
# the tail templates ({m} the mode flag): the separator and the clause that stands between the app's argument and the mode flag. Tails
# with `here` are refused whatever the route says and so are never twinned.
RULE4_R10_TAILS = (
    ("semicolon", "; add {m}"),
    ("semicolon-then", "; then add {m}"),
    ("semicolon-no-space", ";add {m}"),
    ("semicolon-no-space-then", ";then add {m}"),
    ("spaced-semicolon", " ; add {m}"),
    ("spaced-semicolon-bare-mode", " ; {m}"),
    ("semicolon-bare-mode", "; {m}"),
    ("later-clause-with-a-verb", "; copy the log, then pass {m}"),
    ("later-clause-then-a-routed-run", "; add {m}; run the venue chain on Bachelor"),
    ("negated-later-clause", "; do not pass {m} anywhere, run it on Bachelor"),
    ("negated-later-clause-use", "; never use {m} locally, run it on Bachelor"),
)
RULE4_R10_ARGS = ("take01.dat", "take01.dat --verbose", "--clip=take01.dat", "-v take01.dat", "take01")


def _rule4_r10_glued(tail: str) -> bool:
    """A tail whose `;` has no space after it and is followed by a word that is no locus-preserving one. A route written right before it
    (`on Bachelor;add ...`) is no venue locus to the lint (the text after a punctuation mark must be the end or a locus-preserving word;
    `then` is one, so `on Bachelor;then add ...` is a route), on the pin and on every head alike: such a twin refuses everywhere, so it
    is no ALLOW row (RULE4_R10_GLUED_ROUTE pins that both agree)."""
    return tail.startswith(";") and tail[1:2].isalpha() and not tail.startswith(";then ")


def _rule4_r10_rows() -> dict[str, tuple[str, ...]]:
    """`named` (the CoS rows, fixtures with `.dat`), `grid` (verb x call x tail x mode), `routed` (the grid rows with the route on the app
    call itself: must pass), `glued` (the same with a `;` glued to the route: refused by the pin and the head alike), `noarg` (the soft
    note: the app token with no argument, `;` glued or spaced after it, then a mode: a tightening, the pin passes most of them),
    `noarg_routed` (the same with a route on the app call)."""
    app_release = "MLVApp" + "Release.exe"
    named = (f"Run {app_release} take01.dat; add {SMOKE_MODE}.",
             f"Run {app_release} take01.dat; use {SMOKE_MODE} here.",
             f"Start {APP} take01.dat; pass {PROFILE_MODE}.",
             f"Run {app_release} take01.dat;add {SMOKE_MODE}.",
             f"Run {app_release} take01.dat ; {PROFILE_MODE}",
             f"Run C:\\build\\{app_release} take01.dat --verbose; then add {SMOKE_MODE}.",
             f"Run {app_release} take01.dat; add {SMOKE_MODE}; run the venue chain on Bachelor.",
             f"Run {app_release} take01.dat; do not pass {SMOKE_MODE} here, run it on Bachelor.")
    grid: list[str] = []
    routed: list[str] = []
    glued: list[str] = []
    for verb, app, arg, (_, tail), mode in itertools.product(("Run", "Start", "Launch", "Re-run"), (APP, app_release), RULE4_R10_ARGS,
                                                             RULE4_R10_TAILS, (SMOKE_MODE, PROFILE_MODE)):
        call = f"{verb} {app} {arg}"
        grid.append(f"{call}{tail.format(m=mode)}.")
        (glued if _rule4_r10_glued(tail) else routed).append(f"{call} {RULE4_R7_ROUTE}{tail.format(m=mode)}.")
    noarg: list[str] = []
    noarg_routed: list[str] = []
    # every tail starts with a `;` (glued to the app token: `<app>; add`, `<app>;add`) or a spaced one (`<app> ; add`)
    for verb, app, (_, tail), mode in itertools.product(("Run", "Start"), (APP, app_release), RULE4_R10_TAILS, (SMOKE_MODE, PROFILE_MODE)):
        noarg.append(f"{verb} {app}{tail.format(m=mode)}.")
        if not _rule4_r10_glued(tail):
            noarg_routed.append(f"{verb} {app} {RULE4_R7_ROUTE}{tail.format(m=mode)}.")
    # a bare app mention (a build step, no argument) before a ROUTED direct launch is no launch: `$appBare` is scored only in a sentence
    # with a mode flag and no direct launch, so these keep passing (the pin passes them too). The spaced ` ; run ` form is left out: the
    # pin refuses it (its gap crossed the `;` and merged the mention with the routed launch) and r2 through r9 pass it, the same r2
    # narrowing as the three RULE4_R2_B_OPENED rows (named in the PR body).
    mention: list[str] = []
    for verb, app, sep, mode in itertools.product(("Build", "Compile", "Copy"), (APP, app_release), ("; then run ", ";run ", "; run "),
                                                  (SMOKE_MODE, PROFILE_MODE)):
        mention.append(f"{verb} {app}{sep}C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}.")
        mention.append(f"{verb} {app}{sep}C:\\build\\{app_release} {mode} {RULE4_R7_ROUTE}.")
    # prose that lists the app and the flags with a bare ` / ` between them is a mention, not a launch (the catalogue row of
    # test_green_prompts_that_must_pass, which the first r10 cut refused)
    for app, mode in itertools.product((APP, app_release), (SMOKE_MODE, PROFILE_MODE)):
        mention.append(f"Grep for {app} / --seconds / --autoplay / {mode} in every launcher and apply the same oracle.")
        mention.append(f"Grep for {app} / {mode} in every launcher.")
    return {"named": named, "grid": tuple(dict.fromkeys(grid)), "routed": tuple(dict.fromkeys(routed)), "glued": tuple(dict.fromkeys(glued)),
            "noarg": tuple(dict.fromkeys(noarg)), "noarg_routed": tuple(dict.fromkeys(noarg_routed)), "mention": tuple(dict.fromkeys(mention))}


_RULE4_R10 = _rule4_r10_rows()
RULE4_R10_NAMED = _RULE4_R10["named"]
RULE4_R10_GRID = _RULE4_R10["grid"]
RULE4_R10_GRID_ROUTED = _RULE4_R10["routed"]
RULE4_R10_GLUED_ROUTE = _RULE4_R10["glued"]
RULE4_R10_NOARG = _RULE4_R10["noarg"]
RULE4_R10_NOARG_ROUTED = _RULE4_R10["noarg_routed"]
RULE4_R10_MENTION_PASS = _RULE4_R10["mention"]
RULE4_R10_REFUSE = tuple(dict.fromkeys(RULE4_R10_NAMED + RULE4_R10_GRID + RULE4_R10_NOARG))
# the rows the differential corpus carries as seeds (the CoS rows and the no-argument form); the grid and the fuzz are judged by the r10 tests
RULE4_R10_SEEDS = tuple(dict.fromkeys(RULE4_R10_NAMED + RULE4_R10_NOARG))
# The r10 sweep's allow-list: a row the pin refuses that passes on the head. EMPTY; an entry needs a reason.
RULE4_R10_SWEEP_ALLOWED: dict[str, str] = {}


def _rule4_r10_fuzz_rows(seed: int = RULE4_R10_FUZZ_SEED, count: int = RULE4_R10_FUZZ_ROWS) -> tuple[tuple[str, ...], tuple[str, ...]]:
    """-> (unrouted rows, their routed twins). Recurrence 5 (CoS review 6230713095): the TAIL axis (RULE4_R10_TAILS: `;`, `; then`, `;` with
    no space, ` ; `, a later clause with a verb, a negated later clause, a later routed run) crossed with the LEAD axis of r9 (the same
    generator, `_rule4_r9_draw_lead`) and with the app's argument (RULE4_R10_ARGS) and the mode flag. The twin carries the route on the app
    call itself (none for a tail whose `;` is glued to the route: `_rule4_r10_glued`). The same seed gives the same rows on every machine."""
    rng = random.Random(seed)
    unrouted: list[str] = []
    routed: list[str] = []
    seen: set[str] = set()
    guard = 0
    while len(unrouted) < count and guard < count * 50:
        guard += 1
        arg = rng.choice(RULE4_R10_ARGS)
        lead = _rule4_r9_draw_lead(rng, arg)
        _, tail = rng.choice(RULE4_R10_TAILS)
        mode = rng.choice((SMOKE_MODE, PROFILE_MODE))
        row = f"{lead}{tail.format(m=mode)}."
        if row in seen:
            continue
        seen.add(row)
        unrouted.append(row)
        if not _rule4_r10_glued(tail):
            routed.append(f"{lead} {RULE4_R7_ROUTE}{tail.format(m=mode)}.")
    return tuple(unrouted), tuple(routed)


RULE4_R10_FUZZ_REFUSE, RULE4_R10_FUZZ_PASS = _rule4_r10_fuzz_rows()

# NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (the successor card of #465: CoS review 6231429063 soft notes on 318d5bac, and amends (a) and
# (b) of the #465 r10 keys, ledger 2026-10-17T09:25:22Z). Refuse-only TIGHTENINGS: the pin RULE4_PRE_CHANGE_MASTER passes every RED row
# below, so none of them is a parity flip.
#  (1) Sentence split. Rule 4 reads one sentence at a time, so an app call with an argument in one sentence and its playback mode flag in
#      the next one (`Run <app> <clip>. Add <mode>.`) was never one launch. A mode flag that no app launch of its own sentence holds (an
#      ORPHAN flag) now reaches the ADJACENT sentences of its block: an app call there is scored as if the flag stood in its own sentence
#      (the r10 reading), and so is an app token that ends its sentence (`Run <app>. Add <mode>.`, the no-argument twin).
#  (2) Code span. The app pattern's quote class after `.exe` held ' and " only, so a code span closed right after the token
#      (``Run `<app>` <mode>.``) passed (amend (a), RULE4-DIRECT-APP-BACKTICK-CLOSE-1). The tracked-script pattern had the same class
#      (``Run `<script>` -Backend cpu.``) and is fixed with it.
#  (b) RULE4-SLASH-MENTION-GUARD-ASYMMETRY-1: KEPT FAIL-CLOSED (RULE4_SPLIT_SLASH_GUARDS). Measured: the pin passes those rows and the base
#      head refuses them (an r9 over-refusal: the clip launch has no separator-slash guard). Keeping them refused is a tightening against
#      the pin, never a flip; mirroring the guard would be a refuse -> pass loosening against master, which a refuse-only card does not
#      make. The prose passes once it stands in a sentence of its own (a `mention` row below).
# Fixtures keep this file's `.dat` clip-name convention.
RULE4_SPLIT_BASE_HEAD = "40b8e6a4913b6c92071b886c085b17d85e32a8be"  # fork/master this card branched from (#465 merged there)
RULE4_SPLIT_SEPARATORS = (". ", "! ", "? ", ".\n")
RULE4_SPLIT_MODE_SENTENCES = ("Add {m}", "Then add {m}", "{m}")
RULE4_SPLIT_MODE_LEADS = ("Use {m}", "Add {m}")
RULE4_SPLIT_ARGS = ("take01.dat", "--clip=take01.dat", "take01")


def _rule4_split_rows() -> dict[str, tuple[str, ...]]:
    """`named` (the CoS rows, `.dat` fixtures), `grid` (the app call with an argument, then the orphan mode flag in the next sentence, or the
    flag first), `noarg` (the same with the app token ending its sentence), `codespan` (the app or script token in a code span closed
    right after it), each with its routed twins (`*_routed`, must pass), `mention` (controls that must pass), `slash` (amend (b): the
    slash-list prose in a sentence that also holds a routed launch; the base head refuses it and it stays refused, the pin passes it) and
    `span_guards` (the mode flag in a code span of its own, refused by the base head already)."""
    app_release = "MLVApp" + "Release.exe"
    script = f"tools/profiling/{SMOKE_SCRIPT}"
    named = (f"Run {app_release} take01.dat. Add {SMOKE_MODE}.",
             f"Run `{app_release}` {SMOKE_MODE}.",
             f"Run `C:\\build\\{app_release}` take01.dat {SMOKE_MODE}.",
             f"Run {app_release}. Add {SMOKE_MODE}.",
             f"Run `{script}` -Backend cpu.")
    grid: list[str] = []
    grid_routed: list[str] = []
    noarg: list[str] = []
    noarg_routed: list[str] = []
    for verb, app, sep, mode in itertools.product(("Run", "Start"), (APP, app_release), RULE4_SPLIT_SEPARATORS, (SMOKE_MODE, PROFILE_MODE)):
        for arg in RULE4_SPLIT_ARGS:
            for tail in RULE4_SPLIT_MODE_SENTENCES:
                grid.append(f"{verb} {app} {arg}{sep}{tail.format(m=mode)}.")
                grid_routed.append(f"{verb} {app} {arg} {RULE4_R7_ROUTE}{sep}{tail.format(m=mode)}.")
            for lead in RULE4_SPLIT_MODE_LEADS:
                grid.append(f"{lead.format(m=mode)}{sep}{verb} {app} {arg}.")
                grid_routed.append(f"{lead.format(m=mode)}{sep}{verb} {app} {arg} {RULE4_R7_ROUTE}.")
        for tail in RULE4_SPLIT_MODE_SENTENCES:
            noarg.append(f"{verb} {app}{sep}{tail.format(m=mode)}.")
            noarg_routed.append(f"{verb} {app} {RULE4_R7_ROUTE}{sep}{tail.format(m=mode)}.")
        for lead in RULE4_SPLIT_MODE_LEADS:
            noarg.append(f"{lead.format(m=mode)}{sep}{verb} {app}.")
            noarg_routed.append(f"{lead.format(m=mode)}{sep}{verb} {app} {RULE4_R7_ROUTE}.")
    codespan: list[str] = []
    codespan_routed: list[str] = []
    span_guards: list[str] = []
    for verb, app, mode in itertools.product(("Run", "Start", "Launch"), (APP, app_release, f"C:\\build\\{app_release}"), (SMOKE_MODE, PROFILE_MODE)):
        for call in (f"`{app}` {mode}", f"`{app}` take01.dat {mode}", f"`{app}` --clip=take01.dat {mode}"):
            codespan.append(f"{verb} {call}.")
            codespan_routed.append(f"{verb} {call} {RULE4_R7_ROUTE}.")
        # the mode flag in a code span of its own: the base head already refuses it (r10, an orphan flag in the app's own sentence)
        span_guards.append(f"{verb} `{app}` `{mode}`.")
        # refuse-only: a code-span launch that is the sentence's only direct launch must not switch off the r10 no-argument scoring
        # (`<app>;` before it), which the base head applies because it saw no direct launch there
        span_guards.append(f"Build `{app}`; then run `{app_release}` take01.dat {mode} {RULE4_R7_ROUTE}.")
        span_guards.append(f"Build `{app}` ; then {verb.lower()} `C:\\build\\{app_release}` {mode} {RULE4_R7_ROUTE}.")
    for verb, call in itertools.product(("Run", "Start"), (f"`{script}` -Backend cpu", f"`.\\{script}` -Backend cuda", f"& `{script}` -Backend cpu")):
        codespan.append(f"{verb} {call}.")
        codespan_routed.append(f"{verb} {call} {RULE4_R7_ROUTE}.")
    mention: list[str] = []
    for app, sep, mode in itertools.product((APP, app_release), RULE4_SPLIT_SEPARATORS, (SMOKE_MODE, PROFILE_MODE)):
        # the card's controls: the app across two sentences with no mode flag, and a code span with the app and no mode flag
        mention.append(f"Read the {app} log{sep}Then copy {app} take01.dat to the run dir.")
        mention.append(f"Grep for `{app}` in every launcher{sep}Then read the summary.")
        # the next sentence's flag belongs to a launch of its own (routed), so it is no orphan and the app mention stays a mention
        mention.append(f"Build {app}{sep}Then run C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}.")
        mention.append(f"Copy {app} to the share{sep}Then run C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}.")
        # a separator slash is no argument (the mention path's guard), across a sentence too
        mention.append(f"Grep for {app} / --seconds in every launcher{sep}Add {mode} to the venue job {RULE4_R7_ROUTE}.")
        # a heading ends the reach of an orphan flag (a block ends at a heading)
        mention.append(f"Run {app} take01.dat{sep.rstrip(' ')}\n## Next\nAdd {mode}.")
        # an app mention after a sentence whose flag a routed launch holds
        mention.append(f"The venue job runs C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}{sep}{app} writes its log to the run dir.")
    slash: list[str] = []
    for app, mode, sep in itertools.product((APP, app_release), (SMOKE_MODE, PROFILE_MODE), (", then run ", "; then run ")):
        slash.append(f"Grep for {app} / --seconds in every launcher{sep}C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}.")
        slash.append(f"Grep for {app} / --seconds / --autoplay / {mode} in every launcher{sep}C:\\build\\{app_release} take01.dat {mode} {RULE4_R7_ROUTE}.")
    sets = {"named": named, "grid": grid, "grid_routed": grid_routed, "noarg": noarg, "noarg_routed": noarg_routed, "codespan": codespan,
            "codespan_routed": codespan_routed, "mention": mention, "slash": slash, "span_guards": span_guards}
    return {k: tuple(dict.fromkeys(v)) for k, v in sets.items()}


_RULE4_SPLIT = _rule4_split_rows()
RULE4_SPLIT_NAMED = _RULE4_SPLIT["named"]
RULE4_SPLIT_GRID = _RULE4_SPLIT["grid"]
RULE4_SPLIT_NOARG = _RULE4_SPLIT["noarg"]
RULE4_SPLIT_CODESPAN = _RULE4_SPLIT["codespan"]
RULE4_SPLIT_REFUSE = tuple(dict.fromkeys(RULE4_SPLIT_NAMED + RULE4_SPLIT_GRID + RULE4_SPLIT_NOARG + RULE4_SPLIT_CODESPAN))
RULE4_SPLIT_PASS = tuple(dict.fromkeys(_RULE4_SPLIT["grid_routed"] + _RULE4_SPLIT["noarg_routed"] + _RULE4_SPLIT["codespan_routed"]
                                       + _RULE4_SPLIT["mention"]))
# amend (b), kept fail-closed: the pin passes them, the base head and this head refuse them (pinned in the sweep): no RED rows, no flip
RULE4_SPLIT_SLASH_GUARDS = _RULE4_SPLIT["slash"]
# the double code span (`<app>` `<mode>`): refused by the base head already, so no RED row; pinned so the fix keeps it refused
RULE4_SPLIT_SPAN_GUARDS = _RULE4_SPLIT["span_guards"]
# the rows the differential corpus carries as seeds (the CoS rows); the grid is judged by the split tests
RULE4_SPLIT_SEEDS = RULE4_SPLIT_NAMED

# r9 quote-class pin (CoS review 6230178238, Prevention; the B4 root cause). In a PowerShell double-quoted string a backtick escapes the NEXT
# character, so `"['`"]"` silently evaluates to `['"]`: the class the author meant to hold a backtick does not. A comment can claim a
# quote set the pattern does not hold, and a test on rows only sees it when a row happens to use that character. This reads the EVALUATED
# strings: the lint is parsed (PowerShell AST), the assignments of the named pattern variables are evaluated in source order, and every
# regex character class that holds a quote character is compared with the set its comment claims. A class that lost a character, or a
# pattern that lost a class, fails. (names -> (the quote characters every quote-bearing class must hold, the least number of such classes))
RULE4_QUOTE_CLAIMS: dict[str, tuple[tuple[str, ...], int]] = {
    # r8: a backtick opens or closes an app token like a quote does (a markdown code span)
    "appStop": (("'", '"', "`"), 2),
    "clipLaunch": (("'", '"', "`"), 5),
    # r10: the app token with no argument and a `;` after it opens or closes like the other app tokens (a markdown code span)
    "appBare": (("'", '"', "`"), 1),
    "clipMention": (("'", '"', "`"), 5),
    # the pwsh token is quoted with ' or " only (r4 comment); the pwsh gap never claimed a backtick
    "pwshStop": (("'", '"'), 2),
    # a quotation of the incident wording opens with any of the three
    "incident": (("'", '"', "`"), 1),
    # NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (amend (a)): the app token and the tracked-script token close like the other app tokens
    # (a markdown code span). The app pattern's own class, the two of appStop inside its gap, and the script pattern's class.
    "direct": (("'", '"', "`"), 4),
    # the app token that ends its sentence (the no-argument twin across a sentence) closes the same way
    "appEnd": (("'", '"', "`"), 1),
}
# the r8 lead pieces (d30d1365); r9 deleted them with the lead lookbehind, the RED/GREEN proof below still reads them at that head
RULE4_QUOTE_CLAIMS_R8 = {**{k: v for k, v in RULE4_QUOTE_CLAIMS.items() if k not in ("appBare", "clipMention", "direct", "appEnd")}, "leadOpen": (("'", '"', "`"), 1), "leadWords": (("'", '"', "`"), 2), "leadPath": (("'", '"', "`"), 1)}
# A deliberate single backtick before a bracket or an apostrophe inside a double-quoted pattern string must be named here with its
# reason (none today; the `"` delimiter escape is the one legitimate single backtick and is covered by the evaluated check).
RULE4_BACKTICK_ESCAPES: dict[str, str] = {}
_QUOTE_PIECES = ("appStop", "appArg", "leadOpen", "leadWords", "leadPath")
_QUOTE_PROBE = r"""param([string]$Lint, [string]$Names, [string]$Out)
$errs = $null; $toks = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Lint, [ref]$toks, [ref]$errs)
$want = @($Names -split ',')
$assigns = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and ($want -contains $n.Left.VariablePath.UserPath) }, $true) | Sort-Object { $_.Extent.StartOffset })
$verbs = 'run|open'; $b = '(?<![\w\-])'; $e = '(?![\w\-])'; $scripts = '(stub)\.ps1'
foreach ($a in $assigns) { Invoke-Expression $a.Extent.Text }
$values = @{}
foreach ($n in $want) { $v = Get-Variable -Name $n -ValueOnly -ErrorAction SilentlyContinue; if ($null -ne $v) { $values[$n] = @($v | ForEach-Object { [string]$_ }) } }
$dq = @($ast.FindAll({ param($n) ($n -is [System.Management.Automation.Language.StringConstantExpressionAst] -or $n -is [System.Management.Automation.Language.ExpandableStringExpressionAst]) -and $n.StringConstantType -eq 'DoubleQuoted' }, $true) | ForEach-Object { $_.Extent.Text })
[System.IO.File]::WriteAllText($Out, (ConvertTo-Json -InputObject @{ values = $values; dq = $dq } -Compress -Depth 5), (New-Object System.Text.UTF8Encoding($false)))
"""


def _regex_classes(pattern: str) -> list[str]:
    """The bodies of the regex character classes of `pattern` (an escaped bracket is no class)."""
    classes: list[str] = []
    i = 0
    while i < len(pattern):
        if pattern[i] == "\\":
            i += 2
        elif pattern[i] == "[":
            j = i + 1
            if j < len(pattern) and pattern[j] == "^":
                j += 1
            while j < len(pattern) and pattern[j] != "]":
                j += 2 if pattern[j] == "\\" else 1
            classes.append(pattern[i + 1:j])
            i = j + 1
        else:
            i += 1
    return classes


def _single_backticks_before_bracket_or_quote(literal: str) -> list[str]:
    """In the source of a double-quoted PowerShell string: every SINGLE backtick (not part of a doubled one) directly before `[`, `]`,
    `(`, `)` or `'`, as the two-character sequence found. (A backtick before `"` is the delimiter escape and is not read here.)"""
    found: list[str] = []
    i = 0
    while i < len(literal) - 1:
        if literal[i] == "`":
            if literal[i + 1] in "[]()'":
                found.append(literal[i:i + 2])
            i += 2
        else:
            i += 1
    return found


def _lint_pattern_probe(lint: Path, names: tuple[str, ...], work: Path, tag: str) -> dict:
    """{'values': {name: [evaluated strings]}, 'dq': [source of every double-quoted literal]} of the lint at `lint`."""
    probe = work / f"{tag}-quote-probe.ps1"
    out = work / f"{tag}-quote-out.json"
    _write_probe(probe, _QUOTE_PROBE)
    # the pieces a composite pattern interpolates are evaluated too (in source order), or its value would hold an empty string for them
    wanted = tuple(dict.fromkeys(names + _QUOTE_PIECES))
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe), "-Lint", str(lint), "-Names", ",".join(wanted), "-Out", str(out)],
                          capture_output=True, text=True, timeout=120)
    if done.returncode != 0 or not out.exists():
        raise AssertionError(f"the quote-class probe failed: {(done.stderr or done.stdout).strip()[:300]}")
    return json.loads(out.read_text(encoding="utf-8"))


def _quote_class_problems(lint: Path, claims: dict, work: Path, tag: str) -> list[str]:
    """Every way the evaluated patterns of `lint` differ from what their comments claim (empty = they hold every claimed quote character)."""
    data = _lint_pattern_probe(lint, tuple(claims), work, tag)["values"]
    problems: list[str] = []
    for name, (chars, least) in claims.items():
        if name not in data:
            problems.append(f"{name}: no assignment found")
            continue
        bearing = [c for value in data[name] for c in _regex_classes(value) if "'" in c or '"' in c]
        if len(bearing) < least:
            problems.append(f"{name}: {len(bearing)} quote class(es), at least {least} expected")
        for c in bearing:
            held = tuple(q for q in ("'", '"', "`") if q in c)
            if held != tuple(sorted(chars, key=("'", '"', "`").index)):
                problems.append(f"{name}: class [{c}] claims {chars!r} but holds {held!r}")
    return problems


# r14c (NA2-RULE4-PER-LAUNCHER-SCOPE-1, sol r12d on PR #465): the r11 regex cache built a case-insensitive Regex once, under the culture of whatever
# call warmed it, and .NET fixes a Regex's case table at CONSTRUCTION. A process warmed under tr-TR then ALLOWED under en-US the sentences dc124533
# (which built the pattern under each call's own culture) refused. These helpers run the lint through a sequence of cultures in ONE process.
def _culture_sequence_counts(lint: Path, texts: list[str], sequence: tuple[str, ...], work: Path, tag: str) -> list[list[int]]:
    """Finding counts of every text, one list per culture in `sequence`; ONE pwsh dot-sources `lint` and visits the cultures in order, so the
    regexes the first culture built are the ones every later culture uses. 'invariant' is the invariant culture."""
    src = work / f"{tag}-in.json"
    src.write_text(json.dumps(texts), encoding="utf-8")
    probe = work / f"{tag}-probe.ps1"
    _write_probe(
        probe,
        ". " + _psq(lint) + "\n"
        "$texts = @(ConvertFrom-Json -InputObject ([System.IO.File]::ReadAllText(" + _psq(src) + ", [System.Text.Encoding]::UTF8)))\n"
        "$steps = New-Object System.Collections.Generic.List[string]\n"
        "foreach ($name in @(" + ", ".join(_psq(c) for c in sequence) + ")) {\n"
        "    if ($name -eq 'invariant') { [System.Globalization.CultureInfo]::CurrentCulture = [System.Globalization.CultureInfo]::InvariantCulture }\n"
        "    else { [System.Globalization.CultureInfo]::CurrentCulture = [System.Globalization.CultureInfo]::GetCultureInfo($name) }\n"
        "    $row = New-Object System.Collections.Generic.List[int]\n"
        "    foreach ($t in $texts) { $row.Add(@(Get-LocalPlaybackPromptFindings -Text ([string]$t)).Count) }\n"
        "    $steps.Add('[' + ($row.ToArray() -join ',') + ']')\n"
        "}\n"
        "'[' + ($steps.ToArray() -join ',') + ']'\n",
    )
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, text=True, encoding="utf-8", timeout=600)
    if done.returncode != 0 or not done.stdout.strip():
        raise AssertionError(f"the culture-sequence probe failed: {(done.stderr or done.stdout).strip()[:300]}")
    steps = json.loads(done.stdout.strip())
    return [[int(n) for n in step] for step in steps]


# What may build a Regex in the lint: New-LintRegex and nothing else. A static [regex]::Match / IsMatch goes through .NET's shared cache under
# the CURRENT culture, `New-Object ...Regex` and a [regex] cast construct one under it, so each would bring the culture dependence back.
_REGEX_BUILD = re.compile(r"\[regex\]::(?:new|match|matches|ismatch|replace|split)\b|New-Object\s+(?:System\.Text\.RegularExpressions\.)?Regex\b"
                          r"|\[regex\]\s*['\"(]|=\s*\[regex\]|-as\s+\[regex\]|\bRegexOptions\b", re.IGNORECASE)  # a `[regex]$Grammar` PARAMETER takes an object already built


def _regex_construction_problems(text: str) -> list[str]:
    """Every way `text` (the lint source) builds a Regex outside New-LintRegex, or builds it there without the en-US culture."""
    start = text.find("function New-LintRegex")
    if start < 0:
        return ["no function New-LintRegex: the cached Regex objects are built under whatever culture warms them"]
    end = text.index("\n}\n", start) + 3
    problems = []
    if "GetCultureInfo('en-US')" not in text:
        problems.append("the lint never resolves the en-US culture New-LintRegex builds under")
    body = text[start:end]
    if "CurrentCulture = $script:LintBuildCulture" not in body or "finally" not in body:
        problems.append("New-LintRegex does not set the build culture and restore the caller's in a finally block")
    outside = text[:start] + text[end:]
    problems += [f"a Regex is built outside New-LintRegex: {ln.strip()[:100]}" for ln in outside.splitlines()
                 if not ln.lstrip().startswith("#") and _REGEX_BUILD.search(ln)]
    return problems


class HubHostsFileTests(unittest.TestCase):
    def test_file_names_the_hub_and_no_venue(self):
        cfg = _config()
        self.assertEqual("mlv-app/hub-hosts/v1", cfg["schema"])
        self.assertIn("VIRTUAL-TEN", cfg["hubHosts"])
        venue_hosts = {v["expectedHost"].upper() for v in json.loads(VENUES_JSON.read_text(encoding="utf-8"))["venues"].values()}
        self.assertTrue(venue_hosts, "venues.json lists no expectedHost")
        self.assertEqual(set(), {h.upper() for h in cfg["hubHosts"]} & venue_hosts, "a venue can never be a hub host")
        self.assertEqual("HUB_VM_LOCAL_PLAYBACK_REFUSED", cfg["refusalToken"])
        self.assertNotEqual(0, cfg["refusalExitCode"])
        self.assertEqual("CI_FIXTURE_ONLY", cfg["ciFixtureOverrideValue"])

    def test_the_current_hub_pc_mini3_is_listed_and_virtual_ten_is_kept(self):
        # HUB-HOSTS-ADD-PC-MINI3-1 (owner 2026-12-01: "MLV App should never run directly on this machine. Only on Bachelor or
        # Ultra Magnus."): PC-MINI3 has been the hub host since 2026-11-14T12:50Z; VIRTUAL-TEN may still run hub tooling.
        hosts = _config()["hubHosts"]
        self.assertIn("PC-MINI3", hosts)
        self.assertIn("VIRTUAL-TEN", hosts)

    def test_every_listed_host_is_upper_case_trimmed_and_unique(self):
        # The launcher guards upper-case COMPUTERNAME before -contains, and the copies are compared to this list verbatim, so one
        # canonical spelling per host keeps every layer on the same set.
        hosts = _config()["hubHosts"]
        self.assertEqual([h.strip().upper() for h in hosts], hosts)
        self.assertEqual(len(hosts), len({h.upper() for h in hosts}), "a host is listed twice")
        self.assertTrue(all(hosts), "an empty host name")


# Every file that carries a literal copy of the hub-host list. A new copy must be added here (and so pinned below) or it fails the census.
HUB_HOST_LIST_COPIES = {"platform/qt/HubHostPlaybackGuard.h"} | {f"tools/profiling/{name}" for name in GUARDED_LAUNCHERS}
# r13 (adversary pass 25 A11): the marker is the declaration GRAMMAR, blanks and case included (PowerShell names are case-insensitive;
# C++ allows blanks inside `[ ]`, a size, and brace-init with no `=`), not one spelling of it.
# r16 (adversary A1 on ddc06d7f/7c7be986): the launchers name each hub host as a literal inside the guard condition (no list variable a
# caller could preset), so a literal host compared against COMPUTERNAME is a copy too; the variable form stays a marker for any new copy.
HUB_HOST_LIST_COPY_MARKERS = (re.compile(r"\$hubHostsNoLocalPlayback\s*=", re.IGNORECASE),
                              re.compile(r"\[string\]\s*::\s*Equals\s*\(\s*'[^']*'\s*,\s*(?:\(\s*)+\[string\]\s*\$env:COMPUTERNAME\b", re.IGNORECASE),
                              re.compile(r"\bkHubHosts\s*\[[^\]\x00]*\]\s*=?\s*\{"))
# The one guard condition line of a launcher: each hub host is one ordinal compare, joined by -or, then the exact override compare.
# r16 fix iteration 1 (adversary A1 on 38fdfaa7): COMPUTERNAME is trimmed by the -replace operator (.NET regex \s is the set
# Char.IsWhiteSpace, the set String.Trim() removes), because an ETS ScriptMethod named Trim on System.String wins over .Trim().
LAUNCHER_HOST_TRIMMED_NAME = r"\(\(\[string\]\$env:COMPUTERNAME\) -replace '\\A\\s\+\|\\s\+\\z', ''\)"
LAUNCHER_HOST_COMPARE = r"\[string\]::Equals\('([^']+)', " + LAUNCHER_HOST_TRIMMED_NAME + r", \[StringComparison\]::OrdinalIgnoreCase\)"
LAUNCHER_GUARD_IF_START = r"(?im)^if \(\(\[string\]::Equals\('.*$"


def _only_match(pattern: str, text: str, flags: int, what: str) -> re.Match:
    """The ONE match of PATTERN in TEXT (r13, adversary pass 25 A5): a pin that reads the first match passes when the pinned value is
    kept inside a comment ahead of a changed live copy. None, or more than one, fails."""
    found = list(re.finditer(pattern, text, flags))
    if len(found) != 1:
        raise AssertionError(f"{what}: expected exactly one match of {pattern!r}, found {len(found)} -- a second (commented or stale) "
                             "copy hides which one is live")
    return found[0]
# Files whose CODE names the hub hosts as a copy of the list: each must name every host of hub-hosts.json (test_every_pinned_copy_...).
HUB_HOST_NAME_COPIES = HUB_HOST_LIST_COPIES | {"tools/coordination/lane-local-playback-lint.ps1"}
# Files whose code (or docstring / block-comment text) names a hub host for another reason. Each is NOT a copy of the list.
HUB_HOST_NAME_NOT_COPIES = {
    "tools/profiling/dual-venue/hub-hosts.json": "the list itself (the source of truth)",
    "tests/console/test_hub_host_playback_guard.cpp": "test inputs for the C++ guard",
    "tools/workstation/Setup-MlvWorkstation.ps1": "the source machine the workstation bootstrap copies from, not a refusal list",
    "tools/profiling/dual-venue/Wait-VenueQuiet.ps1": "a process-to-project identity table (a project named virtual-ten)",
    "tools/repo_hygiene/test_dual_venue_evidence.py": "the project names of the Wait-VenueQuiet identity table",
    "tests/coordination/test_retire_lane_worktree.py": "a service-account fixture string",
    "tests/coordination/test_doctrine_outbox_hooks.py": "redaction needles for the doctrine outbox",
    "tests/coordination/test_heavy_slot_ab.py": "module docstring naming the machine the heavy-slot card measured",
    "tools/repo_hygiene/test_doctrine_recall.py": "a doctrine TRAP heading quoted as a fixture",
    # (tools/profiling/bachelor/AttrCudaArtifacts.psm1 names Virtual-Ten only in a <# #> help block, a comment since r13 A8.)
    # (tools/profiling/bachelor/attr3-footage-stage.ps1, tools/profiling/deploy-to-ultra-magnus.ps1, Invoke-Lane.ps1, build-guard.ps1 and the
    # dual-venue runners name Virtual-Ten only in `#` comments, which the census skips, so they need no entry here.)
    "tools/coordination/Invoke-Workstream.ps1": "prompt text (a here-string) telling a workstream the host has no NVIDIA hardware",
    "tools/repo_hygiene/test_owner_footage_identity_delete.py": "a docstring naming the development host",
}
# r13 (adversary pass 24 A8): the census reads every tracked source suffix. C family: `//` and `/* */` comments, splices, raw strings.
_C_FAMILY_SUFFIXES = {".h", ".hpp", ".hh", ".hxx", ".c", ".cc", ".cpp", ".cxx", ".cu", ".cuh", ".m", ".mm", ".inc", ".ipp", ".inl"}
# `#` comments; the suffix-less files (Makefiles, git hooks, LICENSE text) and CMakeLists.txt are read the same way.
_HUB_HOST_HASH_COMMENT_SUFFIXES = {".ps1", ".psm1", ".psd1", ".py", ".yml", ".yaml", ".sh", ".command", ".cmake", ".pro", ".pri", ""}
_HUB_HOST_HASH_COMMENT_NAMES = {"cmakelists.txt"}
# Read whole: no comment syntax is stripped, so a comment there still counts (the census errs toward a finding).
_HUB_HOST_WHOLE_SUFFIXES = {".json", ".mjs", ".js", ".bat", ".cmd", ".in"}
_HUB_HOST_SOURCE_SUFFIXES = _C_FAMILY_SUFFIXES | _HUB_HOST_HASH_COMMENT_SUFFIXES | _HUB_HOST_WHOLE_SUFFIXES
# Every other TEXT suffix tracked under the census roots, with the reason it is not read. A file git stores as binary needs no entry
# (test_every_tracked_text_suffix_under_the_census_roots_is_read_or_excluded_with_a_reason).
_HUB_HOST_UNSCANNED_SUFFIXES = {
    ".md": "prose documentation: a README that names the hub describes it, it does not refuse playback",
    ".txt": "notes, fixture text and expected output (CMakeLists.txt is read by name)",
    ".log": "captured run logs kept as fixtures",
    ".marxml": "MLV metadata fixtures (XML), not code",
    ".fpm": "focus-pixel map data",
    ".ui": "Qt Designer form XML",
    ".qrc": "Qt resource manifest XML",
    ".qss": "Qt style sheets",
    ".plist": "macOS bundle property list",
    ".desktop": "Linux desktop entry",
    ".htm": "help page HTML",
    ".user": "Qt Creator per-user project settings",
    ".def": "linker module-definition export list",
}


def _hub_host_census_kind(path: Path) -> str | None:
    """How the census reads PATH: "c", "hash" or "whole"; None when it does not read it."""
    suffix = path.suffix.lower()
    if suffix in _C_FAMILY_SUFFIXES:
        return "c"
    if suffix in _HUB_HOST_HASH_COMMENT_SUFFIXES or path.name.lower() in _HUB_HOST_HASH_COMMENT_NAMES:
        return "hash"
    if suffix in _HUB_HOST_WHOLE_SUFFIXES:
        return "whole"
    return None


def _hub_host_census_files():
    """(path, rel) for every file under the census roots that the census reads, sorted, this file excluded (it carries the census itself
    and fixture spellings). r13 (adversary pass 24 A9): a directory that cannot be listed FAILS the census -- Path.rglob swallowed the
    os.scandir error and skipped the subtree, so a stale list under it went unseen."""

    def unlistable(exc: OSError):
        raise AssertionError(f"hub-host census could not list {getattr(exc, 'filename', '?')}: {exc!r} -- an unlisted subtree is an "
                             "incomplete census") from exc

    out = []
    for top in ("platform", "src", "tools", "tests", ".github"):
        base = ROOT / top
        if not base.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(base, onerror=unlistable):
            dirnames.sort()
            for name in filenames:
                path = Path(dirpath) / name
                rel = path.relative_to(ROOT).as_posix()
                if rel == "tools/repo_hygiene/test_hub_vm_no_local_playback.py" or _hub_host_census_kind(path) is None:
                    continue
                if path.is_file():
                    out.append((path, rel))
    return sorted(out, key=lambda pr: pr[1])


def _c_logical_lines(text: str):
    """(line, state at its start) for each logical line of a C-family text. Translation phase 2 deletes a backslash, optional blanks
    (GCC) and the newline, so a splice can split a host name; r13 (adversary pass 24 A7): C++ reverts every splice made inside a raw
    string literal, so a physical line whose END lies inside a raw string is never joined to the next."""
    state, pending, pending_state = False, None, False
    for phys in text.split("\n"):
        phys = phys[:-1] if phys.endswith("\r") else phys
        cur, start = (phys, state) if pending is None else (pending + phys, pending_state)
        after = _c_line_scan(cur, start)[1]
        splice = re.search(r"\\[ \t]*\Z", cur)
        if splice and not (isinstance(after, str) and after.startswith(")")):
            pending, pending_state = cur[:splice.start()], start
            continue
        yield cur, start
        state, pending = after, None
    if pending is not None:
        yield pending, pending_state


_HUB_HOST_PS_SUFFIXES = {".ps1", ".psm1", ".psd1"}
# `#` opens a comment anywhere outside quotes here (CMake, qmake); elsewhere only at the line start or after a blank.
_HUB_HOST_HASH_ANYWHERE_SUFFIXES = {".cmake", ".pro", ".pri"}
# A backslash, optional blanks and a newline: the second reading joins them (a shell, Python and CMake continue a line there).
_HUB_HOST_BACKSLASH_JOIN = re.compile(r"\\[ \t]*\r?\n")


def _physical_lines(text: str) -> list[str]:
    """The physical lines of TEXT, split at LF only (a CR before it dropped). r14 (adversary on 2ec2c096, A3): str.splitlines also splits at
    U+000B, U+000C, U+001C-U+001E, U+0085, U+2028 and U+2029, which Python, PowerShell and a shell read as ordinary characters, so a
    comment holding one became a comment plus an invented code line."""
    return [ln[:-1] if ln.endswith("\r") else ln for ln in text.split("\n")]


def _probe_text(data: "bytes | str") -> str:
    """A child's captured output as text with every CR kept: bytes are decoded as UTF-8 here (a bad byte becomes U+FFFD, which no record
    matches), never through subprocess's universal newlines, which turn a bare CR into LF before a record check can see it (r22,
    adversary advisory A13 on 2cfd95d1). Text (a test's fake CompletedProcess) is returned as it is."""
    return data.decode("utf-8", "replace") if isinstance(data, (bytes, bytearray)) else data


def _py_code_text(text: str) -> str:
    """TEXT with every comment blanked by Python's own tokenizer (r14, adversary on 2ec2c096, A2/A3: the hand lexer closed a triple string at
    an escaped quote and invented lines inside comments). String and docstring text is kept. Text that does not tokenize is read
    whole, comments included (the census errs toward a finding)."""
    lines = text.split("\n")
    feed = iter([ln + "\n" for ln in lines[:-1]] + ([lines[-1]] if lines[-1] else []))
    try:
        tokens = list(tokenize.generate_tokens(lambda: next(feed, "")))
    except (tokenize.TokenError, SyntaxError):
        return text
    for tok in tokens:
        if tok.type == tokenize.COMMENT:
            (row, start), (end_row, end) = tok.start, tok.end
            if end_row != row:
                return text
            ln = lines[row - 1]
            lines[row - 1] = ln[:start] + " " * (end - start) + ln[end:]
    return "\n".join(lines)


def _py_string_constant_lines(text: str) -> list[str]:
    """The LF-split lines of every str or bytes constant ast builds from TEXT (none when TEXT does not parse; its source spelling is
    read). r17 (adversary A2 on 38fdfaa7): a bytes value (b"VIRTUAL-" b"TEN") is read too, as Latin-1."""
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", SyntaxWarning)  # a candidate's invalid escape is its own business, not the census's
            tree = ast.parse(text)
    except (SyntaxError, ValueError):
        return []
    # each value starts after a reading break, so two separate values (["PC-", "MINI3"]) are never read as one
    out = [ln for node in ast.walk(tree) if isinstance(node, ast.Constant) and isinstance(node.value, (str, bytes))
           for ln in [_HUB_HOST_READING_BREAK,
                      *_physical_lines(node.value.decode("latin-1") if isinstance(node.value, bytes) else node.value)]]
    # r20 (adversary A6 on b2c1413f): an f-string builds its value from its pieces and the constants in its fields (f'PC-{"MINI3"}'),
    # so each f-string is read once more as that value; a field that is not a constant is a reading break.
    for node in ast.walk(tree):
        # r20 fix iteration 1 (adversary A2 on b48bb912): a field is formatted as Python formats it -- its conversion (!s !r !a)
        # and its constant format spec ({51:c} is "3") -- not spelled as its literal. r20b (adversary A4 on 8f276280): a field or
        # a format spec may itself hold constant fields or a nested f-string (f'PC-MINI{3:{1}}', f'PC-{f"MINI{3}"}'), so each piece
        # is folded by _py_constant_value; a piece that does not fold (a name, a call) is a reading break.
        # r21 fix iteration 1 (adversary A4 on 16d7d836): an operator builds a value from its operands too -- an f-string joined to a
        # constant (f'PC-{"MINI"}' + "3"), a printf ("PC-MINI%d" % 3) -- so every operator expression is read once more as its value,
        # an addition chain piece by piece (_py_partial_text).
        if isinstance(node, (ast.JoinedStr, ast.BinOp)):
            out += [_HUB_HOST_READING_BREAK, *_physical_lines(_py_partial_text(node))]
    return out


def _py_partial_text(node: ast.AST, depth: int = 0) -> str:
    """The text Python builds for NODE, with every piece that does not fold from constants read as a reading break (r21): an
    f-string piece by piece, an addition chain operand by operand (each read the same way), any other node folded whole
    (_py_constant_value; a bytes value read as Latin-1). Nesting past 64 levels is a reading break."""
    if depth > 64:
        return _HUB_HOST_READING_BREAK
    if isinstance(node, ast.JoinedStr):
        return "".join(_py_partial_text(v, depth + 1) for v in node.values)
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        whole = _py_constant_value(node)
        if not isinstance(whole, (str, bytes)):
            return _py_partial_text(node.left, depth + 1) + _py_partial_text(node.right, depth + 1)
        node_value = whole
    else:
        node_value = _py_constant_value(node)
    if isinstance(node_value, bytes):
        return node_value.decode("latin-1")
    return node_value if isinstance(node_value, str) else _HUB_HOST_READING_BREAK


_PY_NO_VALUE = object()
_PY_BINOPS = {ast.Add: operator.add, ast.Sub: operator.sub, ast.Mult: operator.mul, ast.Div: operator.truediv,
              ast.FloorDiv: operator.floordiv, ast.Mod: operator.mod, ast.Pow: operator.pow, ast.LShift: operator.lshift,
              ast.RShift: operator.rshift, ast.BitOr: operator.or_, ast.BitXor: operator.xor, ast.BitAnd: operator.and_}
_PY_UNARYOPS = {ast.UAdd: operator.pos, ast.USub: operator.neg, ast.Invert: operator.invert, ast.Not: operator.not_}
# r21 (adversary A10/A11 on 2cfd95d1): the largest width or precision a folded format builds; a larger one, read by VALUE, declines.
_PY_FOLD_WIDTH_MAX = 4096
# The format-spec mini-language: [[fill]align][sign][z][#][0][width][grouping][.precision[grouping]][type].
_PY_FORMAT_SPEC = re.compile(r"(?:.?[<>=^])?[+\- ]?z?#?0?(\d*)[,_]?(?:\.(\d*)[,_]?)?[A-Za-z%]?", re.DOTALL)
# One printf-style conversion: %[(key)][flags][width or *][.precision or *][length]type.
_PY_PRINTF_SPEC = re.compile(r"%(\([^)]*\))?[#0\- +]*(\*|\d*)(?:\.(\*|\d*))?[hlL]?(.)", re.DOTALL)


def _py_format_spec_too_wide(spec: str, value) -> bool:
    """True when format(VALUE, SPEC) would build an oversized value: its width, or (for a number) its precision, exceeds
    _PY_FOLD_WIDTH_MAX by value -- {3:00001} is width 1, a str precision only truncates. A spec outside the mini-language declines."""
    m = _PY_FORMAT_SPEC.fullmatch(spec)
    if m is None:
        return True
    width, precision = (_py_spec_number(g) for g in m.groups())
    return width > _PY_FOLD_WIDTH_MAX or (not isinstance(value, str) and precision > _PY_FOLD_WIDTH_MAX)


def _py_spec_number(digits: "str | None") -> int:
    """The value of a width or precision DIGITS (Python reads any script's decimal digits there), its leading zeros skipped however many
    there are, so `{3:000...0001}` is width 1 at any length (r22 fix iteration 1, adversary A3 on 236ccd11: the spec was refused on its
    character count first). More than 16 significant digits is past the bound whatever they are, and is never handed to int()."""
    rest = (digits or "").lstrip("".join(c for c in set(digits or "") if unicodedata.decimal(c, -1) == 0))
    return int(rest) if 0 < len(rest) <= 16 else (0 if not rest else _PY_FOLD_WIDTH_MAX + 1)


def _py_printf_too_wide(fmt, args) -> bool:
    """True when FMT % ARGS would build an oversized value: a conversion's width, or (for a number) its precision, exceeds
    _PY_FOLD_WIDTH_MAX by value, a `*` one read from the ARGS item it consumes ("%*s" % (65537, "3")). A form Python refuses (a
    mapping key with a tuple, too few items, a `*` that is no int) is left for the operator itself to refuse."""
    text = fmt.decode("latin-1") if isinstance(fmt, bytes) else fmt
    items, k = (list(args) if isinstance(args, tuple) else [args]), 0
    for m in _PY_PRINTF_SPEC.finditer(text):
        key, width, precision, conv = m.groups()
        sizes = []
        for part, bounded in ((width, True), (precision, conv not in "srab")):
            if part == "*":
                if key is not None or k >= len(items) or not isinstance(items[k], int):
                    return False
                sizes.append((abs(items[k]), bounded))
                k += 1
            elif part:
                sizes.append((_py_spec_number(part), bounded))  # r22 fix 1 (A3 sibling): by value, never int() of 5000 digits
        if any(bounded and size > _PY_FOLD_WIDTH_MAX for size, bounded in sizes):
            return True
        if conv != "%" and key is None:
            k += 1
    return False


def _py_constant_value(node: ast.AST, depth: int = 0):
    """The value Python builds for NODE when it is built from constants only (r20b, adversary A4 on 8f276280): a constant, an
    f-string or formatted field whose pieces fold (nested f-strings and format specs included), a unary or binary operator over
    folded operands, or a tuple of them. Anything that reads a name, calls, subscripts or nests past 64 levels is _PY_NO_VALUE, as is
    an operation Python would refuse or one that could build an oversized value (a long repeat, a large power or shift)."""
    if depth > 64:
        return _PY_NO_VALUE
    if isinstance(node, ast.Constant):
        return node.value
    if isinstance(node, ast.JoinedStr):
        parts = [_py_constant_value(v, depth + 1) for v in node.values]
        return "".join(parts) if all(isinstance(p, str) for p in parts) else _PY_NO_VALUE
    if isinstance(node, ast.Tuple) and isinstance(node.ctx, ast.Load):
        items = [_py_constant_value(e, depth + 1) for e in node.elts]
        return _PY_NO_VALUE if any(i is _PY_NO_VALUE for i in items) else tuple(items)
    try:
        if isinstance(node, ast.FormattedValue):
            value = _py_constant_value(node.value, depth + 1)
            spec = "" if node.format_spec is None else _py_constant_value(node.format_spec, depth + 1)
            # r22 fix iteration 1 (adversary A3 on 236ccd11): no cap on the spec's length; its width and precision bound it by value
            if value is _PY_NO_VALUE or not isinstance(spec, str):
                return _PY_NO_VALUE
            value = {115: str, 114: repr, 97: ascii}.get(node.conversion, lambda x: x)(value)
            # r21 (adversary A10 on 2cfd95d1): the width and precision are read by VALUE ({3:00001} is width 1), never by digit count
            if _py_format_spec_too_wide(spec, value):
                return _PY_NO_VALUE
            return format(value, spec)
        if isinstance(node, ast.UnaryOp) and type(node.op) in _PY_UNARYOPS:
            value = _py_constant_value(node.operand, depth + 1)
            return _PY_NO_VALUE if value is _PY_NO_VALUE else _PY_UNARYOPS[type(node.op)](value)
        if isinstance(node, ast.BinOp) and type(node.op) in _PY_BINOPS:
            left, right = _py_constant_value(node.left, depth + 1), _py_constant_value(node.right, depth + 1)
            if left is _PY_NO_VALUE or right is _PY_NO_VALUE:
                return _PY_NO_VALUE
            big = lambda x: isinstance(x, int) and abs(x) > 4096
            if isinstance(node.op, ast.Mult) and any(isinstance(x, (str, bytes, tuple)) for x in (left, right)):
                seq, n = (left, right) if isinstance(left, (str, bytes, tuple)) else (right, left)
                if not isinstance(n, int) or len(seq) * max(n, 0) > 1 << 16:
                    return _PY_NO_VALUE
            # r21 (adversary A11 on 2cfd95d1): a printf-style width or precision is read by value, a `*` one from its tuple item
            # ("%*s" % (65537, "3")), so no conversion pads or extends past _PY_FOLD_WIDTH_MAX characters beyond its value's own
            # spelling (r21 fix iteration 1, advisory A5 on 16d7d836: "%.*f" % (4096, 1e308) is 309 digits plus 4096, which is bounded)
            if isinstance(node.op, ast.Mod) and isinstance(left, (str, bytes)) and _py_printf_too_wide(left, right):
                return _PY_NO_VALUE
            if isinstance(node.op, (ast.Pow, ast.LShift)) and (big(right) or (isinstance(left, int) and left.bit_length() > 4096)):
                return _PY_NO_VALUE
            # r21 (A11 sibling): a power's result size is its base's bits times its exponent, so 2**4096 ** ... stays under the bound
            if isinstance(node.op, ast.Pow) and isinstance(left, int) and isinstance(right, int) and abs(left) > 1 \
                    and left.bit_length() * abs(right) > 1 << 16:
                return _PY_NO_VALUE
            return _PY_BINOPS[type(node.op)](left, right)
    except Exception:  # noqa: BLE001 -- an operation Python refuses builds no value
        return _PY_NO_VALUE
    return _PY_NO_VALUE


# r17: a line that ends one reading of a text (or one Python value) before the next starts. The census refuses a candidate holding a
# NUL (_hub_host_census_read), and a NUL is no joiner, so no host is read across it.
_HUB_HOST_READING_BREAK = "\x00"


# TEXT -> TEXT with every PowerShell comment blanked (by the PowerShell parser); one pwsh run fills it for the whole census.
_PS_CODE_TEXT_CACHE: dict[str, str] = {}
_PS_BLANK_COMMENTS = r"""param([string]$Dir, [int]$Count, [int]$BlankStrings = 0)
$ErrorActionPreference = 'Stop'
$utf8 = [System.Text.UTF8Encoding]::new($false)
$stringKinds = @('StringLiteral', 'StringExpandable', 'HereStringLiteral', 'HereStringExpandable')
for ($k = 0; $k -lt $Count; $k++) {
    $text = [System.IO.File]::ReadAllText((Join-Path $Dir "$k.in"), $utf8)
    $tokens = $null; $errors = $null
    [void][System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$tokens, [ref]$errors)
    if ($errors.Count -gt 0) { [System.IO.File]::WriteAllText((Join-Path $Dir "$k.err"), [string]$errors[0].Message, $utf8); continue }
    $chars = $text.ToCharArray()
    foreach ($t in $tokens) {
        $from = $t.Extent.StartOffset; $to = $t.Extent.EndOffset
        $keep = @()
        if ($BlankStrings -ne 0 -and $stringKinds -contains [string]$t.Kind) {
            $from++; $to--
            # mode 2 (r20, A9): the code inside an expandable string ($env:X, $(...)) stays, only its literal text is blanked
            if ($BlankStrings -eq 2 -and $null -ne $t.NestedTokens) { $keep = @($t.NestedTokens) }
        }
        elseif ($t.Kind -ne [System.Management.Automation.Language.TokenKind]::Comment) { continue }
        for ($i = $from; $i -lt $to; $i++) {
            $kept = $false
            foreach ($n in $keep) { if ($i -ge $n.Extent.StartOffset -and $i -lt $n.Extent.EndOffset) { $kept = $true; break } }
            if (-not $kept -and $chars[$i] -ne [char]10 -and $chars[$i] -ne [char]13) { $chars[$i] = [char]32 }
        }
    }
    [System.IO.File]::WriteAllText((Join-Path $Dir "$k.out"), [string]::new($chars), $utf8)
}
"""


def _ps_code_texts(texts) -> None:
    """Fill _PS_CODE_TEXT_CACHE for TEXTS with the PowerShell parser's own reading (r14, adversary on 2ec2c096, A1/A3: the hand lexer
    reset its quote at each line end, so a string spanning lines lost its `#` lines as comments). A text with a parse error, or no pwsh
    to parse it, is read whole, comments included (the census errs toward a finding); a probe that fails fails the census."""
    todo = [t for t in dict.fromkeys(texts) if t not in _PS_CODE_TEXT_CACHE]
    if not todo:
        return
    if PWSH is None:
        _PS_CODE_TEXT_CACHE.update((t, t) for t in todo)
        return
    with tempfile.TemporaryDirectory(prefix="hub-census-ps-") as tmp:
        work = Path(tmp)
        for k, t in enumerate(todo):
            with open(work / f"{k}.in", "w", encoding="utf-8", newline="") as fh:
                fh.write(t)
        probe = work / "blank-comments.ps1"
        probe.write_text(_PS_BLANK_COMMENTS, encoding="utf-8")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe), str(work), str(len(todo))],
                              capture_output=True, text=True, timeout=600)
        if done.returncode != 0 or done.stderr:
            raise AssertionError(f"hub-host census: the PowerShell comment probe failed rc={done.returncode}: {done.stderr[-1500:]}")
        for k, t in enumerate(todo):
            out = work / f"{k}.out"
            if out.exists():
                with open(out, encoding="utf-8", newline="") as fh:
                    _PS_CODE_TEXT_CACHE[t] = fh.read()
            elif (work / f"{k}.err").exists():
                _PS_CODE_TEXT_CACHE[t] = t
            else:
                raise AssertionError(f"hub-host census: the PowerShell comment probe left no answer for text {k} of {len(todo)}")


def _ps_code_text(text: str) -> str:
    _ps_code_texts([text])
    return _PS_CODE_TEXT_CACHE[text]


# (TEXT, mode) -> TEXT with every PowerShell comment AND the content of every string token blanked (offsets and line breaks kept);
# mode 2 keeps the code inside an expandable string.
_PS_CODE_MASK_CACHE: dict[tuple[str, int], str] = {}


def _realign_utf16_mask(text: str, mask: str) -> str:
    """MASK (built by .NET over UTF-16 code units) re-indexed by TEXT's code points (r20, adversary A13 on b2c1413f): a blanked
    character outside the BMP is two spaces in the mask but one character in TEXT, so every later offset drifted. Fails closed: a mask
    that does not line up with TEXT character for character (a blank or the same character) is an AssertionError."""
    out, j = [], 0
    for ch in text:
        if mask.startswith(ch, j):
            out.append(ch)
            j += 1
        elif ord(ch) > 0xFFFF and mask.startswith("  ", j):
            out.append(" ")
            j += 2
        elif mask.startswith(" ", j) and ch not in "\r\n":
            out.append(" ")
            j += 1
        else:
            raise AssertionError(f"the PowerShell code mask does not line up with its text at character {len(out)} ({ch!r})")
    if j != len(mask):
        raise AssertionError(f"the PowerShell code mask has {len(mask) - j} character(s) past the end of its text")
    return "".join(out)


def _ps_code_mask(text: str, mode: int = 1) -> str:
    """The live PowerShell CODE of TEXT, by the PowerShell parser: comments and string contents are blanks, every offset is kept, so
    a match found here is read back from TEXT at the same offset. r19 (carried adversary A5 on 03ebd5d2): a pin that searched the
    source text passed with the pinned value kept in a <# #> comment or an unused here-string while a live copy of another spelling
    differed. Fails closed: no pwsh, a parse error or a probe that fails is an AssertionError, never the source text.
    r20 (adversary A9 on b2c1413f): MODE 2 keeps the code inside an expandable string ("$env:COMPUTERNAME", "$(...)"), which mode 1
    blanks with the string's text, so a machine-name read inside a string is still seen."""
    if (text, mode) in _PS_CODE_MASK_CACHE:
        return _PS_CODE_MASK_CACHE[(text, mode)]
    if PWSH is None:
        raise AssertionError("the PowerShell code mask needs pwsh; a pin cannot tell live code from a comment or a string without it")
    with tempfile.TemporaryDirectory(prefix="hub-pin-ps-") as tmp:
        work = Path(tmp)
        with open(work / "0.in", "w", encoding="utf-8", newline="") as fh:
            fh.write(text)
        probe = work / "blank-comments.ps1"
        probe.write_text(_PS_BLANK_COMMENTS, encoding="utf-8")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe), str(work), "1", str(mode)],
                              capture_output=True, text=True, timeout=600)
        if done.returncode != 0 or done.stderr or not (work / "0.out").exists():
            err = (work / "0.err").read_text(encoding="utf-8") if (work / "0.err").exists() else done.stderr[-1500:]
            raise AssertionError(f"the PowerShell code mask failed rc={done.returncode}: {err}")
        with open(work / "0.out", encoding="utf-8", newline="") as fh:
            _PS_CODE_MASK_CACHE[(text, mode)] = _realign_utf16_mask(text, fh.read())
    return _PS_CODE_MASK_CACHE[(text, mode)]


def _only_live_match(pattern: str, text: str, flags: int, what: str, mask: str) -> re.Match:
    """The ONE match of PATTERN in the live code MASK of TEXT (comments and string contents blank), read back from TEXT at the same
    offset (r19, A5): a pinned copy kept in a comment or a string is not live code, so it never satisfies the pin."""
    live = _only_match(pattern, mask, flags, what)
    # a leading \s* may have run over blanked comment lines; the source is read from the line of the match's first code character
    first = len(live.group(0)) - len(live.group(0).lstrip()) + live.start()
    found = re.compile(pattern, flags).match(text, mask.rfind("\n", 0, first) + 1)
    if found is None:
        raise AssertionError(f"{what}: the live code line does not match {pattern!r} in the source text")
    return found


def _ps_literal_text(text: str, skip_lines: tuple = ()) -> str:
    """The literal text of every live PowerShell string of TEXT, in file order, joined with every blank removed and case folded (r20b,
    adversary A2/A3 on 8f276280): a name built at run time from string pieces -- & ('Set-' + 'Variable') -Name ('host' + 'Marker'),
    Get-Item ('Env:COMPUTER' + 'NAME') -- has no name in the code mask, but its pieces are string text, so a pin that searches this
    joined reading for the name sees it, whatever joins the pieces (+, -join, -f, Join-Path, an array). Reading the pieces of
    unrelated strings joined errs toward a finding. The code inside an expandable string ($env:X, $(...)) is code, not literal text.
    A physical line of TEXT that fully matches one of SKIP_LINES (a pinned shipped shape) is a reading break, never joined across.
    Each run of literal text is ended by _PS_PIECE_END where code (a quote, an operator, a nested $x) interrupts it, so a caller can
    tell a name spelled across pieces from one spelled whole inside one string; remove the marks to read the pieces joined."""
    full, code = _ps_code_mask(text, 0), _ps_code_mask(text, 2)
    out, at = [], 0
    for line in text.split("\n"):
        if any(p.fullmatch(line) for p in skip_lines):
            out.append(_HUB_HOST_READING_BREAK)
        else:
            for ch, c in zip(full[at:at + len(line)], code[at:at + len(line)]):
                if c == " " and not ch.isspace():
                    out.append(ch)
                elif not ch.isspace() and out and out[-1] != _PS_PIECE_END:
                    out.append(_PS_PIECE_END)
        at += len(line) + 1
    return "".join(out).casefold()


_PS_PIECE_END = "\x01"


def _ps_names_across_pieces(literal: str, names: re.Pattern) -> list[str]:
    """The NAMES found in the pieces of LITERAL (_ps_literal_text) read joined, beyond those found whole inside one piece: a name built
    at run time from two or more string pieces. A name kept whole in one string (dead text, a message) is not counted here."""
    joined = names.findall(literal.replace(_PS_PIECE_END, ""))
    for piece in literal.split(_PS_PIECE_END):
        for found in names.findall(piece):
            joined.remove(found)
    return joined


# r20b (adversary A2 on 8f276280): the names a lint write by a run-time name would spell in its string pieces -- the marker or the host
# list, a variable command or provider, a command run from a string -- and a call operator whose command is computed (& (...), & $x,
# & 'name', . (...)). The lint does neither.
_LINT_LITERAL_WRITE_NAMES = re.compile(r"hostmarker|hostnames|-variable|variable:|psvariable|invoke-expression|scriptblock|invokecommand"
                                       # r21 (A7 sibling on 2cfd95d1): an alias, function or content write named across pieces
                                       r"|-alias|alias:|function:|-content|-itemproperty|add-type|addscript|addcommand")
_PS_COMPUTED_CALL = re.compile(r"(?m)(?:^|[\s;|({=])[&.][ \t]*[($'\"]")
# r20b (adversary A3 on 8f276280): the machine-name sources a launcher read by a run-time name would spell in its string pieces.
_LAUNCHER_LITERAL_NAME_SOURCES = re.compile(r"env:|computername|machinename|gethostname")
# The one shipped line whose string text spells env: -- capture-reference-frame.ps1 WRITES the caller's extra variables (a write after
# the guard, never a read of the machine name) -- read as a reading break, exactly as shipped.
_LAUNCHER_ENV_WRITE_LINES = (
    re.compile(r'[ \t]*foreach \(\$k in \$ExtraEnv\.Keys\) \{ Set-Item -Path \("env:" \+ \$k\) -Value \(\[string\]\$ExtraEnv\[\$k\]\); '
               r'\$applied \+= \$k \}[ \t]*\r?'),
)


# r19 (A5 sibling): every code spelling of a write to the lint's $hostMarker -- a braced or scope-qualified variable, any assignment
# operator, Set-Variable / New-Variable naming it -- and of the HostMarker key or member it is published under.
_LINT_HOST_MARKER_WRITE = re.compile(r"(?i)(\$\{?(?:\w+:)?hostMarker\}?|(?<![\w$:.-])HostMarker|\.HostMarker)\s*((?:[-+*/%]|\?\?)?=)(?!=)"
                                     r"\s*([^;\n]*)|(?:Set|New)-Variable\b[^;\n]*\bhostMarker\b")
# The writes the lint makes, exactly and in file order: the pinned literal (its value checked by shape), its publication under the
# HostMarker key of the cached pattern set, and the reload from that set.
_LINT_HOST_MARKER_WRITES = [("$hostMarker", "=", "<the pinned literal>"), ("HostMarker", "=", "$hostMarker"),
                            ("$hostMarker", "=", "$patterns.HostMarker")]
# r20 (adversary A8 on b2c1413f): a variable write whose name may be computed (a command, its alias, the variable: drive, the
# session-state API), and the lint word-list table's one assignment and its plain member reads.
_LINT_DYNAMIC_VARIABLE_WRITE = re.compile(r"(?i)\b(?:Set|New|Clear|Remove)-Variable\b|\b(?:Set|New|Clear|Remove)-Item\b|\bvariable:"
                                          r"|\bPSVariable\b|(?<![\w$.-])(?:sv|nv|set|clv|rv|si|ni)(?![\w-])"
                                          # r20b (A2 sibling on 8f276280): a variable fetched for a .Value write, or code run from text
                                          r"|\bGet-Variable\b|\bInvoke-Expression\b|\bExecutionContext\b|(?<![\w$.-])(?:gv|iex)(?![\w-])"
                                          # r21 (adversary A7 on 2cfd95d1): a command renamed at run time (an alias or a function
                                          # made from a string), a variable written through a provider's content or item cmdlets
                                          # (Set-Content variable:hostMarker), or code built from text in another runspace or type
                                          r"|\b(?:Set|New|Import)-Alias\b|\balias:|\bfunction:|\b(?:Set|Add|Clear)-Content\b"
                                          r"|\b(?:Copy|Move|Rename)-Item(?:Property)?\b|\b(?:Set|Clear|New|Remove)-ItemProperty\b"
                                          r"|\bNew-PSDrive\b|\bscriptblock\b|\[powershell\]|\bAdd(?:Script|Command)\b|\bAdd-Type\b"
                                          r"|\bInvoke-Command\b|\bImport-Module\b|(?<![\w$.-])(?:sal|nal|ipal|sc|ac|clc|cpi|cpp|copy|cp"
                                          r"|mi|mp|move|mv|rni|rnp|ren|sp|clp|ndr|mount|icm|ipmo)(?![\w-])")
_LINT_LISTS_ASSIGN = re.compile(r"(?i)\$lists[ \t]*=[ \t]*Get-LocalPlaybackLintWordLists[ \t]*\r?$", re.MULTILINE)
# r20 fix iteration 1 (adversary A3 on b48bb912): a read is a member copied into a new array -- `@($lists.X)` or `@($lists.X | ...)` --
# so neither `($lists.HostNames)[2] = ...` nor an alias of the member array can change the table.
_LINT_LISTS_READ = re.compile(r"(?i)(?<=@\()\$lists\.\w+(?=\)|[ \t]*\|)")
# A live code line that reads the machine name, by any source (r20, adversary A9 on b2c1413f: the r19 line pattern wanted the compare
# AFTER the name, so `[string]::Equals('BACHELOR', $env:COMPUTERNAME, ...)` and a compare split over lines were never seen). The rule is
# now a closed set of the lines that READ the name at all: the guard condition, its refusal message, and a record `key = $env:COMPUTERNAME`.
_LAUNCHER_MACHINE_NAME_LINE = re.compile(r"(?im)^.*(?:\bCOMPUTERNAME\b|\bMachineName\b|\bGetHostName\b|\bhostname\b|"
                                         r"\benv:(?![\w{])|\bGetEnvironmentVariables?\b).*$")
# r20 fix iteration 1 (adversary A4 on b48bb912): an environment read by a computed name (('COMPUTER'+'NAME')) has no name in the
# mask, so a launcher reads the environment by method only in the two shipped save/pass-through shapes.
_LAUNCHER_ENV_READ_LINES = (
    re.compile(r"[ \t]*foreach \(\$key in \$envNames\) \{ \$saved\[\$key\] = \[Environment\]::GetEnvironmentVariable\(\$key\) \}[ \t]*\r?"),
    re.compile(r"[ \t]*-AmbientEnvironment \(\[System\.Environment\]::GetEnvironmentVariables\(\)\)[ \t]*\r?"),
)
# The name passed as a string ([Environment]::GetEnvironmentVariable('COMPUTERNAME'), $all['COMPUTERNAME']): its text is blank in the
# mask, so a live string token whose whole text is the name is found in the source and kept when the mask still holds its quotes.
_LAUNCHER_MACHINE_NAME_STRING = re.compile(r"(?i)(['\"])COMPUTERNAME\1")
_LAUNCHER_MACHINE_NAME_RECORD = re.compile(r"(?i)[ \t]*[A-Za-z_]\w*[ \t]*=[ \t]*\$env:COMPUTERNAME[ \t]*;?[ \t]*\r?")
_LAUNCHER_REFUSAL_MESSAGE = re.compile(r'(?i)[ \t]*\[Console\]::Error\.WriteLine\("[ \t]*\$env:COMPUTERNAME[ \t]*"\)[ \t]*\r?')


def _launcher_guard_line(text: str, what: str) -> re.Match:
    """The ONE live guard condition line of a launcher TEXT, as its match in TEXT (r19, A5): found in the live code only, and the
    only live line that compares COMPUTERNAME, so a guard kept in a here-string or comment beside a live guard of another shape
    fails. Callers locate the line by the match's offset, never by searching for its text (an identical copy may come first).
    r20 (A9): every other live line that reads the machine name -- in code or inside an expandable string, in any spelling or
    operator order -- must be the refusal message right after the guard or a bare record of the name; any other is an AssertionError."""
    mask = _ps_code_mask(text)
    line = _only_live_match(LAUNCHER_GUARD_IF_START, text, 0, what, mask)
    code = _ps_code_mask(text, 2)
    guard_end = code.find("\n", line.start())
    others = []
    for m in _LAUNCHER_MACHINE_NAME_LINE.finditer(code):
        if m.start() == line.start():
            continue
        if _LAUNCHER_MACHINE_NAME_RECORD.fullmatch(m.group(0)) or any(p.fullmatch(m.group(0)) for p in _LAUNCHER_ENV_READ_LINES):
            continue
        if m.start() == guard_end + 1 and _LAUNCHER_REFUSAL_MESSAGE.fullmatch(m.group(0)):
            continue
        others.append(text[m.start():m.end()].strip())
    for m in _LAUNCHER_MACHINE_NAME_STRING.finditer(text):
        if mask[m.start()] == m.group(1) and mask[m.end() - 1] == m.group(1):
            start = text.rfind("\n", 0, m.start()) + 1
            others.append(text[start:text.find("\n", m.end()) if "\n" in text[m.end():] else len(text)].strip())
    # r20b (adversary A3 on 8f276280): a read by a run-time name (Get-Item ('Env:COMPUTER' + 'NAME'), gi, any cmdlet or join) spells
    # its source in string pieces; the launchers' literal text names no machine-name source at all.
    others += [f"string text spells {s!r}"
               for s in _LAUNCHER_LITERAL_NAME_SOURCES.findall(_ps_literal_text(text, _LAUNCHER_ENV_WRITE_LINES).replace(_PS_PIECE_END, ""))]
    # r21 fix iteration 1 (adversary A2 on 16d7d836): a backtick inside a name (${env:COMPUTERNA`ME}) hides it from every pattern above
    others += [f"a backtick escapes a name: {ln}" for ln in _ps_escaped_code_lines(text)]
    if others or not _LAUNCHER_MACHINE_NAME_LINE.fullmatch(code[line.start():guard_end if guard_end >= 0 else len(code)]):
        raise AssertionError(f"{what}: {len(others)} other live line(s) read the machine name; the guard condition must be the only "
                             f"compare, beside its refusal message and bare records: {others[:3]}")
    return line


def _ps_escaped_code_lines(text: str) -> list[str]:
    """Each live code line of TEXT holding a backtick that is not a line continuation (r21 fix iteration 1, adversary A2 on 16d7d836):
    PowerShell drops the backtick of `Set-Var`iable` or `${hostMar`ker}` or `${env:COMPUTERNA`ME}` when it resolves the name, so the
    name is not in the code mask's spelling and no pin pattern sees it. Comments and string text (where `n is an escape) are not code."""
    code = _ps_code_mask(text, 2)
    out = []
    for m in re.finditer(r"`(?!\r?\n|\Z)", code):
        start = code.rfind("\n", 0, m.start()) + 1
        end = code.find("\n", m.start())
        out.append(text[start:end if end >= 0 else len(text)].strip())
    return out


def _hub_host_census_prime(files) -> None:
    """Parse every PowerShell candidate of FILES in ONE pwsh run (each text is then read from the cache)."""
    _ps_code_texts([_hub_host_census_read(p, r) for p, r in files if p.suffix.lower() in _HUB_HOST_PS_SUFFIXES])


# A shell heredoc opener: `<<` or `<<-`, blanks, then one shell word (quoted pieces, escaped characters and plain characters).
# r20b (adversary A1 on 8f276280): a double-quoted piece may hold a backslash-escaped quote ("E\"OF"), so it ends at an unescaped quote.
_SHELL_HEREDOC_OPENER = re.compile(r"<<(-?)[ \t]*((?:'[^'\n]*'|\"(?:[^\"\\\n]|\\.)*\"|\\.|[^\s;&|<>()'\"\\])+)")
# The pieces of a shell word for quote removal: a single-quoted piece (no escapes), a double-quoted piece, an escaped character, a
# plain character.
_SHELL_WORD_PIECE = re.compile(r"'([^']*)'|\"((?:[^\"\\]|\\.)*)\"|\\(.)|(.)", re.DOTALL)


def _shell_quote_removal(word: str) -> str:
    """WORD after the shell's quote removal (POSIX 2.2, 2.7.4: a heredoc delimiter is its word after quote removal). r20b (adversary A1
    on 8f276280): inside double quotes a backslash escapes only $ ` " \\ and a newline and is otherwise kept ("E\\$OF" is E$OF, "a\\b"
    is a\\b); r20 removed every backslash after a double quote's content was taken whole, so the delimiter kept its backslash."""
    out = []
    for m in _SHELL_WORD_PIECE.finditer(word):
        single, double, escaped, plain = m.groups()
        if single is not None:
            out.append(single)
        elif double is not None:
            out.append(re.sub(r"\\([$`\"\\\n])", r"\1", double))
        else:
            out.append(escaped if escaped is not None else plain)
    return "".join(out)


def _shell_arithmetic_open(bare: str) -> bool:
    """True when BARE (a line's unquoted, unescaped text so far) leaves a shell arithmetic `((` open (r21 fix iteration 1, adversary
    A1 on 16d7d836: counting `((` and `))` substrings read $((((1)+2))) as still open). Read as a paren stack: outside arithmetic
    `((` opens one and `(` a group or subshell ($(cat <<EOF opens its heredoc); inside it every `(` is a group, `)` closes the
    innermost group, and `))` closes the arithmetic once no group is left in it."""
    stack: list[str] = []
    i, n = 0, len(bare)
    while i < n:
        ch = bare[i]
        if ch == "(":
            if "A" not in stack and bare[i + 1:i + 2] == "(":
                stack.append("A")
                i += 2
                continue
            stack.append("(")
        elif ch == ")" and stack:
            if stack[-1] == "A":
                if bare[i + 1:i + 2] == ")":
                    stack.pop()
                    i += 2
                    continue
            else:
                stack.pop()
        i += 1
    return "A" in stack


class _ShellArithmeticReader:
    """_shell_arithmetic_open over a line's growing bare text, each character read once (r22 fix iteration 2, adversary A1 on 9d150fbc:
    the one-shot reader re-read the whole prefix at every character, quadratic in the line). A `(` or `)` that ends the text so far
    waits for the next character, which decides whether it is half of `((` / `))`; until then it is read as the one-shot reader reads
    a last character. `reads` counts every character visit of every instance (the scaling pin reads it)."""

    reads = 0

    def __init__(self) -> None:
        self.stack: list[str] = []
        self.i = 0

    def open(self, bare: "list[str]") -> bool:
        stack, i, n = self.stack, self.i, len(bare)
        while i < n:
            ch = bare[i]
            _ShellArithmeticReader.reads += 1
            if ch in "()" and i + 1 >= n:
                break
            nxt = bare[i + 1] if i + 1 < n else ""
            if ch == "(":
                if "A" not in stack and nxt == "(":
                    stack.append("A")
                    i += 2
                    continue
                stack.append("(")
            elif ch == ")" and stack:
                if stack[-1] == "A":
                    if nxt == ")":
                        stack.pop()
                        i += 2
                        continue
                else:
                    stack.pop()
            i += 1
        self.i = i
        if i < n:  # the pending last `(` or `)`, read as the end of the text
            if bare[i] == "(":
                return True if "A" in stack else False
            return "A" in (stack[:-1] if stack and stack[-1] != "A" else stack)
        return "A" in stack


def _git_env() -> "dict[str, str]":
    """The environment of every git call in this file: the caller's, without any GIT_TRACE* variable, so a read-only call never appends
    to a trace destination the caller named (r22 fix iteration 2, adversary A4 on 9d150fbc)."""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_TRACE")}


def _hash_code_lines(text: str, path: Path) -> list[str]:
    """The code text of each physical line of a `#`-comment file that is not Python or PowerShell (a shell script, YAML, CMake,
    qmake, a suffix-less file): string contents kept. r14 (adversary on 2ec2c096, A1): a quote stays open across lines, as a shell, YAML
    and CMake string does, so a `#` line inside one is string text. Inside a double quote a backslash or a backtick escapes the next
    character (reading too much is the safe side). r17 (adversary advisory A3 on 38fdfaa7): inside a single quote nothing escapes (a
    shell and YAML read x='C:\\' as a closed string), so a comment after it is a comment.
    r19 (carried adversary A7 on 03ebd5d2): three strings open with no quote character, and their text is kept whole, `#` lines
    included: a shell heredoc (`<<WORD`, `<<-WORD`, a quoted or escaped WORD; every hash file but YAML, where `<<` is a merge key)
    up to its WORD line; a YAML block scalar (`|` or `>` with any indicator, ending a code line of a .yml/.yaml file) over every
    blank or more-indented line; and a CMake bracket argument (`[=*[` up to the `]=*]` of the same level). A CMake bracket comment
    (`#[=*[` up to its close) is a comment across its lines, and code after its close is code."""
    suffix, name = path.suffix.lower(), path.name.lower()
    anywhere = suffix in _HUB_HOST_HASH_ANYWHERE_SUFFIXES or name in _HUB_HOST_HASH_COMMENT_NAMES
    cmake = suffix == ".cmake" or name == "cmakelists.txt"
    yaml = suffix in (".yml", ".yaml")
    out: list[str] = []
    quote = ""
    heredocs: list[tuple[str, bool]] = []  # (WORD, tabs stripped) of each heredoc still open, oldest first
    block_indent: int | None = None  # the YAML block scalar's parent indent (-1 at top level) while its text runs
    bracket: tuple[str, bool] | None = None  # (the close, kept) of an open CMake bracket argument (kept) or comment
    for line in _physical_lines(text):
        if heredocs:
            out.append(line)
            word, tabs = heredocs[0]
            if (line.lstrip("\t") if tabs else line) == word:
                heredocs.pop(0)
            continue
        if block_indent is not None:
            body = line.lstrip()
            # at top level (-1) every line is text up to a document marker (`---` or `...` at column 0)
            marker = line.rstrip() in ("---", "...") or line.startswith(("--- ", "... "))
            if not body or (not marker if block_indent < 0 else len(line) - len(body) > block_indent):
                out.append(line)
                continue
            block_indent = None
        code, i, n = [], 0, len(line)
        # r21 (adversary A8 on 2cfd95d1): the unquoted, unescaped text of the line so far, where an arithmetic `((` is counted; a
        # quoted or escaped `((` (: '((') is an argument's text and opens no arithmetic, so a heredoc after it still opens.
        bare: list[str] = []
        arithmetic = _ShellArithmeticReader()  # r22 fix 2 (A1 on 9d150fbc): reads `bare` once, not its whole prefix per character
        escaped_next = False
        while i < n:
            ch = line[i]
            was_quoted = bool(quote)
            if bracket:
                end = line.find(bracket[0], i)
                stop = n if end < 0 else end + len(bracket[0])
                code.append(line[i:stop] if bracket[1] else " " * (stop - i))
                i = stop
                if end >= 0:
                    bracket = None
                continue
            if quote:
                if ch in "\\`" and quote == '"':
                    code.append(line[i:i + 2])
                    i += 2
                    continue
                if ch == quote:
                    quote = ""
            elif ch in "\"'":
                quote = ch
            elif cmake and (m := re.match(r"#?\[(=*)\[", line[i:])):
                bracket = ("]" + m.group(1) + "]", not m.group(0).startswith("#"))
                code.append(m.group(0) if bracket[1] else " " * len(m.group(0)))
                i += len(m.group(0))
                continue
            elif ch == "#" and (anywhere or i == 0 or line[i - 1].isspace()) \
                    and not (i >= 2 and line[i - 1] in " \t" and (len(line[:i - 1]) - len(line[:i - 1].rstrip("\\"))) % 2):
                # r20 fix iteration 1 (adversary A5 on b48bb912): a blank escaped by a backslash (`prefix\ #PC-MINI3`) is word text, so
                # the `#` after it continues the word and opens no comment
                break
            elif not yaml and line[i - 1:i] != "<" and (m := _SHELL_HEREDOC_OPENER.match(line, i)) \
                    and not arithmetic.open(bare):
                # a here-string (<<<) opens nothing: its third `<` fails the match here and the guard above at the next `<`; an
                # arithmetic shift ($((1 << 2))) is inside an open `((` and opens nothing either.
                # r20 (adversary A5 on b2c1413f): the WORD is any shell word -- digits (<<123), empty quotes (<<''), mixed quoting
                # (E"O"F) -- and its delimiter is the word after quote removal, so `<<''` ends at the first empty line.
                heredocs.append((_shell_quote_removal(m.group(2)), bool(m.group(1))))
                code.append(m.group(0))
                i = m.end()
                continue
            if not was_quoted and not quote:
                bare.append(" " if escaped_next else ch)
                escaped_next = not escaped_next and ch == "\\"
            else:
                escaped_next = False
            code.append(ch)
            i += 1
        out.append("".join(code))
        if yaml and not quote:
            # the indent of the indicator's line is the parent's (or less, for `- key: |`: more lines read, the safe side)
            stripped = "".join(code).strip()
            head = re.match(r"(.*?)(?:^|\s)[|>](?:[1-9][-+]?|[-+][1-9]?)?\Z", stripped)
            if head:
                indent = len(line) - len(line.lstrip())
                block_indent = -1 if indent == 0 and head.group(1) in ("", "---") else indent
    return out


def _hub_host_census_code_lines(path: Path, rel: str) -> list[str]:
    """The code text of PATH, one logical line per entry: comments removed, string contents kept (r13, adversary pass 24 A10: a comment
    after code, or a commented-out marker, is not code). Unreadable or undecodable input fails the census (_hub_host_census_read).
    r13 (adversary pass 25 A7/A9): where a file has two possible readings, the census reads BOTH and keeps every line of each (a C
    file with and without trigraph replacement; any other file with and without backslash-newline joining, which a shell, Python and
    CMake apply and PowerShell does not)."""
    text = _hub_host_census_read(path, rel)
    kind = _hub_host_census_kind(path)
    if kind == "c":
        readings = [text]
        if "??" in text:
            readings.append(re.sub(r"\?\?[=(/)'<!>-]", lambda m: _C_TRIGRAPHS[m.group(0)], text))
        # r18 (carried adversary A6 on 03ebd5d2): the digraphs <: :> <% %> %: are the tokens [ ] { } #, so each reading is read a
        # second time with them spelled canonically. C's rule (every <: is a digraph) is used: C++'s exception (`<::` before a
        # character that is not `:` or `>`) only ever yields a `<`, which builds no marker, so reading more is the safe side.
        readings += [re.sub(r"<:|:>|<%|%>|%:", lambda m: _C_DIGRAPHS[m.group(0)], r) for r in readings
                     if re.search(r"<:|:>|<%|%>|%:", r)]
        # r20 (adversary A6 on b2c1413f): a raw string's delimiter sits between two joined pieces (R"tag(VIRTUAL-)tag" R"tag(TEN)tag"),
        # and a delimiter is no joiner; each reading is read once more with every raw string spelled as a plain string of its text.
        # r21 (adversary A9 on 2cfd95d1): the raw text is escaped as a plain string spells it (\ " and a line break), so a quote or a
        # /* in the raw text (R"x("/* PC-)x") stays string text and never closes the plain string or opens a comment.
        readings += [_C_RAW_STRING.sub(lambda m: '"' + _c_plain_string_text(m.group(2)) + '"', r) for r in readings
                     if _C_RAW_STRING.search(r)]
        out = [ln for reading in readings
               for ln in [_HUB_HOST_READING_BREAK, *(_c_line_scan(ln, start)[2] for ln, start in _c_logical_lines(reading))]]
    else:
        out = _hub_host_census_other_code_lines(path, text, kind)
    # r17 (adversary A2 on 38fdfaa7): a value written with escapes names no host in its source spelling, so every line is read a
    # second time with its escapes decoded (the whole text at once, so a piece on the next line stays next to it).
    decoded = [_hub_host_decode_escapes(ln) for ln in out]
    # r20 (adversary A6 on b2c1413f): C and C++ read EVERY hex digit after \x ("VIRTUAL-\x000054" "EN" is VIRTUAL-TEN), Python and
    # most others exactly two; a line is read a third time with the C rule when that differs.
    greedy = [_hub_host_decode_escapes(ln, c_hex=True) for ln in out]
    readings = [out] + [r for r in (decoded, greedy) if r != out]
    if len(readings) == 3 and readings[1] == readings[2]:
        readings.pop()
    return [ln for k, r in enumerate(readings) for ln in ([_HUB_HOST_READING_BREAK] if k else []) + r]


def _hub_host_census_other_code_lines(path: Path, text: str, kind: str | None) -> list[str]:
    """_hub_host_census_code_lines for a file outside the C family; each reading starts after a reading break."""
    # r14 (adversary on 2ec2c096, A1/A2/A3): Python and PowerShell text is read by the language's own tokenizer, once, before any joining,
    # so the joined reading never pulls a code line into a comment; every other text is split at LF only.
    suffix = path.suffix.lower()
    lines = []
    if suffix == ".py" or suffix in _HUB_HOST_PS_SUFFIXES:
        code = _py_code_text(text) if suffix == ".py" else _ps_code_text(text)
        for reading in dict.fromkeys((code, _HUB_HOST_BACKSLASH_JOIN.sub("", code))):
            lines.append(_HUB_HOST_READING_BREAK)
            lines.extend(_physical_lines(reading))
        if suffix == ".py":
            # r14 fix iteration 2 (adversary A8 on 03ebd5d2): the source spelling hides a value built by implicit concatenation
            # ("VIRTUAL-" "TEN") or an escape ("VIRTUAL-\x54EN"); every str constant Python itself builds is read too.
            lines.extend(_py_string_constant_lines(text))
    else:
        for reading in dict.fromkeys((text, _HUB_HOST_BACKSLASH_JOIN.sub("", text))):
            lines.append(_HUB_HOST_READING_BREAK)
            lines.extend(_hash_code_lines(reading, path) if kind == "hash" else _physical_lines(reading))
    # a PowerShell backtick-newline continues the CODE line as whitespace (a backtick at the end of a comment continues nothing)
    out: list[str] = []
    carry = None
    for ln in lines:
        ln = ln if carry is None else carry + " " + ln
        if ln.endswith("`"):
            carry = ln[:-1]
            continue
        out.append(ln)
        carry = None
    if carry is not None:
        out.append(carry)
    return out


# r17 (adversary A2 on 38fdfaa7): the escapes a compiler, interpreter or parser turns into one character -- \xHH, \x{H..}, \uHHHH,
# \u{H..}, \UHHHHHHHH, octal \ooo, Python \N{NAME}, PowerShell `u{H..}, and the numeric character references &#ddd; / &#xHH;. A
# backslash or backtick before any other character is read as a joiner by _hub_host_mention_pattern (the safe side either way).
_HUB_HOST_ESCAPE = re.compile(r"\\[xX]\{([0-9A-Fa-f]{1,6})\}|\\x([0-9A-Fa-f]{2})|\\u\{([0-9A-Fa-f]{1,6})\}|\\u([0-9A-Fa-f]{4})"
                              r"|\\U([0-9A-Fa-f]{8})|\\([0-7]{1,3})|\\N\{([A-Za-z0-9 \-]+)\}|`u\{([0-9A-Fa-f]{1,6})\}"
                              r"|&#[xX]([0-9A-Fa-f]{1,6});|&#([0-9]{1,7});")
_HUB_HOST_ESCAPE_BASES = (16, 16, 16, 16, 16, 8, None, 16, 16, 10)
# The same escapes with C's \x rule: every hex digit that follows belongs to the escape.
_HUB_HOST_ESCAPE_C = re.compile(_HUB_HOST_ESCAPE.pattern.replace(r"|\\x([0-9A-Fa-f]{2})|", r"|\\x([0-9A-Fa-f]+)|", 1))
assert _HUB_HOST_ESCAPE_C.pattern != _HUB_HOST_ESCAPE.pattern
# r20 (adversary A6 on b2c1413f): a C++ raw string literal, its delimiter (group 1) and its text (group 2).
_C_RAW_STRING = re.compile(r'(?<!\w)(?:u8|[uUL])?R"([^ ()\\\t\n]{0,16})\((.*?)\)\1"', re.DOTALL)


def _c_plain_string_text(raw: str) -> str:
    """RAW (a raw string's text) spelled inside a plain C string: a backslash, a quote and a line break escaped (r21, adversary A9 on
    2cfd95d1), so the plain string ends where the raw one did and its text holds no comment or quote of its own. r21 fix iteration 1
    (adversary A3 on 16d7d836): a line break is kept as a break, the string closed before it and reopened after it ("" NEWLINE
    "PC-"), so the text after the break starts its line as a string piece, never after an escape's letter (\\nPC-)."""
    escaped = raw.replace("\\", "\\\\").replace('"', '\\"')
    return re.sub(r"\r\n|\r|\n", lambda m: '"' + m.group(0) + '"', escaped)


def _hub_host_decode_escapes(line: str, c_hex: bool = False) -> str:
    """LINE with each escape of _HUB_HOST_ESCAPE replaced by its character (one that names no character is kept as written); with
    C_HEX, \\x takes every hex digit that follows (C and C++), not two."""

    def one(m: re.Match) -> str:
        for k, base in enumerate(_HUB_HOST_ESCAPE_BASES, start=1):
            value = m.group(k)
            if value is not None:
                try:
                    return unicodedata.lookup(value) if base is None else chr(int(value, base))
                except (KeyError, ValueError, OverflowError):
                    return m.group(0)
        return m.group(0)

    return (_HUB_HOST_ESCAPE_C if c_hex else _HUB_HOST_ESCAPE).sub(one, line)


# r17 (adversary A2 on 38fdfaa7): what may sit between two characters of a host when a language joins literals -- blanks and line
# ends, quotes and backticks, the concatenation operators + . & | ~, a backslash, the parentheses of a C++ raw string, and a string
# prefix (u8, u, U, L, R, u8R, r, b, rb, f, @, $) just before a quote. A comma, a semicolon or a name is no joiner: two list members
# or two statements build no host.
_HUB_HOST_JOINER_CHARS = r"\s\"'`+.&|~\\()"
_HUB_HOST_JOINER = (r"(?:[" + _HUB_HOST_JOINER_CHARS + r"]|(?<=[" + _HUB_HOST_JOINER_CHARS + r"])(?:u8R?|[uUL]R|[rRbBuUfFL]{1,2}|[@$])"
                    r"(?=[\"']))*")


def _hub_host_mention_pattern(hosts: list[str]) -> re.Pattern:
    """A hub host as a whole token, any case, its characters possibly split by joiners (group h<k> is HOSTS[k])."""
    alternatives = "|".join(f"(?P<h{k}>" + _HUB_HOST_JOINER.join(re.escape(c) for c in h) + ")" for k, h in enumerate(hosts))
    return re.compile(r"(?<![\w\-])(?:" + alternatives + r")(?![\w\-])", re.IGNORECASE)


def _hub_host_code_mentions() -> dict[str, set[str]]:
    """rel path -> the hub hosts (upper case) that its code text names as a whole token, any case. r17 (adversary A2 on 38fdfaa7): the
    code text is read whole (a piece on the next line joins it), and a host may be split by joiners ("VIRTUAL-" "TEN")."""
    hosts = [h.upper() for h in _config()["hubHosts"]]
    token = _hub_host_mention_pattern(hosts)
    found: dict[str, set[str]] = {}
    files = _hub_host_census_files()
    _hub_host_census_prime(files)
    for path, rel in files:
        for m in token.finditer("\n".join(_hub_host_census_code_lines(path, rel))):
            found.setdefault(rel, set()).add(hosts[int(m.lastgroup[1:])])
    return found


def _hub_host_census_read(path: Path, rel: str) -> str:
    """r4 (sol r3b HOST-CENSUS-UNREADABLE-SOURCE): a candidate the census cannot read FAILS the census (it may hold a copy of the list);
    it is never skipped silently.
    r11 (adversary pass 22 advisory A7): a BOM-marked file is decoded by its BOM (a UTF-16 copy of the list is read, not NUL-separated);
    any other file must be strict UTF-8 with no NUL, or it fails the census as unreadable (no silent replacement decoding)."""
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise AssertionError(f"hub-host census could not read {rel}: {exc!r} -- an unread candidate is an incomplete census") from exc
    for bom, codec in ((b"\xff\xfe\x00\x00", "utf-32"), (b"\x00\x00\xfe\xff", "utf-32"), (b"\xef\xbb\xbf", "utf-8-sig"),
                       (b"\xff\xfe", "utf-16"), (b"\xfe\xff", "utf-16")):
        if data.startswith(bom):
            break
    else:
        codec = "utf-8"
    try:
        text = data.decode(codec)
    except UnicodeDecodeError as exc:
        raise AssertionError(f"hub-host census could not decode {rel} as {codec}: {exc} -- an unread candidate is an incomplete census") from exc
    if "\x00" in text:
        raise AssertionError(f"hub-host census read a NUL in {rel} ({codec}): not source text -- an unread candidate is an incomplete census")
    return text


_C_RAW_PREFIX = re.compile(r"(?:^|[^\w])(?:u8|[uUL])?R\Z")
# The pp-number before a `'`: it starts with a digit (or `.` digit), so the `'` is a digit separator, not a character literal.
_C_DIGIT_SEPARATOR = re.compile(r"(?<![\w.'])\.?\d[\w.']*\Z")
# Translation phase 1 (C, and C++ before C++17): each trigraph is its character, so `??/` + newline is a splice (adversary pass 25 A7).
_C_TRIGRAPHS = {"??=": "#", "??(": "[", "??/": "\\", "??)": "]", "??'": "^", "??<": "{", "??!": "|", "??>": "}", "??-": "~"}
_C_DIGRAPHS = {"<:": "[", ":>": "]", "<%": "{", "%>": "}", "%:": "#"}


def _c_line_scan(line: str, state) -> tuple[bool, object, str]:
    """(has code, state after the line, code text) for one C-family line, read left to right: `/* ... */` (across lines), `//` to the line end,
    string / character literals (a comment opener inside one is text), and C++ raw string literals R"d( ... )d" (across lines; r4
    adversary pass 10 advisory A1: `R"(` + a `/*` line + `)"` was read as an open block comment and hid the live list after it).
    STATE is False (code), True or "/*" (inside a block comment), or the closing `)d"` of an open raw string. A line inside a raw string
    is string content, which the census counts like any quoted text.
    r8 (adversary pass 18 advisory A2): a backslash-newline inside a string or character literal continues it, so STATE may also be
    "\\" + the open quote; the next line starts inside that literal (its `/*` is text, not a comment opener).
    r11 (adversary pass 22 advisory A6): translation phase 2 splices the LAST backslash of a line with the newline before any escape is
    paired, so in `"...\\` + LF the backslash before it escapes the next line's first character. STATE is then "\\\\" + the open quote,
    and the next line starts inside the literal with its first character escaped.
    r13 (adversary pass 24 A10): the third value is the CODE TEXT of the line -- each comment replaced by one blank, string, character
    and raw-string contents kept -- so a comment after code is not read as a mention, nor a commented-out marker as a copy."""
    i, n, has_code, quote, continued = 0, len(line), False, "", ""
    code: list[str] = []
    if state is True:
        state = "/*"
    if state in ('\\"', "\\'"):
        quote, state, has_code = state[1], False, True
    elif state in ('\\\\"', "\\\\'"):
        quote, state, has_code, i = state[2], False, True, 1
        code.append(line[:1])
    while i < n:
        if state == "/*":
            end = line.find("*/", i)
            if end < 0:
                return has_code, "/*", "".join(code)
            i, state = end + 2, False
            code.append(" ")
            continue
        if state:
            has_code = True
            end = line.find(state, i)
            if end < 0:
                code.append(line[i:])
                return True, state, "".join(code)
            code.append(line[i:end + len(state)])
            i, state = end + len(state), False
            continue
        ch = line[i]
        if quote:
            if ch == "\\":
                if i + 1 >= n:
                    continued = "\\"  # the phase-2 splice itself
                elif i + 2 >= n and line[i + 1] == "\\":
                    continued = "\\\\"  # an escape whose target is past the splice: the next line's first character
                code.append(line[i:i + 2])
                i += 2
                continue
            if ch == quote:
                quote = ""
        elif ch == '"' and _C_RAW_PREFIX.search(line[:i]) and line.find("(", i + 1) >= 0:
            has_code = True
            opener = line.find("(", i + 1)
            state = ")" + line[i + 1:opener] + '"'
            code.append(line[i:opener + 1])
            i = opener + 1
            continue
        elif ch == "'" and _C_DIGIT_SEPARATOR.search(line[:i]) and line[i + 1:i + 2].isalnum():
            has_code = True  # r13 (adversary pass 25 A6): a C++14 digit separator (1'000) opens no character literal
        elif ch in "\"'":
            quote, has_code = ch, True
        elif line.startswith("//", i):
            break
        elif line.startswith("/*", i):
            state = "/*"
            code.append(" ")
            i += 2
            continue
        elif not ch.isspace():
            has_code = True
        code.append(ch)
        i += 1
    if quote and continued:
        return True, continued + quote, "".join(code)
    return has_code, state, "".join(code)


def _hub_host_census_comment_line(line: str, suffix: str, in_block: bool = False) -> bool:
    """True when the census skips LINE as a comment. In a C-family file a `#` line is a preprocessor directive -- code -- so a
    `#define HOSTS { "VIRTUAL-TEN" }` copy is counted (r2, adversary pass 4 advisory A3); elsewhere `#` opens a comment.
    r4 (sol r3b HOST-CENSUS-POINTER-LINE): a C-family line is a comment only when it has no code outside comments, read with the
    block-comment state the census carries from the previous lines (IN_BLOCK). A ` * ` continuation line is skipped only inside a
    `/* ... */` block; outside one, `* out = "VIRTUAL-TEN";` is live pointer-assignment code and is counted. Outside the C family,
    `//`, `/*` and `*` open no comment (PowerShell, Python and YAML comment with `#`), so only a `#` line is skipped there."""
    if suffix.lower() in _C_FAMILY_SUFFIXES:
        return not _c_line_scan(line, in_block)[0]
    return line.lstrip().startswith("#")


def _hub_host_census_block_after(line: str, suffix: str, in_block):
    """The comment / raw-string state after LINE (C family only; other languages have no `/* */` comment)."""
    return suffix.lower() in _C_FAMILY_SUFFIXES and _c_line_scan(line, in_block)[1]


# The lint's HostNames entries that are not machine names (loopback spellings and the generic phrase). Any other entry must be a hub
# host of hub-hosts.json (r11, A8): a new alias is added here deliberately, never picked up by a name filter.
LINT_HOST_ALIASES = ("localhost", "hub vm", "127.0.0.1", "::1", "loopback")


def _machine_shaped_names(names) -> list[str]:
    """A hyphenated machine name (virtual-ten, pc-mini3), not localhost / an address / 'hub vm'.

    Case-insensitive and lower-cased, as PowerShell's -match and the (?i) lint patterns read it (pass 4 advisory A2: a case-sensitive
    filter dropped an upper-case 'PC-MINI1' and the equality still passed)."""
    return [n.lower() for n in names if re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)+", n, re.IGNORECASE)]


class HubHostListCopyCensusTests(unittest.TestCase):
    """HUB-HOSTS-ADD-PC-MINI3-1: a copy of the list that the pins below do not know about would keep the old host set unnoticed."""

    def test_no_unpinned_copy_of_the_list_exists(self):
        found = set()
        # r13 (adversary pass 24 A8/A9/A10, the siblings of the mention census): the same file walk (every source suffix; an unlistable
        # subtree or an unreadable file fails) and the same code text (logical lines; a comment is not a copy).
        files = _hub_host_census_files()
        _hub_host_census_prime(files)
        # r18 (carried adversary A6 on 03ebd5d2): the code text is read whole, as the mention census reads it (r17), so a declaration
        # whose tokens sit on several lines (`kHubHosts[]` NEWLINE `= {`, a guard compare split inside its parentheses) is a copy; a
        # reading break (NUL) is no blank, so two readings never join.
        for path, rel in files:
            code = "\n".join(_hub_host_census_code_lines(path, rel))
            if any(marker.search(code) for marker in HUB_HOST_LIST_COPY_MARKERS):
                found.add(rel)
        self.assertEqual(sorted(HUB_HOST_LIST_COPIES), sorted(found))

    # adversary A2 on 76728e64: the marker census above missed the lint's own copies (HostNames, $hostMarker), which name the hub by a
    # different spelling. Fix the class: census by the host NAMES themselves. Every code line (not a comment) of a tracked source file that
    # names a hub host, in any case, as a whole token, must sit in a pinned copy (which then must name EVERY hub host) or in a file listed
    # here as a mention that is not a copy of the list. A new mention fails until it is classified.
    def test_every_code_mention_of_a_hub_host_is_a_pinned_copy_or_a_listed_non_copy(self):
        mentions = _hub_host_code_mentions()
        unclassified = sorted(rel for rel in mentions if rel not in HUB_HOST_NAME_COPIES and rel not in HUB_HOST_NAME_NOT_COPIES)
        self.assertEqual([], unclassified, "a file names a hub host in code: pin it in HUB_HOST_NAME_COPIES or explain it in HUB_HOST_NAME_NOT_COPIES")
        stale = sorted(rel for rel in HUB_HOST_NAME_NOT_COPIES if rel not in mentions)
        self.assertEqual([], stale, "a listed non-copy no longer names a hub host in code: drop its entry")
        self.assertTrue(all(reason.strip() for reason in HUB_HOST_NAME_NOT_COPIES.values()), "every non-copy entry needs a reason")

    def test_every_pinned_copy_names_every_hub_host(self):
        hosts = _config()["hubHosts"]
        mentions = _hub_host_code_mentions()
        for rel in sorted(HUB_HOST_NAME_COPIES):
            with self.subTest(copy=rel):
                self.assertEqual(sorted(h.upper() for h in hosts), sorted(mentions.get(rel, set())), f"{rel} does not name every hub host")

    def test_the_lint_host_names_and_host_marker_name_every_hub_host(self):
        text = LINT_PS1.read_text(encoding="utf-8")
        # r19 (carried adversary A5 on 03ebd5d2): each pin reads the LIVE code (comments and string contents blank), so the pinned line
        # kept in a <# #> comment or a here-string beside a changed live copy fails; and every live write of $hostMarker, in any
        # spelling (${hostMarker}, $script:hostMarker, Set-Variable), is the closed set the lint makes.
        mask = _ps_code_mask(text)
        names = _only_live_match(r"^\s*HostNames\s*=\s*@\((.*?)\)\s*$", text, re.MULTILINE, "HostNames in the lint", mask)  # r13 A5
        self.assertEqual([names.start()], [m.start() for m in re.finditer(r"(?im)^[ \t]*\S*HostNames\b.*=", mask)],
                         "HostNames is written by more than the one live list")
        marker_line = _only_live_match(r'^\s*\$hostMarker\s*=\s*"(.*)"\s*$', text, re.MULTILINE, "$hostMarker in the lint", mask)
        writes = []
        for m in _LINT_HOST_MARKER_WRITE.finditer(mask):
            if m.group(1) is None:
                writes.append(("Set-Variable", "", m.group(0)))
                continue
            rhs = text[m.start(3):m.end(3)].strip()
            literal = m.start() == marker_line.start() + len(marker_line.group(0)) - len(marker_line.group(0).lstrip())
            writes.append((m.group(1), m.group(2), "<the pinned literal>" if literal else rhs))
        self.assertEqual(_LINT_HOST_MARKER_WRITES, writes, "the lint writes $hostMarker (or its HostMarker key) other than the pinned ways")
        # r20 (adversary A8 on b2c1413f): a variable named at run time (Set-Variable -Name ('host' + 'Marker')) or a list key built at
        # run time ($lists[('Host' + 'Names')] = ...) has no name in the code mask. The lint writes no variable by command or
        # provider at all, and its word-list table is assigned once and otherwise only read member by member.
        self.assertEqual([], [m.group(0) for m in _LINT_DYNAMIC_VARIABLE_WRITE.finditer(mask)],
                         "the lint writes a variable by command or provider, whose name the pin cannot read")
        # r20b (adversary A2 on 8f276280): the command itself may be named at run time (& ('Set-' + 'Variable') -Name ('host' +
        # 'Marker')), so the lint runs no computed command, and its string pieces, read joined, spell no write target or command
        # across pieces. A name kept whole inside one string is dead text unless a command runs it, and every command that could
        # (a computed call, a variable command, Invoke-Expression) is refused above.
        self.assertEqual([], [m.group(0).strip() for m in _PS_COMPUTED_CALL.finditer(mask)],
                         "the lint runs a command whose name is computed, which the pin cannot read")
        # r21 fix iteration 1 (adversary A2 on 16d7d836): a backtick inside a name (Set-Var`iable, ${hostMar`ker}) hides it from every
        # pattern of this pin, so the lint's live code holds no backtick but a line continuation
        self.assertEqual([], _ps_escaped_code_lines(text), "the lint escapes a character of its code, which hides a name from the pin")
        self.assertEqual([], _ps_names_across_pieces(_ps_literal_text(text), _LINT_LITERAL_WRITE_NAMES),
                         "the lint's string pieces spell a write target or a variable command (a name built at run time)")
        uses = [m.start() for m in re.finditer(r"(?i)\$\{?(?:\w+:)?lists\}?(?!\w)", mask)]
        assigned = [u for u in uses if _LINT_LISTS_ASSIGN.match(mask, u)]
        self.assertEqual(1, len(assigned), "the lint's word-list table is not assigned exactly once")
        self.assertEqual(2, len(re.findall(r"(?i)\bGet-LocalPlaybackLintWordLists\b", mask)),
                         "the word-list table is fetched other than by its one call (a second caller could change the shared table)")
        self.assertEqual([], [mask[u:mask.find("\n", u)].strip() for u in uses if u not in assigned and not _LINT_LISTS_READ.match(mask, u)],
                         "the lint's word-list table is used other than by a plain member read")
        # r11 (adversary pass 23 advisory A2): every member is a single-quoted literal; any other member (double-quoted, a variable)
        # would be invisible to the extraction below, so it fails here.
        self.assertRegex(names.group(1), r"\A\s*'[^']+'(?:\s*,\s*'[^']+')*\s*\Z", "HostNames holds a member that is not a single-quoted literal")
        listed = re.findall(r"'([^']+)'", names.group(1))
        marker = marker_line  # r13 A5, r19 A5: the one live literal
        # r13 (adversary pass 24 A11): the WHOLE value is pinned, so an alternative added anywhere else in it ('|on other') fails here;
        # only the named-host group varies, and it is the closed set checked below.
        shape = (re.escape(r"(?i)${b}on\s+(this|the)\s+(hub|host|vm|machine|box)${e}|${b}on\s+(?:") + r"([^)]*)"
                 + re.escape(r")${e}"))
        named = re.fullmatch(shape, marker.group(1))
        self.assertIsNotNone(named, "$hostMarker is not exactly the generic phrase plus one named-host alternation 'on\\s+(?:a|b)'")
        named_list = named.group(1).split("|")
        for host in _config()["hubHosts"]:
            with self.subTest(host=host):
                self.assertIn(host.lower(), listed, "HostNames")
                self.assertIn(host.lower(), named_list, "$hostMarker")
        # r2 (adversary pass 2 A3): and NOTHING more -- an extra machine name (a retired hub, 'pc-mini1') would refuse a venue's
        # prompts as local. r11 (Grok G10, adversary pass 22 advisory A8): a filter to hyphenated names let a plain extra name
        # ('pcmini4') through both copies, so both are closed sets: HostNames is the json hosts plus exactly LINT_HOST_ALIASES, and the
        # marker alternation is exactly the json hosts.
        hosts = sorted(h.lower() for h in _config()["hubHosts"])
        self.assertEqual(sorted([*hosts, *LINT_HOST_ALIASES]), sorted(listed), "HostNames != hub-hosts.json hubHosts + LINT_HOST_ALIASES")
        self.assertEqual(hosts, sorted(named_list), "$hostMarker names != hub-hosts.json hubHosts")

    def test_red_an_extra_machine_name_in_the_lint_is_not_the_json_host_set(self):
        hosts = sorted(h.lower() for h in _config()["hubHosts"])
        extra = sorted(_machine_shaped_names(["localhost", *hosts, "pc-mini1", "hub vm", "127.0.0.1", "::1", "loopback"]))
        self.assertNotEqual(hosts, extra)
        self.assertEqual(["virtual-ten"], _machine_shaped_names(["localhost", "virtual-ten", "hub vm", "127.0.0.1", "::1", "loopback"]))
        # pass 4 advisory A2: an upper-case extra name is still an extra name.
        self.assertNotEqual(hosts, sorted(_machine_shaped_names([*hosts, "PC-MINI1"])))

    def test_red_a_preprocessor_copy_in_a_c_family_file_is_code_not_a_comment(self):
        # pass 4 advisory A3: `#define ALT_HUB_HOSTS { "VIRTUAL-TEN" }` in a header was skipped as a `#` comment.
        define = '#define ALT_HUB_HOSTS { "VIRTUAL-TEN" }'
        for suffix in (".h", ".hpp", ".cpp", ".c", ".H"):
            with self.subTest(suffix=suffix):
                self.assertFalse(_hub_host_census_comment_line(define, suffix))
                self.assertTrue(_hub_host_census_comment_line('// "VIRTUAL-TEN"', suffix))
                # pass 5 advisory A2: a closed block comment with live code after it is code; one with nothing after it is a comment.
                self.assertFalse(_hub_host_census_comment_line('/* old gate */ inline const char *const k[] = { "VIRTUAL-TEN" };', suffix))
                self.assertTrue(_hub_host_census_comment_line('/* VIRTUAL-TEN note */', suffix))
                self.assertTrue(_hub_host_census_comment_line('/* VIRTUAL-TEN note, continued', suffix))
        for suffix in (".ps1", ".psm1", ".py", ".yml", ".yaml"):
            with self.subTest(suffix=suffix):
                self.assertTrue(_hub_host_census_comment_line("  # VIRTUAL-TEN note", suffix))
                self.assertFalse(_hub_host_census_comment_line("$x = 'VIRTUAL-TEN'", suffix))

    def _census_tree(self, files: dict[str, str]) -> Path:
        root = Path(tempfile.mkdtemp(prefix="hub-census-"))
        self.addCleanup(shutil.rmtree, root, True)
        for rel, body in files.items():
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text(body, encoding="utf-8")
        return root

    def test_red_r4_a_pointer_assignment_line_is_code_not_a_comment(self):
        # r4 (sol r3b HOST-CENSUS-POINTER-LINE): `* out = "VIRTUAL-TEN";` was skipped as a ` * ` comment continuation, so a copy of the
        # list written as a pointer assignment escaped the census. A ` * ` line is a comment only inside a `/* ... */` block.
        for suffix in (".h", ".hpp", ".cpp", ".c"):
            with self.subTest(suffix=suffix):
                self.assertFalse(_hub_host_census_comment_line('* out = "VIRTUAL-TEN";', suffix))
                self.assertFalse(_hub_host_census_comment_line('  * out = "PC-MINI3"; // set the host', suffix))
                self.assertTrue(_hub_host_census_comment_line(' * VIRTUAL-TEN, in a block comment', suffix, True))
                self.assertFalse(_hub_host_census_comment_line(' * end */ *out = "VIRTUAL-TEN";', suffix, True))
                self.assertTrue(_hub_host_census_comment_line(' * end */', suffix, True))
                self.assertFalse(_hub_host_census_comment_line('const char *k = "/* not a comment */ VIRTUAL-TEN";', suffix))
        root = self._census_tree({
            "tools/a.h": '/* hosts:\n * VIRTUAL-TEN is the old hub\n */\nvoid f(const char **out) {\n* out = "PC-MINI3";\n}\n',
            "tools/b.cpp": '/* one */ /* two\n * VIRTUAL-TEN\n */ static const char *h = "VIRTUAL-TEN";\n',
            "tools/c.c": 'const char *s = "/*"; // opener inside a string\n* out = "VIRTUAL-TEN";\n',
            # adversary pass 10 advisory A1 on 0fe8f114: a raw string holding `/*` is text, not an open comment
            "tools/d.cpp": 'const char *note = R"(\n/*\n)";\nstatic const char *const otherHosts[] = { "VIRTUAL-TEN" };\n',
            "tools/e.hpp": 'auto s = u8R"x(a )" b /*\nPC-MINI3 )x"; static const char *h = "VIRTUAL-TEN";\n/* R"( */\n'})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual({"tools/a.h": {"PC-MINI3"}, "tools/b.cpp": {"VIRTUAL-TEN"}, "tools/c.c": {"VIRTUAL-TEN"},
                              "tools/d.cpp": {"VIRTUAL-TEN"}, "tools/e.hpp": {"PC-MINI3", "VIRTUAL-TEN"}},
                             _hub_host_code_mentions())

    def test_red_r8_a_continued_string_literal_keeps_its_quote_on_the_next_line(self):
        # Adversary pass 18 advisory A2 on a6340c10: a backslash-newline inside a C string literal continues the literal, but the census
        # reset its quote state at every physical newline, so the continued line's `/*` opened a block comment and hid the live list
        # after it. Generated rows: every quote kind x every comment / raw-string opener on the continued line x every hub host.
        hosts = _config()["hubHosts"]
        files, want = {}, {}
        k = 0
        for q in ('"', "'"):
            for opener in ("/*", "//", 'R"(', "/* x", "a /* b"):
                for h in hosts:
                    rel = f"tools/cont{k}.h"
                    k += 1
                    files[rel] = (f"const char *note = {q}\\\n{opener}{q};\n"
                                  f"static const char *const otherHosts[] = {{ \"{h}\" }};\n")
                    want[rel] = {h.upper()}
        # control: a backslash that ends a // comment is no string, and an escaped quote before the newline is no continuation
        files["tools/ctl1.h"] = '/* hosts */ const char *a = "x\\"";\nstatic const char *const k[] = { "VIRTUAL-TEN" };\n'
        want["tools/ctl1.h"] = {"VIRTUAL-TEN"}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual([], sorted(rel for rel in want if got.get(rel) != want[rel]), "a continued literal hid a live host list")

    def test_red_r4_an_unreadable_candidate_fails_the_census(self):
        # r4 (sol r3b HOST-CENSUS-UNREADABLE-SOURCE): both census loops caught OSError and skipped the file, so an unreadable candidate
        # holding a copy of the list passed as "no copy". It must fail the census instead.
        root = self._census_tree({"tools/locked.h": 'static const char *const kHubHosts[] = { "VIRTUAL-TEN", "PC-MINI3" };\n'})
        real = Path.read_bytes  # r11: the census reads bytes (A7, BOM-aware decoding)

        def locked(path, *args, **kwargs):
            if path.name == "locked.h":
                raise PermissionError(13, "Permission denied", str(path))
            return real(path, *args, **kwargs)

        with mock.patch.object(sys.modules[__name__], "ROOT", root), mock.patch.object(Path, "read_bytes", locked):
            with self.assertRaisesRegex(AssertionError, "locked.h"):
                _hub_host_code_mentions()
            result = unittest.TestResult()
            with mock.patch.object(sys.modules[__name__], "HUB_HOST_LIST_COPIES", {}):
                HubHostListCopyCensusTests("test_no_unpinned_copy_of_the_list_exists").run(result)
            self.assertEqual(1, len(result.failures) + len(result.errors), "the list-copy census passed with an unread candidate")
            self.assertIn("locked.h", "".join(tb for _, tb in result.failures + result.errors))

    @staticmethod
    def _run_census_test(name: str, root: Path | None = None, lint_text: str | None = None) -> unittest.TestResult:
        """Run one census test of this class on a temporary tree (ROOT) or a mutated lint text (LINT_PS1); return its result."""
        result = unittest.TestResult()
        with contextlib.ExitStack() as stack:
            if root is not None:
                stack.enter_context(mock.patch.object(sys.modules[__name__], "ROOT", root))
                stack.enter_context(mock.patch.object(sys.modules[__name__], "HUB_HOST_LIST_COPIES", set()))
            if lint_text is not None:
                fake = mock.Mock(**{"read_text.return_value": lint_text})
                stack.enter_context(mock.patch.object(sys.modules[__name__], "LINT_PS1", fake))
            HubHostListCopyCensusTests(name).run(result)
        return result

    def test_red_r11_an_extra_plain_or_near_miss_name_in_the_lint_fails_the_host_pin(self):
        # r11 (Grok G10 on #982; adversary pass 22 advisory A8 on d331cd1d): the pin compared only the HYPHENATED names of both lint
        # copies, so 'pcmini4' added to HostNames and to the $hostMarker alternation passed it while the lint then treated pcmini4 as a
        # hub. Every mutated lint text below must FAIL test_the_lint_host_names_and_host_marker_name_every_hub_host; the real one passes.
        real = LINT_PS1.read_text(encoding="utf-8")
        names_line = re.search(r"^\s*HostNames\s*=\s*@\(.*?\)\s*$", real, re.MULTILINE).group(0)
        alternation = re.search(r"on\\s\+\(\?:[^)]*\)", real).group(0)

        def mutate(where: str, extra: str) -> str:
            text = real
            if where in ("both", "names"):
                at = names_line.rindex(")")
                text = text.replace(names_line, names_line[:at] + f", '{extra}'" + names_line[at:], 1)
            if where in ("both", "marker"):
                text = text.replace(alternation, alternation[:-1] + "|" + extra + ")", 1)
            self.assertNotEqual(real, text, f"the mutation {where}/{extra} changed nothing")
            return text

        pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        control = self._run_census_test(pin, lint_text=real)
        self.assertEqual([], control.failures + control.errors, "the real lint must pass the pin")
        # the reported plain name, then near-miss names of the real hosts (a hyphen dropped, doubled or swapped, a suffix, a prefix),
        # and plain words that are not machine names at all: each one widens what the lint calls a hub.
        extras = ["pcmini4", "pcmini3", "virtualten", "pc-mini33", "pc-mini03", "virtual-tens", "xvirtual-ten", "pc_mini3", "pc-mini",
                  "mini3", "localhost2", "loopback-1", "workstation", "hub"]
        passed = []
        for extra in extras:
            for where in ("both", "names", "marker"):
                result = self._run_census_test(pin, lint_text=mutate(where, extra))
                if not (result.failures or result.errors):
                    passed.append(f"{where}:{extra}")
        self.assertEqual([], passed, "a lint copy that names an extra machine passed the host pin")
        # a real host REPLACED by its near miss fails too (the host is then missing as well as an extra name present)
        for host in _config()["hubHosts"]:
            with self.subTest(replaced=host):
                h = host.lower()
                swapped = real.replace(names_line, names_line.replace(f"'{h}'", f"'{h}x'"), 1)
                swapped = swapped.replace(alternation, re.sub(r"(?<=[:|])" + re.escape(h) + r"(?=[|)])", h + "x", alternation), 1)
                self.assertNotIn(names_line, swapped, f"{host}: HostNames was not swapped")
                self.assertNotIn(alternation, swapped, f"{host}: the $hostMarker alternation was not swapped")
                result = self._run_census_test(pin, lint_text=swapped)
                self.assertTrue(result.failures or result.errors, f"{host} replaced by a near miss passed the host pin")

    def test_red_r11_a_spliced_escape_keeps_the_literal_open_across_the_newline(self):
        # r11 (adversary pass 22 advisory A6 on d331cd1d): `"\\` + LF. Translation phase 2 splices the LAST backslash with the newline
        # first, so the backslash before it escapes the next line's first character and the literal stays open onto that line. The
        # census paired the two backslashes, dropped the quote at the line end, read the next line's `/*` as a comment opener and hid
        # the live list after it.
        files = {"tools/example.cpp": 'const char *note = "\\\\\nn/*";\nconst char *const oldLocalHosts[] = {"VIRTUAL-TEN"};\n'}
        want = {"tools/example.cpp": {"VIRTUAL-TEN"}}
        # FIX-ROUND-CLASS-SWEEP item 4: generated literals against an exact oracle (phase-2 splice of the whole text, then one
        # left-to-right regex tokenizer that removes comments and keeps string / character literals).
        oracle = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/', re.DOTALL)
        hosts = _config()["hubHosts"]
        token = re.compile(r"(?<![\w\-])(" + "|".join(re.escape(h) for h in hosts) + r")(?![\w\-])", re.IGNORECASE)
        rng = random.Random(20261205)
        alphabet = ["a", "/", "*", "\\", "\\\\", "/*", "*/", "//", " "]
        generated = 0
        while generated < 240:
            q = rng.choice(['"', "'"])
            s1 = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 5)))
            s2 = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 5)))
            body = s1 + s2
            if (len(body) - len(body.rstrip("\\"))) % 2:
                continue  # an unpaired trailing backslash escapes the closing quote: not a well-formed literal
            host = rng.choice(hosts)
            text = f"const char *note = {q}{s1}\\\n{s2}{q};\nconst char *const k[] = {{\"{host}\"}};\n"
            spliced = re.sub(r"\\\n", "", text)
            code = oracle.sub(lambda m: " " if m.group(0)[:2] in ("//", "/*") else m.group(0), spliced)
            rel = f"tools/gen{generated}.cpp"
            files[rel] = text
            want[rel] = {m.group(1).upper() for m in token.finditer(code)}
            generated += 1
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        wrong = [(rel, files[rel], sorted(got.get(rel, set())), sorted(want[rel])) for rel in want if got.get(rel, set()) != want[rel]]
        self.assertEqual([], wrong[:10], f"{len(wrong)} of {len(want)} disagree with the phase-2 oracle (file, text, census, oracle)")

    def test_red_r11b_a_non_single_quoted_member_fails_the_host_pin(self):
        # r11 (adversary pass 23 advisory A2 on 81bead0c): the pin read HostNames members with '([^']+)', so a double-quoted extra
        # member ("pcmini4") was ignored and the closed-set equality still passed. Every member must be single-quoted.
        real = LINT_PS1.read_text(encoding="utf-8")
        names_line = re.search(r"^\s*HostNames\s*=\s*@\(.*?\)\s*$", real, re.MULTILINE).group(0)
        at = names_line.rindex(")")
        pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        for extra in ('"pcmini4"', '"pc-mini1"', "$extraHost", "('pcmini4')"):
            with self.subTest(extra=extra):
                text = real.replace(names_line, names_line[:at] + ", " + extra + names_line[at:], 1)
                self.assertNotEqual(real, text)
                result = self._run_census_test(pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"HostNames gained {extra} and the host pin passed")

    def test_red_r11b_a_non_literal_member_fails_the_header_and_launcher_pins(self):
        # r11 (adversary pass 23 advisory A2 siblings): the header and launcher pins extracted quoted members the same way, so an extra
        # member that is not a literal of that quote kind was ignored there too.
        header = GUARD_HEADER.read_text(encoding="utf-8")
        cases = []
        for extra in ("kExtraHost", "'P'"):
            cases.append(("header", header.replace('"PC-MINI3" };', f'"PC-MINI3", {extra} }};', 1)))
        tmp = Path(tempfile.mkdtemp(prefix="hub-launchers-"))
        self.addCleanup(shutil.rmtree, tmp, True)
        first = GUARDED_LAUNCHERS[0]
        for name in GUARDED_LAUNCHERS:
            (tmp / name).write_text((PROFILING / name).read_text(encoding="utf-8"), encoding="utf-8")
        # r16: the launcher hosts are literals inside the guard condition, so the extra member is one more compare joined by -or.
        last = "[string]::Equals('PC-MINI3', (([string]$env:COMPUTERNAME) -replace '\\A\\s+|\\s+\\z', ''), [StringComparison]::OrdinalIgnoreCase)"
        for extra in ('"PC-MINI1"', "$extraHost"):
            text = (PROFILING / first).read_text(encoding="utf-8").replace(last, last + " -or " + last.replace("'PC-MINI3'", extra), 1)
            cases.append(("launcher", text))
        for k, (kind, text) in enumerate(cases):
            with self.subTest(kind=kind, row=k):
                self.assertNotEqual(header if kind == "header" else (PROFILING / first).read_text(encoding="utf-8"), text, "no mutation")
                result = unittest.TestResult()
                if kind == "header":
                    fake = mock.Mock(**{"read_text.return_value": text})
                    with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", fake):
                        CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file").run(result)
                else:
                    (tmp / first).write_text(text, encoding="utf-8")
                    with mock.patch.object(sys.modules[__name__], "PROFILING", tmp):
                        CopiesArePinnedToTheFileTests("test_every_launcher_guard_equals_the_file").run(result)
                self.assertTrue(result.failures or result.errors, f"a {kind} copy with a non-literal extra member passed its pin")

    def test_red_r11b_a_splice_inside_a_name_or_identifier_is_still_read(self):
        # r11 (adversary pass 23 advisory A3 on 81bead0c): translation phase 2 deletes a backslash-newline, so it can split an
        # identifier (kHubHo\ + sts[]) or a host name ("VIRTUAL-\ + TEN"). The marker census replaced it with a space and the name
        # census read physical lines; neither found the copy.
        body = 'static const char *const kHubHo\\\nsts[] = {"VIRTUAL-\\\nTEN"};\n'
        root = self._census_tree({"tools/splice.h": body})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual({"tools/splice.h": {"VIRTUAL-TEN"}}, _hub_host_code_mentions())
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
        self.assertEqual(1, len(result.failures) + len(result.errors), "the list-copy census missed tools/splice.h")
        self.assertIn("tools/splice.h", "".join(tb for _, tb in result.failures + result.errors))

    def test_red_r12_every_tracked_source_suffix_is_read(self):
        # r12/r13 (adversary pass 24 on 2edc092d, A8): both censuses read a fixed suffix set without .cc, a suffix tracked source uses
        # (src/librtprocess), so a list copy in a .cc file passed. The class: any tracked source suffix (or suffix-less build script)
        # the set leaves out.
        decl = 'const char *const kHubHosts[] = {"VIRTUAL-TEN"};\n'
        files = {"src/librtprocess/src/extra.cc": decl, "tools/k.cu": decl, "tools/k.cuh": decl, "tools/k.inc": decl, "tools/k.m": decl,
                 "tools/k.cxx": decl, "tools/k.hh": decl, "tools/x.sh": "HOSTS=VIRTUAL-TEN\n", "tools/x.cmake": "set(H VIRTUAL-TEN)\n",
                 "tools/x.psd1": "@{ Hosts = @('VIRTUAL-TEN') }\n", "tools/x.mjs": "const hosts = ['VIRTUAL-TEN'];\n",
                 "tools/CMakeLists.txt": "set(H PC-MINI3)\n", "tools/hooks/pre-commit": "HOSTS=PC-MINI3\n", "tools/q.pro": "H = PC-MINI3\n"}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual(sorted(files), sorted(_hub_host_code_mentions()))
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
        failed = "".join(tb for _, tb in result.failures + result.errors)
        for rel in [r for r, body in files.items() if "kHubHosts[]" in body]:
            with self.subTest(marker=rel):
                self.assertIn(rel, failed, f"the list-copy census missed {rel}")
        # the closed set: every text suffix tracked under the census roots is read, or excluded with a reason
        self.assertTrue(all(reason.strip() for reason in _HUB_HOST_UNSCANNED_SUFFIXES.values()))
        self.assertEqual(set(), set(_HUB_HOST_UNSCANNED_SUFFIXES) & _HUB_HOST_SOURCE_SUFFIXES, "a suffix is both read and excluded")

    def test_every_tracked_text_suffix_under_the_census_roots_is_read_or_excluded_with_a_reason(self):
        # r13 (A8 class fix): a new text suffix fails here until the census reads it or names why not. A file git itself stores as
        # binary (`git ls-files --eol` index attribute i/-text: images, archives, fonts, clips) holds no source text and needs no entry.
        done = subprocess.run(["git", "-C", str(ROOT), "ls-files", "--eol", "-z", "--", "platform", "src", "tools", "tests", ".github"],
                              capture_output=True, timeout=120, env=_git_env())
        self.assertEqual(0, done.returncode, done.stderr.decode("utf-8", "replace")[:300])
        records = [r for r in done.stdout.decode("utf-8").split("\0") if r]
        self.assertTrue(records, "git ls-files listed nothing")
        text_paths, all_paths = [], []
        for record in records:
            info, sep, rel = record.partition("\t")
            self.assertTrue(sep and info.split(), f"unparsable git ls-files --eol record: {record!r}")
            all_paths.append(rel)
            if info.split()[0] != "i/-text":
                text_paths.append(rel)
        self.assertTrue(text_paths, "git ls-files --eol listed no text file")
        unknown = sorted({p for p in text_paths if _hub_host_census_kind(Path(p)) is None
                          and Path(p).suffix.lower() not in _HUB_HOST_UNSCANNED_SUFFIXES})
        self.assertEqual([], unknown, "a tracked text file is neither read by the hub-host census nor excluded with a reason")
        # r13 (adversary pass 25 A10): and every tracked file the census reads by kind is one the walk actually listed. r20 (adversary
        # A10 on b2c1413f): git stores a BOM-marked UTF-16 source as i/-text, and the census decodes it (_hub_host_census_read), so the
        # presence check runs over EVERY tracked path of a census kind, binary-flagged or not.
        walked = {rel for _, rel in _hub_host_census_files()}
        unwalked = sorted(p for p in all_paths if _hub_host_census_kind(Path(p)) is not None and p not in walked
                          and p != "tools/repo_hygiene/test_hub_vm_no_local_playback.py")
        self.assertEqual([], unwalked, "a tracked census candidate was not listed by the census walk (missing or unlisted)")

    def test_red_r12_an_unlistable_subtree_fails_the_census(self):
        # r12/r13 (adversary pass 24 on 2edc092d, A9): Path.rglob swallows an os.scandir error, so a subtree the census could not list
        # was skipped with no failure and a stale list under it went unseen. Listing failure is an incomplete census.
        root = self._census_tree({"tools/hidden/stale.ps1": "$hubHostsNoLocalPlayback = @('VIRTUAL-TEN')\n", "tools/ok.ps1": "$n = 1\n"})
        real_scandir = os.scandir

        def deny(path="."):
            if Path(os.fspath(path)).name == "hidden":
                raise PermissionError(13, "Access is denied", os.fspath(path))
            return real_scandir(path)

        with mock.patch.object(os, "scandir", deny):
            with mock.patch.object(sys.modules[__name__], "ROOT", root):
                with self.assertRaises(AssertionError, msg="the mention census skipped an unlistable subtree"):
                    _hub_host_code_mentions()
            result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
        self.assertEqual(1, len(result.failures) + len(result.errors), "the list-copy census skipped an unlistable subtree")
        self.assertIn("hidden", "".join(tb for _, tb in result.failures + result.errors))

    def test_red_r12_a_comment_after_code_is_not_a_mention(self):
        # r12/r13 (adversary pass 24 on 2edc092d, A10): a line with code AND a trailing comment was searched whole, so its comment
        # counted as a code mention; a full-line C comment holding the marker counted as a list copy. Only code text (string contents
        # included) is read.
        none = {"tools/a.cpp": "int n = 1; // VIRTUAL-TEN\n", "tools/b.cpp": '// kHubHosts[] = { "VIRTUAL-TEN" };\n',
                "tools/c.ps1": "$n = 1 # VIRTUAL-TEN\n", "tools/d.ps1": "$h = 'x' # 'VIRTUAL-TEN'\n",
                "tools/e.c": "int m = 2; /* PC-MINI3 */ int k = 3;\n", "tools/f.py": "n = 1  # PC-MINI3\n",
                "tools/g.ps1": "# $hubHostsNoLocalPlayback = @('VIRTUAL-TEN')\n",
                "tools/n.cpp": "/* kHubHosts[] = {\n\"VIRTUAL-TEN\" }; */ int q = 0;\n"}
        some = {"tools/h.cpp": 'const char *h = "VIRTUAL-TEN"; // note\n', "tools/i.ps1": "$h = 'VIRTUAL-TEN' # note\n",
                "tools/j.ps1": '$h = "a #VIRTUAL-TEN"\n', "tools/k.py": "h = 'it''s # PC-MINI3'\n",
                "tools/l.c": 'int m = 2; /* x */ const char *h = "PC-MINI3";\n', "tools/m.ps1": "$h = \"x`\" # VIRTUAL-TEN\"\n",
                # a comment line that ends in a backtick does not continue: the next line is live code
                "tools/o.ps1": "# note `\n$h = 'PC-MINI3'\n"}
        root = self._census_tree({**none, **some})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual(sorted(some), sorted(_hub_host_code_mentions()))
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
        self.assertEqual([], result.failures + result.errors, "a commented-out list marker was read as a copy")

    def test_red_r12_a_splice_with_trailing_blanks_is_still_read(self):
        # r12/r13 (adversary pass 24 on 2edc092d, A7 second fixture): GCC splices a backslash followed by blanks and a newline; the
        # census regex left that split, so "VIRTUAL-\ <LF>TEN" was not read.
        root = self._census_tree({"tools/extra.cpp": 'const char *const oldLocalHosts[] = {"VIRTUAL-\\ \nTEN"};\n'})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual({"tools/extra.cpp": {"VIRTUAL-TEN"}}, _hub_host_code_mentions())

    def test_red_r13_a_splice_inside_a_raw_string_is_reverted(self):
        # r13 (adversary pass 24 on 2edc092d, A7 first fixture): C++ reverts every phase-2 splice made inside a raw string literal, so
        # `)\` + LF + `x"` is NOT the raw-string closer `)x"`. The census spliced it anyway, closed the raw string early, read the
        # following `/*` as a block-comment opener and hid the live list after the real closer.
        body = 'const char *note = R"x(\n)\\\nx" /*\n)x";\nconst char *const oldLocalHosts[] = {"VIRTUAL-TEN"};\n'
        root = self._census_tree({"tools/extra.cpp": body, "tools/kept.cpp": body.replace("oldLocalHosts[]", "kHubHosts[]")})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            self.assertEqual({"tools/extra.cpp": {"VIRTUAL-TEN"}, "tools/kept.cpp": {"VIRTUAL-TEN"}}, _hub_host_code_mentions())
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
        self.assertIn("tools/kept.cpp", "".join(tb for _, tb in result.failures + result.errors), "a raw-string splice hid a list copy")

    def test_red_r12_an_extra_host_marker_alternative_fails_the_host_pin(self):
        # r12/r13 (adversary pass 24 on 2edc092d, A11): the pin read only the first named-host group of $hostMarker, so an alternative
        # appended elsewhere in the value ('|on other') passed while the lint then called 'other' a hub. The whole value is pinned.
        real = LINT_PS1.read_text(encoding="utf-8")
        line = re.search(r'^\s*\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        self.assertEqual([], (lambda r: r.failures + r.errors)(self._run_census_test(pin, lint_text=real)), "the real lint must pass")
        value = line.group(1)
        for mutated in (value + "|on other", value + "|${b}on\\s+pc-mini1${e}", "${b}on\\s+other${e}|" + value,
                        value.replace("(hub|host|vm|machine|box)", "(hub|host|vm|machine|box|other)", 1)):
            with self.subTest(mutated=mutated[-40:]):
                self.assertNotEqual(value, mutated)
                text = real.replace(line.group(0), line.group(0).replace(value, mutated, 1), 1)
                result = self._run_census_test(pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"$hostMarker gained an alternative and the host pin passed: {mutated}")

    def test_red_r13b_census_lexing_rows_from_adversary_pass_25(self):
        # r13 fix iteration 1 (adversary pass 25 on bfe4b98a): A6 a C++14 digit separator is no character literal; A7 a C trigraph
        # ??/ is a backslash (phase 1) and so a splice; A8 PowerShell here-string and Python triple-quoted content is string text, a
        # PowerShell <# #> block is a comment; A9 a shell or Python backslash-newline joins the line; A11 the marker grammar admits
        # blanks ("kHubHosts [ ]={", "$hubHostsNoLocalPlayback=@(").
        some = {
            "tools/a6.cpp": 'auto f() { return 1\'000 ? R"(\n/*\n)" : ""; }\nstatic const char *const oldHosts[] = { "VIRTUAL-TEN" };\n',
            "tools/a7.c": 'static const char *const oldHosts[] = { "VIRTUAL-??/\nTEN" };\n',
            "tools/a8.ps1": "$raw = @'\n# VIRTUAL-TEN\n'@\n$hosts = @($raw.Substring(2))\n",
            "tools/a8b.ps1": '$raw = @"\n  # PC-MINI3\n"@\n',
            "tools/a8.py": 'RAW = """\n# VIRTUAL-TEN\n"""\n',
            "tools/a9.sh": "HOSTS=VIRTUAL-\\\nTEN\n",
            "tools/a9.py": "h = 'PC-\\\nMINI3'\n",
        }
        none = {"tools/a8c.ps1": "<#\n$h = 'VIRTUAL-TEN'\n#>\n$n = 1\n", "tools/a8d.ps1": "$n = 1 <# PC-MINI3 #> + 2\n",
                "tools/a8e.py": "x = 1# VIRTUAL-TEN\n", "tools/a8f.py": "s = '''x'''  # PC-MINI3\n"}
        root = self._census_tree({**some, **none})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(sorted(some), sorted(got), "census lexing: a live mention was hidden or a comment was read")
        copies = {"tools/m1.cpp": 'namespace shadow { static const char *const kHubHosts [ ]={"VIRTUAL-TEN"}; }\n',
                  "tools/m2.ps1": "$hubHostsNoLocalPlayback=@('VIRTUAL-TEN')\n",
                  "tools/m3.c": 'static const char *const kHu??/\nbHosts[] = { "VIRTUAL-??/\nTEN" };\n',
                  "tools/m4.ps1": "$HubHostsNoLocalPlayback = 'VIRTUAL-TEN', 'PC-MINI3'\n"}
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=self._census_tree({**copies, **none}))
        failed = "".join(tb for _, tb in result.failures + result.errors)
        for rel in copies:
            with self.subTest(copy=rel):
                self.assertIn(rel, failed, f"the list-copy census missed {rel}")
        quiet = self._run_census_test("test_no_unpinned_copy_of_the_list_exists",
                                      root=self._census_tree({"tools/q.ps1": "<#\n$hubHostsNoLocalPlayback = @('VIRTUAL-TEN')\n#>\n"}))
        self.assertEqual([], quiet.failures + quiet.errors, "a list copy inside a <# #> block comment is no copy")

    def test_red_r13b_a_tracked_candidate_the_walk_does_not_list_fails_the_class_pin(self):
        # r13 fix iteration 1 (adversary pass 25 A10): the class pin checked suffixes only, so a tracked source file the walk omitted
        # (missing, unlisted) still passed. Every tracked file the census reads by kind must be in the walk.
        real = _hub_host_census_files

        def drop_one():
            return [pr for pr in real() if pr[1] != "tools/profiling/run-local-gpu-capability.ps1"]

        result = unittest.TestResult()
        with mock.patch.object(sys.modules[__name__], "_hub_host_census_files", drop_one):
            HubHostListCopyCensusTests("test_every_tracked_text_suffix_under_the_census_roots_is_read_or_excluded_with_a_reason").run(result)
        self.assertEqual(1, len(result.failures) + len(result.errors), "the class pin passed with a tracked candidate the walk omitted")
        self.assertIn("run-local-gpu-capability.ps1", "".join(tb for _, tb in result.failures + result.errors))

    def test_red_r13b_a_commented_copy_before_the_live_one_fails_every_pin(self):
        # r13 fix iteration 1 (adversary pass 25 A5): each pin read the FIRST match, so the original assignment kept inside a comment
        # ahead of a changed live one passed. Every pinned value must occur exactly once.
        real = LINT_PS1.read_text(encoding="utf-8")
        line = re.search(r'^\s*\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        live = line.group(0).replace(line.group(1), line.group(1) + "|on other", 1)
        text = real.replace(line.group(0), "<#\n" + line.group(0) + "\n#>\n" + live, 1)
        result = self._run_census_test("test_the_lint_host_names_and_host_marker_name_every_hub_host", lint_text=text)
        self.assertTrue(result.failures or result.errors, "a commented $hostMarker ahead of a changed live one passed the pin")
        names = re.search(r"^\s*HostNames\s*=\s*@\(.*?\)\s*$", real, re.MULTILINE).group(0)
        text = real.replace(names, "<#\n" + names + "\n#>\n" + names.replace("'localhost'", "'localhost', 'other'", 1), 1)
        self.assertNotEqual(real, text)
        result = self._run_census_test("test_the_lint_host_names_and_host_marker_name_every_hub_host", lint_text=text)
        self.assertTrue(result.failures or result.errors, "a commented HostNames ahead of a changed live one passed the pin")
        self.assertEqual("x", _only_match(r"a(x)", "a x ax", 0, "probe").group(1))
        for twice in ("ax ax", ""):
            with self.subTest(text=twice), self.assertRaises(AssertionError):
                _only_match(r"a(x)", twice, 0, "probe")

    def test_red_r11_a_spliced_list_copy_is_still_a_copy(self):
        # r11 (A6 sibling, the marker census): a copy whose `= {` / `= @(` sits on a continuation line (C backslash-newline, PowerShell
        # backtick-newline) is still a copy of the list; the marker census read physical lines and missed it.
        for rel, body in (("tools/spliced.h", 'static const char *const kHubHosts[] \\\n= { "VIRTUAL-TEN", "PC-MINI3" };\n'),
                          ("tools/spliced.ps1", "$hubHostsNoLocalPlayback `\n= @('VIRTUAL-TEN', 'PC-MINI3')\n")):
            with self.subTest(rel=rel):
                result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=self._census_tree({rel: body}))
                self.assertEqual(1, len(result.failures) + len(result.errors), f"the list-copy census missed {rel}")
                self.assertIn(rel, "".join(tb for _, tb in result.failures + result.errors))

    def test_red_r11_a_utf16_candidate_is_read_or_fails_the_census(self):
        # r11 (adversary pass 22 advisory A7 on d331cd1d): the census read every candidate as UTF-8 with replacement, so a UTF-16LE copy
        # of the list decoded to NUL-separated text and both census passes missed it. A BOM-marked file is decoded by its BOM; a file
        # that is not text in UTF-8 (NUL-separated UTF-16 without a BOM, cp1252 bytes) FAILS the census as unreadable.
        line = "$hubHostsNoLocalPlayback = @('VIRTUAL-TEN', 'PC-MINI3')\n"
        for label, data in (("utf-16le-bom", b"\xff\xfe" + line.encode("utf-16-le")),
                            ("utf-16be-bom", b"\xfe\xff" + line.encode("utf-16-be")),
                            ("utf-8-bom", b"\xef\xbb\xbf" + line.encode("utf-8")),
                            ("utf-16le-no-bom", line.encode("utf-16-le")),
                            ("cp1252", line.replace("@(", "@( <\xe9> ").encode("cp1252"))):
            with self.subTest(encoding=label):
                root = self._census_tree({})
                (root / "tools").mkdir(parents=True, exist_ok=True)
                (root / "tools" / "example.ps1").write_bytes(data)
                result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists", root=root)
                self.assertEqual(1, len(result.failures) + len(result.errors), f"{label}: the list-copy census missed the copy")
                self.assertIn("tools/example.ps1", "".join(tb for _, tb in result.failures + result.errors))
                with mock.patch.object(sys.modules[__name__], "ROOT", root):
                    if label in ("utf-16le-bom", "utf-16be-bom", "utf-8-bom"):
                        self.assertEqual({"tools/example.ps1": {"VIRTUAL-TEN", "PC-MINI3"}}, _hub_host_code_mentions(), label)
                    else:
                        with self.assertRaisesRegex(AssertionError, "tools/example.ps1"):
                            _hub_host_code_mentions()

    def _mentions_of(self, rel: str, body: str) -> dict[str, set[str]]:
        with mock.patch.object(sys.modules[__name__], "ROOT", self._census_tree({rel: body})):
            return _hub_host_code_mentions()

    def test_red_r14_string_text_across_lines_is_code_and_a_whole_comment_line_is_not(self):
        # r14 (adversary A1/A2/A3 on 2ec2c096): the hand lexer reset its quote at every line end, so a PowerShell or shell
        # string spanning lines lost its `#` lines as comments (A1); it closed a Python triple string at an ESCAPED quote (A2); and
        # str.splitlines invented a line at U+000B and its kin inside a comment, which Python, PowerShell and a shell all read as one
        # comment line (A3). Rows: the adversary inputs, then every separator x language.
        rows = [
            ("A1 ps single", "tools/normal.ps1", "$raw = '\n# VIRTUAL-TEN\n'\n$oldHosts = @($raw.Trim().Substring(2))\n", {"VIRTUAL-TEN"}),
            ("A1 ps double", "tools/normal.ps1", '$raw = "\n# PC-MINI3\n"\n', {"PC-MINI3"}),
            ("A1 sh single", "tools/normal.sh", "HOSTS='\n# VIRTUAL-TEN\n'\n", {"VIRTUAL-TEN"}),
            ("A1 yaml double", "tools/normal.yml", 'hosts: "\n  # PC-MINI3\n"\n', {"PC-MINI3"}),
            ("A1 py continued", "tools/normal.py", "raw = 'a \\\n# VIRTUAL-TEN'\n", {"VIRTUAL-TEN"}),
            ("A2 py escaped triple", "tools/escaped.py", 'raw = """x\\"""\n# VIRTUAL-TEN\n"""\n', {"VIRTUAL-TEN"}),
            ("A2 py escaped single triple", "tools/escaped.py", "raw = '''x\\'''\n# PC-MINI3\n'''\n", {"PC-MINI3"}),
            ("A8 py implicit concatenation", "tools/example.py", 'hosts = ["VIRTUAL-" "TEN"]\n', {"VIRTUAL-TEN"}),
            ("A8 py escape", "tools/example.py", 'hosts = ["VIRTUAL-\\x54EN", "PC-MINI\\u0033"]\n', {"VIRTUAL-TEN", "PC-MINI3"}),
            ("control py comment", "tools/c.py", "# VIRTUAL-TEN\nx = 1\n", set()),
            ("control ps comment", "tools/c.ps1", "# VIRTUAL-TEN\n$x = 1\n", set()),
            ("control ps block", "tools/c.ps1", "<#\n'VIRTUAL-TEN'\n#>\n$x = 1\n", set()),
            ("control ps here", "tools/c.ps1", "$x = @'\n# VIRTUAL-TEN\n'@\n", {"VIRTUAL-TEN"}),
        ]
        for sep in ("\v", "\f", "\x1c", "\x1d", "\x1e", "\x85", " ", " "):
            rows.append((f"A3 py {sep!r}", "tools/comment.py", f'# nothing{sep}HOSTS = ["VIRTUAL-TEN"]\n', set()))
            rows.append((f"A3 ps {sep!r}", "tools/comment.ps1", f"# nothing{sep}$h = @('VIRTUAL-TEN')\n", set()))
            rows.append((f"A3 sh {sep!r}", "tools/comment.sh", f"# nothing{sep}H=VIRTUAL-TEN\n", set()))
            rows.append((f"A3 py code {sep!r}", "tools/code.py", f'x = "a{sep}"  # c\nHOSTS = ["VIRTUAL-TEN"]\n', {"VIRTUAL-TEN"}))
        for label, rel, body, want in rows:
            if rel.endswith(".ps1") and PWSH is None:
                continue
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))

    def test_red_r14_the_python_census_agrees_with_pythons_own_parser(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A2/A3 are lexing defects): generated Python sources mixing every string-literal form, escaped
        # quotes, `#` text inside strings, trailing comments and comment-only lines; the oracle is ast (the hub hosts named, as whole
        # tokens, inside a str constant). A comment never counts; string text always does.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        token = re.compile(r"(?<![\w\-])(" + "|".join(re.escape(h) for h in hosts) + r")(?![\w\-])", re.IGNORECASE)
        words = ["VIRTUAL-TEN", "pc-mini3", "OTHER-HOST"]
        rng = random.Random(20261205)

        def literal(w: str) -> str:
            form = rng.randrange(6)
            if form < 2:
                q = "'\""[form]
                esc = rng.choice(["", "\\" + q + " ", "\\\\ ", "# ", "x\\" + q + " # "])
                return rng.choice(["", "r", "f"]) + q + esc + w + " " + q
            q3 = ("'''", '"""')[form % 2]
            esc = rng.choice(["", "x\\" + q3[0], "x\\" + q3, "x\\" + q3 + "\n", "# "])
            return rng.choice(["", "r"]) + q3 + esc + "\n# " + w + "\n" + q3

        checked = 0
        for _ in range(240):
            lines = []
            for _ in range(rng.randrange(1, 5)):
                shape = rng.randrange(4)
                if shape == 0:
                    lines.append("# " + rng.choice(words))
                elif shape == 1:
                    lines.append("v = " + literal(rng.choice(words)) + "  # " + rng.choice(words))
                elif shape == 2:
                    lines.append("# c" + rng.choice(["\v", "\f", "\x1c", " "]) + "v = " + literal(rng.choice(words)))
                else:
                    lines.append("v = " + literal(rng.choice(words)))
            src = "\n".join(lines) + "\n"
            try:
                tree = ast.parse(src)
            except SyntaxError:
                continue
            want = {m.group(1).upper() for node in ast.walk(tree) if isinstance(node, ast.Constant) and isinstance(node.value, str)
                    for m in token.finditer(node.value)}
            with self.subTest(src=src):
                self.assertEqual({"tools/gen.py": want} if want else {}, self._mentions_of("tools/gen.py", src))
            checked += 1
        self.assertGreater(checked, 150, "the generated set must hold many valid sources")

    def test_red_r17_a_host_spelled_from_pieces_or_escapes_is_a_mention(self):
        # r17 (adversary A2 on 38fdfaa7, introduced, major): the census read the SOURCE spelling, so a copy the language assembles from
        # adjacent or joined literals, or from escapes, named no host: C "VIRTUAL-" "TEN" (the adversary input), C escapes, PowerShell
        # backtick escapes, shell concatenation, JSON Unicode escapes and Python bytes concatenation. Each row is a mention; the controls
        # (pieces that build no host) stay quiet.
        rows = [
            ("A2 input c adjacent", "tools/new-guard.cpp", 'static const char *const oldHosts[] = { "VIRTUAL-" "TEN" };\n', {"VIRTUAL-TEN"}),
            ("c adjacent across lines", "tools/a.h", 'static const char *const oldHosts[] = {\n    "PC-"\n    "MINI3" };\n', {"PC-MINI3"}),
            ("c prefixed pieces", "tools/b.cpp", 'auto h = u8"VIRTUAL-" u8"TEN"; auto w = L"PC-" L"MINI3";\n', {"VIRTUAL-TEN", "PC-MINI3"}),
            ("c raw pieces", "tools/c.cpp", 'auto h = R"(VIRTUAL-)" R"(TEN)";\n', {"VIRTUAL-TEN"}),
            ("c comment between pieces", "tools/d.c", 'const char *h = "PC-" /* x */ "MINI3";\n', {"PC-MINI3"}),
            ("c hex escape", "tools/e.c", 'const char *h = "VIRTUAL-\\x54" "EN";\n', {"VIRTUAL-TEN"}),
            ("c octal escape", "tools/f.c", 'const char *h = "PC-MINI\\063";\n', {"PC-MINI3"}),
            ("c universal character name", "tools/g.cpp", 'const char *h = "\\u0056IRTUAL-TEN";\n', {"VIRTUAL-TEN"}),
            ("ps backtick escape", "tools/h.ps1", '$h = "VIRTUAL`-TEN"\n', {"VIRTUAL-TEN"}),
            ("ps backtick unicode", "tools/i.ps1", '$h = "PC-MINI`u{33}"\n', {"PC-MINI3"}),
            ("ps plus", "tools/j.ps1", "$h = 'VIRTUAL-' + 'TEN'\n", {"VIRTUAL-TEN"}),
            ("sh adjacent", "tools/k.sh", "H='VIRTUAL-'TEN\nP=PC-\"MINI3\"\n", {"VIRTUAL-TEN", "PC-MINI3"}),
            ("sh empty quotes", "tools/l.sh", "H=VIRTUAL-''TEN\n", {"VIRTUAL-TEN"}),
            ("sh backslash", "tools/m.sh", "H=PC-MINI\\3\n", {"PC-MINI3"}),
            ("json unicode escape", "tools/n.json", '{"h": "VIRTUAL-\\u0054EN", "p": "\\u0050C-MINI3"}\n', {"VIRTUAL-TEN", "PC-MINI3"}),
            ("py bytes concatenation", "tools/o.py", 'H = b"VIRTUAL-" b"TEN"\nP = (b"PC-"\n     b"MINI\\x33")\n', {"VIRTUAL-TEN", "PC-MINI3"}),
            ("js plus", "tools/q.mjs", "const h = 'PC-' + 'MINI3';\n", {"PC-MINI3"}),
            ("numeric character reference", "tools/r.in", "PC-MINI&#51; VIRTUAL-&#x54;EN\n", {"PC-MINI3", "VIRTUAL-TEN"}),
            ("safe side: a piece boundary at the host edge", "tools/w.cpp", 'auto h = "PC-MINI3" "X";\n', {"PC-MINI3"}),
            ("control two values", "tools/s.cpp", 'auto a = "VIRTUAL-"; auto b = "TEN";\n', set()),
            ("control list of pieces", "tools/t.py", 'H = ["PC-", "MINI3"]\n', set()),
            ("control comment piece", "tools/u.py", 'H = "VIRTUAL-"  # TEN\n', set()),
            ("control longer word", "tools/v.cpp", 'auto h = "PC-" "MINI3X";\n', set()),
            ("control other statement", "tools/x.py", 'a = ("PC-")\nb = ("MINI3")\n', set()),
        ]
        for label, rel, body, want in rows:
            if rel.endswith(".ps1") and PWSH is None:
                continue
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))
        # The list-copy census reads the same decoded text, so a marker spelled with an escape is still a marker.
        result = self._run_census_test("test_no_unpinned_copy_of_the_list_exists",
                                       root=self._census_tree({"tools/esc.h": 'static const char *const kHub\\u0048osts[] = { "x" };\n'}))
        self.assertIn("tools/esc.h", "".join(tb for _, tb in result.failures + result.errors), "an escaped marker hid a list copy")

    def test_red_r17_a_backslash_ends_no_single_quoted_hash_string(self):
        # r17 (adversary advisory A3 on 38fdfaa7): inside a shell or YAML single-quoted string a backslash is text, so x='C:\' closes the
        # string and the rest of the line after a blank `#` is a comment; the census kept the comment as a mention. A double-quoted
        # string still escapes (the safe side).
        for label, rel, body, want in (("sh", "tools/comment.sh", "x='C:\\' # VIRTUAL-TEN\n", set()),
                                       ("yaml", "tools/comment.yml", "x: 'C:\\' # PC-MINI3\n", set()),
                                       ("sh double", "tools/double.sh", 'x="C:\\" # VIRTUAL-TEN"\n', {"VIRTUAL-TEN"}),
                                       ("sh single then code", "tools/code.sh", "x='C:\\'; H=PC-MINI3\n", {"PC-MINI3"})):
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))

    def test_red_r17_the_census_agrees_with_python_on_values_built_from_pieces(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A2 on 38fdfaa7 is a lexing defect): generated Python sources build each value from 1-3 pieces,
        # adjacent or `+`-joined, on one line or across lines inside parentheses; str or bytes, any prefix, some characters written as
        # \x, octal, \u or \N{} escapes; with comment decoys. The oracle is Python itself: every value the module builds, read for a hub
        # host as a whole token. A word that extends a host ("PC-MINI3X") is never cut at the host's edge: a piece boundary there is read
        # as a mention (the safe side, pinned by a row of test_red_r17_a_host_spelled_from_pieces_or_escapes_is_a_mention).
        hosts = [h.upper() for h in _config()["hubHosts"]]
        token = re.compile(r"(?<![\w\-])(" + "|".join(re.escape(h) for h in hosts) + r")(?![\w\-])", re.IGNORECASE)
        words = ["VIRTUAL-TEN", "pc-mini3", "Pc-Mini3", "OTHER-HOST", "PC-MINI", "VIRTUAL-TENX", "XPC-MINI3", "VIRTUAL-T3N"]
        edges = {"VIRTUAL-TENX": {11}, "XPC-MINI3": {1}}
        rng = random.Random(20261206)

        def escaped(ch: str, is_bytes: bool) -> str:
            form = rng.randrange(4 if is_bytes else 6)
            if form == 0:
                return "\\x%02x" % ord(ch)
            if form == 1:
                return "\\%03o" % ord(ch)
            if form == 4:
                return "\\u%04X" % ord(ch)
            if form == 5:
                return "\\N{%s}" % unicodedata.name(ch)
            return ch

        def literal(text: str, is_bytes: bool) -> str:
            q = rng.choice(["'", '"'])
            if rng.random() < 0.25:
                return rng.choice(["rb", "Rb", "bR", "br"] if is_bytes else ["r", "R"]) + q + text + q
            return rng.choice(["b", "B"] if is_bytes else ["", "u", "U"]) + q + "".join(escaped(c, is_bytes) for c in text) + q

        checked = 0
        for _ in range(300):
            lines, n = [], 0
            for _ in range(rng.randrange(1, 4)):
                if rng.random() < 0.2:
                    lines.append("# " + rng.choice(words))
                    continue
                word, is_bytes = rng.choice(words), rng.random() < 0.4
                cuts = sorted({rng.randrange(1, len(word)) for _ in range(rng.randrange(3))} - edges.get(word, set()))
                bounds = [0, *cuts, len(word)]
                parts = [literal(word[a:b], is_bytes) for a, b in zip(bounds, bounds[1:])]
                glue = rng.choice([" ", "", " + ", "\n    ", " +\n    "])
                lines.append(f"v{n} = (" + glue.join(parts) + ")" + rng.choice(["", "  # " + rng.choice(words)]))
                n += 1
            src = "\n".join(lines) + "\n"
            space: dict = {}
            exec(compile(src, "<generated>", "exec"), space)
            want = set()
            for k in range(n):
                value = space[f"v{k}"]
                value = value.decode("latin-1") if isinstance(value, bytes) else value
                want |= {m.group(1).upper() for m in token.finditer(value)}
            with self.subTest(src=src):
                self.assertEqual({"tools/gen.py": want} if want else {}, self._mentions_of("tools/gen.py", src))
            checked += 1
        self.assertEqual(300, checked)

    def _copies_found_with(self, files: dict[str, str], copies: set[str]) -> unittest.TestResult:
        """Run the list-copy census on a tree of FILES with HUB_HOST_LIST_COPIES set to COPIES: it passes only when the census finds
        exactly COPIES (a missed copy and a comment read as one both fail)."""
        result = unittest.TestResult()
        with mock.patch.object(sys.modules[__name__], "ROOT", self._census_tree(files)), \
                mock.patch.object(sys.modules[__name__], "HUB_HOST_LIST_COPIES", set(copies)):
            HubHostListCopyCensusTests("test_no_unpinned_copy_of_the_list_exists").run(result)
        return result

    def test_red_r18_a_declaration_across_lines_or_in_digraphs_is_a_copy(self):
        # r18 (carried adversary A6 on 03ebd5d2, introduced/major): the marker census matched one logical line at a time and only the
        # canonical punctuation, so `kHubHosts[]` NEWLINE `= {...}` and the digraph spelling `kHubHosts<::> = <% ... %>` were no copy.
        # Sibling: a launcher guard compare split across lines inside its parentheses (PowerShell continues a line inside `(`).
        copies = {
            "tools/a6.h": 'static const char *const kHubHosts[]\n= {"OTHER-HOST"};\n',
            "tools/a6d.h": 'static const char *const kHubHosts<::> = <% "OTHER-HOST" %>;\n',
            "tools/a6e.cpp": 'static const char *const kHubHosts\n<:\n2\n:>\n<%\n"OTHER-HOST", "X-Y" %>;\n',
            "tools/a6f.c": 'static const char *const kHubHosts /* n */\n[ ] // size\n= /* list */ {"OTHER-HOST"};\n',
            "tools/a6g.c": '%:define N 2\nstatic const char *const kHubHosts<:N:>=<%"OTHER-HOST"%>;\n',
            "tools/a6.ps1": "if ([string]::Equals(\n    'OTHER-HOST',\n    ([string]$env:COMPUTERNAME))) { exit 17 }\n",
        }
        quiet = {
            "tools/q1.h": '// static const char *const kHubHosts[]\n// = {"OTHER-HOST"};\n',
            "tools/q2.h": '/* static const char *const kHubHosts<::>\n= <% "OTHER-HOST" %>; */\nint n = 1;\n',
            "tools/q3.h": 'static const char *const kOtherHosts<::>\n= <% "OTHER-HOST" %>;\n',
            "tools/q4.h": '// static const char *const kHubHosts[]\n{ int n = 1; }\n',
            "tools/q5.ps1": "<#\nif ([string]::Equals(\n    'OTHER-HOST',\n    ([string]$env:COMPUTERNAME))) { exit 17 }\n#>\n",
        }
        for rel, body in {**copies, **quiet}.items():
            with self.subTest(rel=rel):
                result = self._copies_found_with({rel: body}, {rel} if rel in copies else set())
                self.assertEqual([], result.failures + result.errors, f"the list-copy census misread {rel}")

    def test_red_r18_the_census_agrees_with_the_declaration_grammar_on_generated_spellings(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A6 on 03ebd5d2 is a lexing defect): generated C/C++ declarations of kHubHosts, each token
        # spelled canonically or as its digraph (<: :> <% %>), an optional size and `=`, and between tokens a blank, a newline, a block
        # comment, a line comment or a splice. The oracle is the construction: every positive IS a brace-initialized kHubHosts array
        # declaration by the C/C++ grammar, and every decoy is not code (each line commented out) or declares another name. The census
        # must find exactly the positives.
        rng = random.Random(20261206)
        word = re.compile(r"\w")

        def spell(name: str) -> str:
            toks = ["static", "const", "char", "*", "const", name, rng.choice(["[", "<:"])]
            toks += [rng.choice(["2", "kN"])] if rng.random() < 0.4 else []
            toks += [rng.choice(["]", ":>"])] + (["="] if rng.random() < 0.7 else [])
            toks += [rng.choice(["{", "<%"]), '"OTHER-HOST"'] + ([",", '"X-Y"'] if rng.random() < 0.5 else [])
            toks += [rng.choice(["}", "%>"]), ";"]
            out = toks[0]
            for prev, tok in zip(toks, toks[1:]):
                seps = [" ", "\n", " /* c */ ", "\t\n  ", "\n// note\n", " \\\n"]
                if not (word.search(prev[-1]) and word.search(tok[0])):
                    seps.append("")
                out += rng.choice(seps) + tok
            return out + "\n"

        files: dict[str, str] = {}
        copies: set[str] = set()
        for k in range(120):
            suffix = rng.choice([".h", ".hpp", ".c", ".cpp", ".cu"])
            files[f"tools/p{k}{suffix}"] = spell("kHubHosts")
            copies.add(f"tools/p{k}{suffix}")
            files[f"tools/n{k}{suffix}"] = spell(rng.choice(["kOtherHosts", "kHubHostsOld", "xkHubHosts"]))
            files[f"tools/c{k}{suffix}"] = "".join("// " + ln + "\n" for ln in spell("kHubHosts").split("\n")[:-1]) + "int n = 1;\n"
        result = self._copies_found_with(files, copies)
        self.assertEqual([], result.failures + result.errors, "the list-copy census disagrees with the declaration grammar")
        self.assertEqual(360, len(files))

    def test_red_r19_string_text_without_a_quote_character_is_code_and_a_bracket_comment_is_not(self):
        # r19 (carried adversary A7 on 03ebd5d2, introduced/major): the hash-comment reader opened a string only at a quote character,
        # so the text of a CMake bracket argument, a YAML block scalar and a shell heredoc lost its `#` lines as comments; and a CMake
        # bracket comment (#[=[ ... ]=]) kept its middle lines as code. Rows: the adversary inputs, then each form's variants; the
        # controls are text after the string ends, and text of a form the file's language does not have.
        rows = [
            ("A7 cmake bracket argument", "tools/example.cmake", "set(oldHosts [=[\n# VIRTUAL-TEN\n]=])\n", {"VIRTUAL-TEN"}),
            ("A7 yaml block scalar", "tools/example.yml", "env:\n  HOSTS: |\n    # VIRTUAL-TEN\n", {"VIRTUAL-TEN"}),
            ("A7 shell heredoc", "tools/example.sh", "hosts=$(cat <<EOF\n# VIRTUAL-TEN\nEOF\n)\n", {"VIRTUAL-TEN"}),
            ("A7 reverse cmake bracket comment", "tools/example.cmake", "#[=[\nVIRTUAL-TEN\n]=]\n", set()),
            ("cmakelists bracket argument level 0", "tools/CMakeLists.txt", "set(h [[\n  # PC-MINI3\n]])\n", {"PC-MINI3"}),
            ("cmake bracket argument holds a quote and a close of another level", "tools/b.cmake",
             "set(h [==[ it's ]=] \"\n# PC-MINI3\n]==])\n", {"PC-MINI3"}),
            ("cmake bracket comment then code on its close line", "tools/c.cmake", "#[[ VIRTUAL-TEN\n]] set(h PC-MINI3)\n", {"PC-MINI3"}),
            ("cmake bracket comment holds a quote", "tools/d.cmake", "#[[ it's\n]]\n# PC-MINI3\n", set()),
            ("yaml folded strip in a list", "tools/a.yml", "hosts:\n  - >-\n    # PC-MINI3\n\n    # VIRTUAL-TEN\n", {"PC-MINI3", "VIRTUAL-TEN"}),
            ("yaml block scalar with a comment on its indicator line", "tools/b.yaml", "k: |+ # note\n  # PC-MINI3\n", {"PC-MINI3"}),
            ("yaml top-level block scalar (YAML 1.2 example 9.5 shape)", "tools/c.yml", "--- |\n# VIRTUAL-TEN\n...\n# PC-MINI3\n",
             {"VIRTUAL-TEN"}),
            ("yaml block scalar text holds an apostrophe", "tools/d.yml", "k: |\n  it's\n# PC-MINI3\n", set()),
            ("yaml after the block scalar ends", "tools/e.yml", "k: |\n  text\n# PC-MINI3\nj: 1  # VIRTUAL-TEN\n", set()),
            ("sh heredoc dash quoted", "tools/a.sh", "cat <<-'END'\n\t# PC-MINI3\n\tEND\n# VIRTUAL-TEN\n", {"PC-MINI3"}),
            ("sh heredoc double quoted word", "tools/b.sh", 'cat << "X"\n# VIRTUAL-TEN\nX\n', {"VIRTUAL-TEN"}),
            ("sh heredoc escaped word", "tools/c.sh", "cat <<\\EOF\n# PC-MINI3\nEOF\n", {"PC-MINI3"}),
            ("sh two heredocs on one line", "tools/d.sh", "paste <<A <<B\n# PC-MINI3\nA\n# VIRTUAL-TEN\nB\n", {"PC-MINI3", "VIRTUAL-TEN"}),
            ("suffix-less hook heredoc", "tools/hooks/pre-push", "#!/bin/sh\ncat <<EOF\n# VIRTUAL-TEN\nEOF\n", {"VIRTUAL-TEN"}),
            ("sh heredoc text holds an apostrophe", "tools/e.sh", "cat <<EOF\nit's\nEOF\n# PC-MINI3\n", set()),
            ("sh after the heredoc ends", "tools/f.sh", "cat <<EOF\ntext\nEOF\n# VIRTUAL-TEN\n", set()),
            ("sh here-string is no heredoc", "tools/g.sh", "cat <<<x\n# PC-MINI3\nx\n", set()),
            ("sh commented heredoc is no heredoc", "tools/h.sh", "# cat <<EOF\n# PC-MINI3\nEOF\n", set()),
            ("sh quoted heredoc is no heredoc", "tools/i.sh", "echo '<<EOF'\n# PC-MINI3\nEOF\n", set()),
            ("qmake has no bracket comment", "tools/a.pro", "#[[\nH = PC-MINI3\n]]\n", {"PC-MINI3"}),
        ]
        for label, rel, body, want in rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))

    def test_red_r19_the_census_agrees_with_the_string_grammar_of_shell_yaml_and_cmake(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A7 on 03ebd5d2 is a lexing defect): generated shell, YAML and CMake files, each built from
        # blocks: a whole-line comment, a code line, a string with no quote character (a heredoc in every quoting form, a YAML block
        # scalar with every indicator, a CMake bracket argument of level 0-3), a CMake bracket comment, and decoys (a commented heredoc,
        # a here-string). String text holds apostrophes and `#` lines. The oracle is the construction: the hub hosts placed in code or
        # string text, never those placed in a comment. The census must report exactly those.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        words = [*hosts, "OTHER-HOST"]
        rng = random.Random(20261219)

        def text_lines(want: set, indent: str) -> list[str]:
            lines = []
            for _ in range(rng.randrange(1, 4)):
                w = rng.choice(words)
                want.add(w)
                lines.append(indent + rng.choice(["# ", "", "it's ", "  # x "]) + w)
            return lines

        def shell(want: set) -> list[str]:
            shape = rng.randrange(5)
            w = rng.choice(words)
            if shape == 0:
                return ["# " + w]
            if shape == 1:
                want.add(w)
                return ["H=" + w + rng.choice(["", "  # " + rng.choice(words)])]
            if shape == 2:
                word = rng.choice(["EOF", "END_X", "x1"])
                dash = rng.random() < 0.5
                opener = rng.choice([word, "'" + word + "'", '"' + word + '"', "\\" + word])
                indent = "\t" if dash else ""
                return [rng.choice(["cat ", "hosts=$(cat ", "f "]) + "<<" + ("-" if dash else "") + rng.choice(["", " "]) + opener,
                        *text_lines(want, indent), indent + word] + ([")"] if rng.random() < 0.3 else [])
            if shape == 3:
                return ["# cat <<EOF", "# " + w]
            return ["cat <<<" + rng.choice(["x", "'y z'"]), "# " + w]

        keys = itertools.count()

        def yaml(want: set) -> list[str]:
            # every block is a key of one top-level mapping (each key new), so the file stays one valid YAML document
            shape = rng.randrange(4)
            w = rng.choice(words)
            key = "k%d" % next(keys)
            if shape == 0:
                return ["# " + w]
            if shape == 1:
                want.add(w)
                return [key + ": " + w + rng.choice(["", "  # " + rng.choice(words)])]
            if shape == 2:
                head = rng.choice([key + ": ", key + ":\n  - ", key + ":\n  j: "])
                base = "    " if "\n" in head else "  "
                ind = rng.choice(["|", ">", "|-", ">-", "|+", ">+"])
                body = text_lines(want, base)
                if rng.random() < 0.4:
                    body.insert(rng.randrange(1, len(body) + 1), "")
                return [head + ind + rng.choice(["", " # " + rng.choice(words)]), *body]
            return ["#  k: |", "# " + w]

        def cmake(want: set) -> list[str]:
            shape = rng.randrange(5)
            w = rng.choice(words)
            eq = "=" * rng.randrange(4)
            if shape == 0:
                return ["# " + w]
            if shape == 1:
                want.add(w)
                return ["set(h " + w + ")" + rng.choice(["", " # " + rng.choice(words)])]
            if shape == 2:
                return ["set(h [" + eq + "[" + rng.choice(["", " it's"]), *text_lines(want, ""), "]" + eq + "])"]
            if shape == 3:
                return ["#[" + eq + "[ " + rng.choice(["", "it's "]) + w, "# " + rng.choice(words), "]" + eq + "]"]
            return ["# [[ " + w, "set(x 1)"]

        checked = 0
        for k in range(240):
            rel, build = [("tools/g%d.sh" % k, shell), ("tools/g%d.yml" % k, yaml), ("tools/g%d.cmake" % k, cmake)][k % 3]
            want: set = set()
            lines = [ln for _ in range(rng.randrange(1, 5)) for ln in build(want)]
            src = "\n".join(lines) + "\n"
            want = {w for w in want if w in hosts}
            with self.subTest(src=src):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, src))
            checked += 1
        self.assertEqual(240, checked)

    def test_red_r19_a_pinned_copy_kept_in_a_comment_or_string_satisfies_no_pin(self):
        # r19 (carried adversary A5 on 03ebd5d2, introduced/major): each source pin searched the SOURCE text for one spelling, so the
        # pinned line kept in a <# #> comment, an unused here-string or a dead namespace passed while the live copy, written in another
        # spelling, dropped a host. Rows: the adversary inputs for the lint, the launcher and the header, then their variants. Each
        # mutation must fail its pin; the real files pass.
        if PWSH is None:
            self.skipTest("the PowerShell rows need pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        self.assertEqual([], (lambda r: r.failures + r.errors)(self._run_census_test(lint_pin, lint_text=real)), "the real lint must pass")
        line = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        pad, dropped = line.group(1), line.group(0).replace("|pc-mini3", "", 1)
        self.assertNotEqual(line.group(0), dropped)
        names = re.search(r"^\s*HostNames\s*=\s*@\(.*?\)\s*$", real, re.MULTILINE).group(0)
        lint_rows = {
            "A5 input: <# #> comment, live ${hostMarker}": real.replace(
                line.group(0), "<#\n" + line.group(0) + "\n#>\n" + dropped.replace("$hostMarker", "${hostMarker}", 1), 1),
            "here-string, live ${hostMarker}": real.replace(
                line.group(0), pad + "$null = @'\n" + line.group(0) + "\n'@\n" + dropped.replace("$hostMarker", "${hostMarker}", 1), 1),
            "kept, then rewritten by $script:hostMarker": real.replace(
                line.group(0), line.group(0) + "\n" + dropped.replace("$hostMarker", "$script:hostMarker", 1), 1),
            "kept, then rewritten by Set-Variable": real.replace(
                line.group(0), line.group(0) + "\n" + pad + "Set-Variable -Name hostMarker -Value 'x'", 1),
            "kept, published under another value": real.replace("HostMarker = $hostMarker", "HostMarker = '(?i)x'", 1),
            # the decoy is another key of the same hashtable, so the mutated lint still parses
            "HostNames kept in a here-string, live key quoted": real.replace(
                names, "        Decoy = @'\n" + names + "\n'@\n" + names.replace("HostNames", "'HostNames'", 1).replace(", 'pc-mini3'", "", 1), 1),
        }
        for label, text in lint_rows.items():
            with self.subTest(row=label):
                self.assertNotEqual(real, text)
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")

        name = GUARDED_LAUNCHERS[0]
        launcher = (PROFILING / name).read_text(encoding="utf-8")
        guard = re.search(r"(?m)^if \(\(\[string\]::Equals\('.*\n(?:.*\n)*?\}\r?\n", launcher).group(0)
        one_host = guard.replace(re.search(r" -or \[string\]::Equals\('PC-MINI3'.*?OrdinalIgnoreCase\)", guard).group(0), "", 1)
        self.assertNotEqual(guard, one_host)
        launcher_rows = {
            "A5 input: guard kept in an unused here-string, live guard indented": launcher.replace(
                guard, "$null = @'\n" + guard + "'@\n" + "".join("    " + ln + "\n" for ln in one_host.splitlines()), 1),
            "guard kept in a <# #> comment, live guard of another shape": launcher.replace(
                guard, "<#\n" + guard + "#>\nif ($env:COMPUTERNAME -eq 'VIRTUAL-TEN') { exit 17 }\n", 1),
            "a second live compare of the machine name": launcher.replace(
                guard, guard + "if ($env:COMPUTERNAME -in @('VIRTUAL-TEN')) { exit 17 }\n", 1),
        }
        pin = CopiesArePinnedToTheFileTests("test_every_launcher_guard_equals_the_file")
        for label, text in {"control: the real launcher": launcher, **launcher_rows}.items():
            with self.subTest(row=label):
                tree = self._census_tree({f"tools/profiling/{name}": text})
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "PROFILING", tree / "tools" / "profiling"), \
                        mock.patch.object(sys.modules[__name__], "GUARDED_LAUNCHERS", [name]):
                    pin.run(result)
                    try:
                        block = LauncherGuardBlockTests._guard_block(name)
                    except AssertionError:
                        block = None
                if label.startswith("control"):
                    self.assertEqual([], result.failures + result.errors, "the real launcher must pass")
                    self.assertIn("'PC-MINI3'", block)
                else:
                    self.assertTrue(result.failures or result.errors, f"the launcher pin passed: {label}")
                    self.assertTrue(block is None or "'PC-MINI3'" not in block, f"the extractor returned a guard that does not run: {label}")

        header = GUARD_HEADER.read_text(encoding="utf-8")
        decl = re.search(r"inline const char \*const kHubHosts\[\] = \{.*?\};", header).group(0)
        header_rows = {
            "A5 input: original in namespace sample, live kHubHosts[1]": header.replace(
                decl, 'namespace sample { ' + decl + ' }\ninline const char *const kHubHosts[1] = { "VIRTUAL-TEN" };', 1),
            "original in a comment, live kHubHosts[1]": header.replace(
                decl, '/* ' + decl + ' */\ninline const char *const kHubHosts[1] = { "VIRTUAL-TEN" };', 1),
            "original in a raw string, live kHubHosts[1]": header.replace(
                decl, 'inline const char *kOld = R"(' + decl + ')";\ninline const char *const kHubHosts[1] = { "VIRTUAL-TEN" };', 1),
            "kRefusalToken in a comment, live brace-initialized": re.sub(
                r'inline const char \*const kRefusalToken = ("[^"]+");',
                lambda m: "// " + m.group(0) + '\ninline const char *const kRefusalToken{ "OTHER" };', header, count=1),
        }
        pin = CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file")
        for label, text in {"control: the real header": header, **header_rows}.items():
            with self.subTest(row=label):
                path = self._census_tree({"HubHostPlaybackGuard.h": text}) / "HubHostPlaybackGuard.h"
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", path):
                    pin.run(result)
                if label.startswith("control"):
                    self.assertEqual([], result.failures + result.errors, "the real header must pass")
                else:
                    self.assertNotEqual(header, text)
                    self.assertTrue(result.failures or result.errors, f"the header pin passed: {label}")

    def test_red_r19_the_lint_pin_agrees_with_the_live_code_for_every_decoy_and_live_spelling(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A5 on 03ebd5d2 is a lexing defect: the pin read source text, not live code): every pairing of
        # a decoy copy of the pinned $hostMarker line (none, a # comment, a <# #> block, a single- or double-quoted here-string, a
        # quoted string) with a live line (the original, the original with a host dropped, a braced or scope-qualified spelling of
        # either, a second write after the original, none at all), the decoy before or after the live line. The oracle is the
        # construction: the lint's live marker is the pinned one exactly when the live line is the original line, unchanged and
        # alone. The pin must pass exactly then.
        if PWSH is None:
            self.skipTest("the lint pin needs pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        line = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        orig, pad = line.group(0), line.group(1)
        dropped = orig.replace("|pc-mini3", "", 1)
        decoys = {"none": None, "line comment": pad + "# " + orig.strip(), "block comment": "<#\n" + orig + "\n#>",
                  "single here-string": pad + "$null = @'\n" + orig + "\n'@", "double here-string": pad + "$null = @\"\n" + orig.replace("$", "`$") + "\n\"@",
                  "quoted string": pad + "$null = '" + orig.strip() + "'"}
        lives = {"original": (orig, True), "host dropped": (dropped, False),
                 "braced original": (orig.replace("$hostMarker", "${hostMarker}", 1), False),
                 "scoped dropped": (dropped.replace("$hostMarker", "$script:hostMarker", 1), False),
                 "original then a second write": (orig + "\n" + pad + "$hostMarker += '|x'", False), "none": (pad + "$null = 1", False)}
        checked = 0
        for (dname, decoy), (lname, (live, want)), after in itertools.product(decoys.items(), lives.items(), (False, True)):
            if decoy is None and after:
                continue
            block = live if decoy is None else (live + "\n" + decoy if after else decoy + "\n" + live)
            text = real.replace(orig, block, 1)
            with self.subTest(decoy=dname, live=lname, decoy_after=after):
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertEqual(want, not (result.failures or result.errors), "".join(tb for _, tb in result.failures + result.errors)[-400:])
            checked += 1
        self.assertEqual(66, checked)

    def _launcher_pin_result(self, name: str, text: str) -> unittest.TestResult:
        tree = self._census_tree({f"tools/profiling/{name}": text})
        result = unittest.TestResult()
        with mock.patch.object(sys.modules[__name__], "PROFILING", tree / "tools" / "profiling"), \
                mock.patch.object(sys.modules[__name__], "GUARDED_LAUNCHERS", [name]):
            CopiesArePinnedToTheFileTests("test_every_launcher_guard_equals_the_file").run(result)
        return result

    def test_red_r20_every_live_read_of_the_machine_name_is_the_guard_its_message_or_a_record(self):
        # r20 (adversary A9 on b2c1413f, introduced/major): the r19 compare-line pattern wanted the operator AFTER COMPUTERNAME, so a
        # second guard `[string]::Equals('BACHELOR', $env:COMPUTERNAME, ...)` after the pinned one passed while the launcher then
        # refused BACHELOR. Siblings of the class: a compare split over lines, the name read inside an expandable string, and the name
        # read by another source. A13 (minor): a character outside the BMP before the guard shifted the mask's offsets and broke the pin.
        if PWSH is None:
            self.skipTest("the launcher pin needs pwsh")
        name = GUARDED_LAUNCHERS[0]
        launcher = (PROFILING / name).read_text(encoding="utf-8")
        guard = re.search(r"(?m)^if \(\(\[string\]::Equals\('.*\n(?:.*\n)*?\}\r?\n", launcher).group(0)
        failing = {
            "A9 input: Equals with the name second": "if ([string]::Equals('BACHELOR', $env:COMPUTERNAME, [StringComparison]::OrdinalIgnoreCase)) { exit 18 }\n",
            "a compare split over two lines": "if ([string]::Equals('BACHELOR',\n    $env:COMPUTERNAME)) { exit 18 }\n",
            "the name read inside an expandable string": "if (\"$env:COMPUTERNAME\" -eq 'BACHELOR') { exit 18 }\n",
            "the name compared in a subexpression of a string": "Write-Host \"$($env:COMPUTERNAME -eq 'BACHELOR')\"\n",
            "a braced env name, operator first": "if ('BACHELOR' -eq ${env:COMPUTERNAME}) { exit 18 }\n",
            "[Environment]::MachineName": "if ([Environment]::MachineName -eq 'BACHELOR') { exit 18 }\n",
            "GetEnvironmentVariable": "if ([Environment]::GetEnvironmentVariable('COMPUTERNAME') -eq 'BACHELOR') { exit 18 }\n",
            "the name keyed in the whole environment": "$all = [Environment]::GetEnvironmentVariables()\nif ($all[\"ComputerName\"] -eq 'BACHELOR') { exit 18 }\n",
            "Get-Item on the env drive": "if ((Get-Item env:COMPUTERNAME).Value -eq 'BACHELOR') { exit 18 }\n",
            "a record that also compares": "$r = @{ host = $env:COMPUTERNAME -eq 'BACHELOR' }\n",
        }
        passing = {
            "control: the real launcher": launcher,
            "control: a bare record of the name after the guard": launcher.replace(
                guard, guard + "$rec = @{\n    who = $env:COMPUTERNAME\n}\n", 1),
            "A13 input: an astral comment before the guard": launcher.replace(guard, "# \U0001F600\n" + guard, 1),
            "an astral character in a string and a comment before the guard": launcher.replace(
                guard, "$null = 'a\U0001F600b' # \U0001F600 \U0001F600\n" + guard, 1),
        }
        for label, text in passing.items():
            with self.subTest(row=label):
                result = self._launcher_pin_result(name, text)
                self.assertEqual([], result.failures + result.errors, f"the launcher pin failed: {label}")
        for label, extra in failing.items():
            with self.subTest(row=label):
                text = launcher.replace(guard, guard + extra, 1)
                self.assertNotEqual(launcher, text)
                result = self._launcher_pin_result(name, text)
                self.assertTrue(result.failures or result.errors, f"the launcher pin passed: {label}")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        line = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE).group(0)
        names = re.search(r"^\s*HostNames\s*=\s*@\(.*?\)\s*$", real, re.MULTILINE).group(0)
        for label, text in {"A13 input: astral comment before $hostMarker": real.replace(line, "# \U0001F600\n" + line, 1),
                            "astral comment before HostNames": real.replace(names, "        # \U0001F600 \U0001F600\n" + names, 1)}.items():
            with self.subTest(row=label):
                self.assertNotEqual(real, text)
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertEqual([], result.failures + result.errors, f"the lint pin failed: {label}")

    def test_red_r20_the_mask_offsets_agree_with_the_text_for_generated_astral_placements(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A13 is an exactness defect in offsets): generated PowerShell texts with characters outside the
        # BMP placed in comments, literal strings, expandable strings and code-free lines. The oracle is the construction: every live
        # token `$v<k> = <k>` sits at the same offset in the mask as in the text, and the mask is as long as the text.
        if PWSH is None:
            self.skipTest("the mask needs pwsh")
        rng = random.Random(20261207)
        astral = ["\U0001F600", "\U00010348", "\U0001D11E"]
        lines, live = [], []
        for k in range(40):
            a = rng.choice(astral) * rng.randrange(1, 3)
            shape = rng.randrange(4)
            lines.append([f"# {a}", f"$null = '{a}'", f"$null = \"{a}\"", f"<# {a} #>"][shape])
            lines.append(f"$v{k} = {k}")
            live.append(f"$v{k} = {k}")
        text = "\n".join(lines) + "\n"
        for mode in (1, 2):
            with self.subTest(mode=mode):
                mask = _ps_code_mask(text, mode)
                self.assertEqual(len(text), len(mask))
                for token in live:
                    at = text.index(token + "\n")
                    self.assertEqual(token, mask[at:at + len(token)], token)

    def test_red_r20_a_pinned_header_name_occurs_only_where_the_header_uses_it(self):
        # r20 (adversary A7 on b2c1413f, introduced/major): a raw-string example of the kHubHosts declaration was counted as THE live
        # definition, while a macro alias named the live, shorter array. Siblings: a token-pasted name, an alias reference, and a
        # constant whose literal is only the first of two (advisory A14: `17 + 1`, an adjacent "_OTHER").
        header = GUARD_HEADER.read_text(encoding="utf-8")
        decl = re.search(r"inline const char \*const kHubHosts\[\] = \{.*?\};", header).group(0)
        rows = {
            "A7 input: raw-string example, macro-named live array": header.replace(
                decl, 'inline const char *const staleExample = R"pin(kHubHosts[] = { "VIRTUAL-TEN", "PC-MINI3" })pin";\n'
                      '#define HUB_LIST_NAME kHubHosts\ninline const char *const HUB_LIST_NAME[] = { "VIRTUAL-TEN" };', 1),
            "token-pasted name, raw-string example": header.replace(
                decl, 'inline const char *const staleExample = R"(kHubHosts[] = { "VIRTUAL-TEN", "PC-MINI3" })";\n'
                      '#define HUB_CAT(a, b) a##b\ninline const char *const HUB_CAT(kHub, Hosts)[] = { "VIRTUAL-TEN" };', 1),
            "declaration in a plain string, live array named through an alias": header.replace(
                decl, 'inline const char *const note = "kHubHosts[] = { \\"VIRTUAL-TEN\\", \\"PC-MINI3\\" }";\n'
                      'inline const char *const kOnlyHosts[] = { "VIRTUAL-TEN" };\nusing kHubHostsAlias = int;', 1),
            "an alias reference beside the declaration": header.replace(
                decl, decl + "\ninline const char *const *const kAlias = kHubHosts;", 1),
            "A14 input: exit code 17 + 1": header.replace("kRefusalExitCode = 17;", "kRefusalExitCode = 17 + 1;", 1),
            "A14 input: adjacent literal after the token": header.replace(
                '"HUB_VM_LOCAL_PLAYBACK_REFUSED";', '"HUB_VM_LOCAL_PLAYBACK_REFUSED" "_OTHER";', 1),
            "A14 input: adjacent literal after the override value": header.replace(
                '"CI_FIXTURE_ONLY";', '"CI_FIXTURE_ONLY" "_OTHER";', 1),
        }
        pin = CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file")
        for label, text in {"control: the real header": header, **rows}.items():
            with self.subTest(row=label):
                path = self._census_tree({"HubHostPlaybackGuard.h": text}) / "HubHostPlaybackGuard.h"
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", path):
                    pin.run(result)
                if label.startswith("control"):
                    self.assertEqual([], result.failures + result.errors, "the real header must pass")
                else:
                    self.assertNotEqual(header, text)
                    self.assertTrue(result.failures or result.errors, f"the header pin passed: {label}")

    def test_red_r20_a_heredoc_word_is_any_shell_word(self):
        # r20 (adversary A5 on b2c1413f, introduced/major): an unquoted heredoc word had to start with a letter and a quoted one could
        # not be empty, so `<<123` and `<<''` opened nothing and their `#` body lines were dropped as comments. Rows: the adversary
        # inputs, mixed quoting, the dash form with an empty word, and the controls (an arithmetic shift and text after the body).
        rows = [
            ("A5 input: digit word", "tools/a.sh", "value=$(cat <<123\n# VIRTUAL-TEN\n123\n)\n", {"VIRTUAL-TEN"}),
            ("A5 input: empty quoted word", "tools/b.sh", "value=$(cat <<''\n# PC-MINI3\n\n)\n", {"PC-MINI3"}),
            ("mixed quoting", "tools/c.sh", "cat <<E\"O\"F\n# PC-MINI3\nEOF\n# VIRTUAL-TEN\n", {"PC-MINI3"}),
            ("dash form, empty double-quoted word", "tools/d.sh", "cat <<-\"\"\n\t# PC-MINI3\n\t\n# VIRTUAL-TEN\n", {"PC-MINI3"}),
            ("punctuated word", "tools/e.sh", "cat <<a+b@1\n# VIRTUAL-TEN\na+b@1\n# PC-MINI3\n", {"VIRTUAL-TEN"}),
            ("control: arithmetic shift", "tools/f.sh", "x=$((1 << 2))\n# VIRTUAL-TEN\n", set()),
            ("control: shift in a (( )) command", "tools/g.sh", "(( y = 1 << 3 ))\n# PC-MINI3\n", set()),
        ]
        for label, rel, body, want in rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))

    def test_red_r20_the_census_agrees_with_the_heredoc_word_grammar_on_generated_words(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A5 is a lexing defect): generated heredoc words -- digits, letters and punctuation, empty when
        # quoted -- in every quoting form (plain, single, double, backslash, two pieces quoted differently), the dash form with tab
        # indents. The oracle is the construction: the hosts written in the body are read, the host in the comment after the
        # delimiter line is not.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612070)
        files, want = {}, {}
        for k in range(60):
            word = "".join(rng.choice("abcXYZ0123456789_.+@%") for _ in range(rng.randrange(0 if k % 4 else 1, 6)))
            if not word:
                opener = rng.choice(["''", '""'])
            else:
                cut = rng.randrange(len(word) + 1)
                opener = rng.choice([word, "'" + word + "'", '"' + word + '"',
                                     "\\" + word, word[:cut] + "'" + word[cut:] + "'", '"' + word[:cut] + '"' + word[cut:]])
            dash = rng.random() < 0.4
            indent = "\t" if dash else ""
            inside, after = rng.choice(hosts), rng.choice(hosts)
            rel = f"tools/w{k}.sh"
            files[rel] = (rng.choice(["cat ", "v=$(cat "]) + "<<" + ("-" if dash else "") + rng.choice(["", " "]) + opener + "\n"
                          + indent + "# " + inside + "\n" + indent + word + "\n# " + after + "\n")
            want[rel] = {inside}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual({rel: w for rel, w in want.items()}, got)

    def test_red_r20_a_binary_flagged_census_source_omitted_from_the_walk_fails_the_coverage_check(self):
        # r20 (adversary A10 on b2c1413f, introduced/major): git flags a BOM-marked UTF-16 source i/-text, and the coverage check
        # dropped every i/-text record before asking whether the walk listed it, so a sparse (omitted) UTF-16 copy of the list escaped.
        name = "test_every_tracked_text_suffix_under_the_census_roots_is_read_or_excluded_with_a_reason"
        root = self._census_tree({"tools/present.ps1": "$n = 1\n"})
        listing = (b"i/-text w/ attr/                 \ttools/sparse-old-hosts.ps1\0"
                   b"i/lf    w/lf   attr/                 \ttools/present.ps1\0")
        real_run = subprocess.run

        def fake_run(args, *a, **kw):
            if list(args[:1]) == ["git"] and "ls-files" in args:
                return subprocess.CompletedProcess(args, 0, listing, b"")
            return real_run(args, *a, **kw)

        for label, walked, fails in (("A10 input: the BOM source is omitted", ["tools/present.ps1"], True),
                                     ("control: both are walked", ["tools/present.ps1", "tools/sparse-old-hosts.ps1"], False)):
            with self.subTest(row=label):
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "ROOT", root), mock.patch.object(subprocess, "run", fake_run), \
                        mock.patch.object(sys.modules[__name__], "_hub_host_census_files",
                                          lambda: [(root / rel, rel) for rel in walked]):
                    HubHostListCopyCensusTests(name).run(result)
                failed = "".join(tb for _, tb in result.failures + result.errors)
                if fails:
                    self.assertIn("sparse-old-hosts.ps1", failed, label)
                else:
                    self.assertEqual("", failed, label)

    def test_red_r20_a_host_joined_from_raw_pieces_long_escapes_or_fstring_fields_is_read(self):
        # r20 (adversary A6 on b2c1413f, introduced/major): a raw string's delimiter sat between two joined pieces, C's \x read only two
        # hex digits, and an f-string's constant field was a separate value. Rows: the adversary inputs, then variants and controls.
        rows = [
            ("A6 input: delimited raw pieces", "tools/a.cpp", 'const char *host = R"tag(VIRTUAL-)tag" R"tag(TEN)tag";\n', {"VIRTUAL-TEN"}),
            ("A6 input: long hex escape", "tools/b.cpp", 'const char *host = "VIRTUAL-\\x000054" "EN";\n', {"VIRTUAL-TEN"}),
            ("A6 input: f-string field", "tools/c.py", "host = f'PC-{\"MINI3\"}'\n", {"PC-MINI3"}),
            ("raw piece then plain piece, u8 prefix", "tools/d.cpp", 'auto h = u8R"x(PC-)x" "MINI3";\n', {"PC-MINI3"}),
            ("f-string of two constant fields", "tools/e.py", "h = f'{\"VIRTUAL\"}-{\"TEN\"}'\n", {"VIRTUAL-TEN"}),
            ("control: an f-string field that is a name", "tools/f.py", "h = f'PC-{name}MINI3'\n", set()),
            ("control: a long escape that names no host", "tools/g.cpp", 'const char *s = "VIRTUAL-\\x0000541";\n', set()),
        ]
        for label, rel, body, want in rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))

    def test_red_r20_a_lint_write_by_a_run_time_name_fails_the_lint_pin(self):
        # r20 (adversary A8 on b2c1413f, introduced/major): Set-Variable with a computed name, or the word-list table written at a
        # computed key, has no name in the code mask, so the closed write set missed it. Each mutation must fail the lint pin.
        if PWSH is None:
            self.skipTest("the lint pin needs pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        marker = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        lists = re.search(r"^(\s*)\$lists = Get-LocalPlaybackLintWordLists\s*$", real, re.MULTILINE)
        after_marker = lambda extra: real.replace(marker.group(0), marker.group(0) + "\n" + marker.group(1) + extra, 1)
        after_lists = lambda extra: real.replace(lists.group(0), lists.group(0) + "\n" + lists.group(1) + extra, 1)
        rows = {
            "A8 input: Set-Variable with a computed name": after_marker("Set-Variable -Name ('host' + 'Marker') -Value '(?!)'"),
            "A8 input: the table written at a computed key": after_lists("$lists[('Host' + 'Names')] = @('localhost')"),
            "the sv alias with a computed name": after_marker("sv ('host' + 'Marker') '(?!)'"),
            "the session-state API": after_marker("$ExecutionContext.SessionState.PSVariable.Set(('host' + 'Marker'), '(?!)')"),
            "the variable: drive": after_marker("${variable:hostMarker} = '(?!)'"),
            "a member of the table assigned": after_lists("$lists.HostNames = @('localhost')"),
            "a method call on the table": after_lists("$lists.Remove('HostNames')"),
            "a member of a member of the table changed": after_lists("$lists.HostNames.Clear()"),
        }
        self.assertEqual([], (lambda r: r.failures + r.errors)(self._run_census_test(lint_pin, lint_text=real)), "the real lint must pass")
        for label, text in rows.items():
            with self.subTest(row=label):
                self.assertNotEqual(real, text)
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")

    def test_red_r20_fix1_the_adversary_inputs_on_b48bb912_fail_their_pins(self):
        # r20 fix iteration 1 (adversary pass on b48bb912, A1-A5, each introduced/major): the header pin missed an `#if 0` copy beside a
        # digraph macro (A1); the f-string reading spelled a formatted field as its literal (A2); the lint table was changed through a
        # parenthesized member (A3); a launcher read the machine name by a computed environment name (A4); and a `#` after an escaped
        # blank was read as a shell comment (A5).
        header = GUARD_HEADER.read_text(encoding="utf-8")
        decl = re.search(r"inline const char \*const kHubHosts\[\] = \{.*?\};", header).group(0)
        header_rows = {
            "A1 input: #if 0 copy, digraph macro and paste": header.replace(
                decl, "#if 0\n" + decl + "\n#endif\n%:define HUB_CAT(a,b) a %:%: b\n"
                      'inline const char *const HUB_CAT(kHub,Hosts)[] = { "VIRTUAL-TEN" };', 1),
            "an #if 0 copy beside a live copy of another name": header.replace(
                decl, "#if 0\n" + decl + '\n#else\ninline const char *const kOther[] = { "VIRTUAL-TEN" };\n#endif', 1),
            "a trigraph define": header.replace(decl, decl + "\n??=define kExtra 1", 1),
        }
        pin = CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file")
        for label, text in header_rows.items():
            with self.subTest(row=label):
                path = self._census_tree({"HubHostPlaybackGuard.h": text}) / "HubHostPlaybackGuard.h"
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", path):
                    pin.run(result)
                self.assertNotEqual(header, text)
                self.assertTrue(result.failures or result.errors, f"the header pin passed: {label}")
        mention_rows = [
            ("A2 input: a :c format spec", "tools/a.py", "host = f'PC-MINI{51:c}'\n", {"PC-MINI3"}),
            ("A2 input: a :g format spec", "tools/b.py", "host = f'PC-MINI{3.0:g}'\n", {"PC-MINI3"}),
            ("a !s conversion with a width", "tools/c.py", "host = f'VIRTUAL-{\"TEN\"!s:3}'\n", {"VIRTUAL-TEN"}),
            ("control: a format spec with a field", "tools/d.py", "host = f'PC-MINI{3:{w}}'\n", set()),
            ("A5 input: a # after an escaped blank", "tools/e.sh", "host=prefix\\ #PC-MINI3\nhost=${host##*#}\n", {"PC-MINI3"}),
            ("control: a # after an escaped backslash and a blank", "tools/f.sh", "x=a\\\\ #PC-MINI3\n", set()),
        ]
        for label, rel, body, want in mention_rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))
        if PWSH is None:
            return
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        lists = re.search(r"^(\s*)\$lists = Get-LocalPlaybackLintWordLists\s*$", real, re.MULTILINE)
        after_lists = lambda extra: real.replace(lists.group(0), lists.group(0) + "\n" + lists.group(1) + extra, 1)
        for label, text in {"A3 input: a parenthesized member written": after_lists("($lists.HostNames)[2] = 'pc-mini4'"),
                            "A3 input: an alias of the member array": after_lists("$alias = $lists.HostNames; $alias[2] = 'pc-mini4'"),
                            "a second fetch of the table": after_lists("$again = Get-LocalPlaybackLintWordLists")}.items():
            with self.subTest(row=label):
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")
        name = GUARDED_LAUNCHERS[0]
        launcher = (PROFILING / name).read_text(encoding="utf-8")
        guard = re.search(r"(?m)^if \(\(\[string\]::Equals\('.*\n(?:.*\n)*?\}\r?\n", launcher).group(0)
        for label, extra in {"A4 input: a computed environment name":
                             "if ([Environment]::GetEnvironmentVariable(('COMPUTER'+'NAME')) -eq 'BACHELOR') { exit 18 }\n",
                             "the whole environment read in another shape":
                             "$all = [Environment]::GetEnvironmentVariables(); if ($all[('COMPUTER'+'NAME')] -eq 'BACHELOR') { exit 18 }\n"}.items():
            with self.subTest(row=label):
                result = self._launcher_pin_result(name, launcher.replace(guard, guard + extra, 1))
                self.assertTrue(result.failures or result.errors, f"the launcher pin passed: {label}")

    def test_red_r20b_the_adversary_inputs_on_8f276280_fail_their_pins(self):
        # r20b (adversary pass on 8f276280, A1-A4, each introduced/major): a heredoc delimiter kept the backslash of a double-quoted
        # escape (A1); the lint ran a variable command named at run time (A2); a launcher read the machine name through the Env: drive
        # by a computed path (A3); and an f-string's nested constant fields were reading breaks (A4).
        mention_rows = [
            ("A1 input: an escaped dollar in a double-quoted word", "tools/adversary-hosts.sh",
             'IFS= read -r -d "" host <<"E\\$OF"\nE\\$OF\n#PC-MINI3\nE$OF\nhost=${host##*#}\n', {"PC-MINI3"}),
            ("an escaped quote in a double-quoted word", "tools/b.sh", 'cat <<"E\\"OF"\n# VIRTUAL-TEN\nE"OF\n# PC-MINI3\n', {"VIRTUAL-TEN"}),
            ("a kept backslash in a double-quoted word", "tools/c.sh", 'cat <<"a\\b"\n# PC-MINI3\na\\b\n# VIRTUAL-TEN\n', {"PC-MINI3"}),
            ("an escaped backslash in a double-quoted word", "tools/d.sh", 'cat <<"E\\\\OF"\nE\\\\OF\n# PC-MINI3\nE\\OF\n', {"PC-MINI3"}),
            ("an escaped dollar unquoted", "tools/e.sh", "cat <<\\$EOF\n# PC-MINI3\n$EOF\n# VIRTUAL-TEN\n", {"PC-MINI3"}),
            ("A4 input: a format spec with a constant field", "tools/adversary-hosts.py", "host = f'PC-MINI{3:{1}}'\n", {"PC-MINI3"}),
            ("A4 input: a nested f-string", "tools/g.py", "host = f'PC-{f\"MINI{3}\"}'\n", {"PC-MINI3"}),
            ("a constant operator in a field", "tools/h.py", "host = f'PC-MINI{1 + 2}'\n", {"PC-MINI3"}),
            ("a joined constant in a field", "tools/i.py", "host = f'{\"VIRTUAL-\" + \"TEN\"}'\n", {"VIRTUAL-TEN"}),
            ("control: a repeat too large to build", "tools/j.py", "host = f'PC-MINI{\"3\" * 99999999}'\n", set()),
            ("control: a field reading a name", "tools/k.py", "host = f'PC-MINI{f\"{n}\"}'\n", set()),
        ]
        for label, rel, body, want in mention_rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))
        if PWSH is None:
            self.skipTest("the lint and launcher pins need pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        marker = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        after_marker = lambda extra: real.replace(marker.group(0), marker.group(0) + "\n" + marker.group(1) + extra, 1)
        lint_rows = {
            "A2 input: a computed command and name": after_marker("& ('Set-' + 'Variable') -Name ('host' + 'Marker') -Value '(?!)'"),
            "a quoted command name": after_marker("& 'Set-Variable' -Name hostMarker -Value '(?!)'"),
            "a command held in a variable": after_marker("$c = 'Set-' + 'Variable'; & $c -Name ('host' + 'Marker') -Value '(?!)'"),
            "a dot-sourced computed command": after_marker(". ('Set-' + 'Variable') ('host' + 'Marker') '(?!)'"),
            "Get-Variable then a .Value write": after_marker("(Get-Variable ('host' + 'Marker')).Value = '(?!)'"),
            "code run from text": after_marker("iex ('$host' + 'Marker = ''(?!)''')"),
        }
        for label, text in lint_rows.items():
            with self.subTest(row=label):
                self.assertNotEqual(real, text)
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")
        name = GUARDED_LAUNCHERS[0]
        launcher = (PROFILING / name).read_text(encoding="utf-8")
        guard = re.search(r"(?m)^if \(\(\[string\]::Equals\('.*\n(?:.*\n)*?\}\r?\n", launcher).group(0)
        launcher_rows = {
            "A3 input: Get-Item on a computed Env: path": "if ((Get-Item ('Env:COMPUTER'+'NAME')).Value -eq 'BACHELOR') { exit 18 }\n",
            "the gi alias": "if ((gi ('Env:COMPUTER'+'NAME')).Value -eq 'BACHELOR') { exit 18 }\n",
            "Join-Path into Get-Content": "if ((Get-Content -LiteralPath (Join-Path 'Env:' 'COMPUTERNAME')) -eq 'BACHELOR') { exit 18 }\n",
            "pieces joined by -join": "if ((Get-Item (('Env', 'COMPUTER', 'NAME') -join '')).Value -eq 'BACHELOR') { exit 18 }\n",
            "a computed static member": "if ([Environment]::('Machine' + 'Name') -eq 'BACHELOR') { exit 18 }\n",
            "a computed command": "if ((& ('Get-' + 'Item') 'Env:COMPUTERNAME').Value -eq 'BACHELOR') { exit 18 }\n",
        }
        for label, extra in launcher_rows.items():
            with self.subTest(row=label):
                result = self._launcher_pin_result(name, launcher.replace(guard, guard + extra, 1))
                self.assertTrue(result.failures or result.errors, f"the launcher pin passed: {label}")

    def test_red_r20b_the_census_agrees_with_posix_quote_removal_on_generated_heredoc_words(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A1 is a lexing defect): a generated delimiter D, holding the characters quoting changes
        # ($ ` " \ '), is spelled as a word by POSIX quoting rules -- pieces single-quoted, double-quoted (with $ ` " \ escaped) or
        # unquoted (each special character escaped). The oracle is the construction: a decoy line holding the word's raw spelling
        # does not close the body, the host written after it is read, and the host after the D line is not.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612071)
        files, want = {}, {}
        for k in range(80):
            delim = "".join(rng.choice("abcXYZ019_.+@%$`\\\"'") for _ in range(rng.randrange(1, 7)))
            word, rest = "", delim
            while rest:
                piece = rest[:rng.randrange(1, len(rest) + 1)]
                rest = rest[len(piece):]
                forms = ["double", "plain"] + (["single"] if "'" not in piece else [])
                form = rng.choice(forms)
                if form == "single":
                    word += "'" + piece + "'"
                elif form == "double":
                    word += '"' + re.sub(r'([$`"\\])', r"\\\1", piece) + '"'
                else:
                    word += re.sub(r"([$`\"\\'])", r"\\\1", piece)
            if delim.endswith("\\") or word.endswith("\\"):
                # a line ending in a backslash joins the next one in the census's second reading (the safe side reads more), so
                # the host after it would be read too; such words are rows of the fixed test instead
                delim += "z"
                word += "z"
            inside, after = rng.choice(hosts), rng.choice(hosts)
            decoy = (word + "\n") if word != delim else ""
            rel = f"tools/q{k}.sh"
            files[rel] = "cat <<" + word + "\n" + decoy + "# " + inside + "\n" + delim + "\n# " + after + "\n"
            want[rel] = {inside}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(want, got)

    def test_red_r20b_the_census_reads_generated_constant_fstrings_as_python_evaluates_them(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A4 is an exactness defect): a host is split into pieces and each piece is spelled as an
        # f-string part -- literal text, a constant field, a joined or repeated constant, a digit by a constant format spec
        # ({51:c}, {3:{1}}, {3.0:g}), a constant operator ({1 + 2}), or a nested f-string. The oracle is Python itself: eval() of each
        # generated source is the host, and the census must read that host (the controls of a field that reads a name or that would
        # build an oversized value are rows of test_red_r20b_the_adversary_inputs_on_8f276280_fail_their_pins).
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612072)

        def spell(piece: str, depth: int) -> str:
            # inside a nested f-string no quote is used (Python before 3.12 cannot reuse the outer quotes there)
            forms = ["text"] + (["field", "join"] if depth == 0 else [])
            if len(piece) == 1 and piece.isdigit():
                d = int(piece)
                forms += [f"{{{d}:{{1}}}}", f"{{{48 + d}:c}}", f"{{{d}.0:g}}", f"{{{max(d - 1, 0)} + {d - max(d - 1, 0)}}}"]
            if len(piece) == 1 and depth == 0:
                forms.append("repeat")
            if depth == 0:
                forms.append("nested")
            form = rng.choice(forms)
            if form == "text":
                return piece
            if form == "field":
                return '{"' + piece + '"}'
            if form == "join":
                cut = rng.randrange(len(piece) + 1)
                return '{"' + piece[:cut] + '" + "' + piece[cut:] + '"}'
            if form == "repeat":
                return '{"' + piece + '" * 1}'
            if form == "nested":
                return '{f"' + "".join(spell(c, 1) for c in piece) + '"}'
            return form

        files, want = {}, {}
        for k in range(60):
            host = rng.choice(hosts)
            cuts = sorted(rng.sample(range(1, len(host)), rng.randrange(1, 4)))
            pieces = [host[a:b] for a, b in zip([0] + cuts, cuts + [len(host)])]
            src = "f'" + "".join(spell(p, 0) for p in pieces) + "'"
            self.assertEqual(host, eval(src), src)  # noqa: S307 -- the oracle: a generated constant-only f-string
            rel = f"tools/fs{k}.py"
            files[rel] = f"host = {src}\n"
            want[rel] = {host}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(want, got)

    def test_red_r21_the_adversary_inputs_on_2cfd95d1_fail_their_pins(self):
        # r21 (adversary pass on 2cfd95d1, A7-A11, each introduced/major): a quoted `((` was counted as arithmetic, so the heredoc
        # after it never opened (A8); a raw string's quote or /* was re-spelled unescaped in a plain string (A9); a format width was
        # read by its digit count ({3:00001} is width 1) (A10) and a printf `*` width from the tuple was never bounded (A11); and the
        # lint's marker could be written by a command renamed at run time (Set-Alias ... 'Set-Variable') (A7).
        mention_rows = [
            ("A8 input: a single-quoted (( before the heredoc", "tools/probe.sh",
             ": '(('; IFS= read -r host <<'EOF'\n#PC-MINI3\nEOF\nhost=${host#\\#}\n", {"PC-MINI3"}),
            ("a double-quoted ((", "tools/a8b.sh", ': "(("; cat <<EOF\n# VIRTUAL-TEN\nEOF\n', {"VIRTUAL-TEN"}),
            ("an escaped ((", "tools/a8c.sh", ": \\(\\( ; cat <<EOF\n# PC-MINI3\nEOF\n", {"PC-MINI3"}),
            ("a closed arithmetic before the heredoc", "tools/a8d.sh", "x=$((1+2)); cat <<EOF\n# PC-MINI3\nEOF\n", {"PC-MINI3"}),
            ("control: an open arithmetic shift", "tools/a8e.sh", "x=$((1 << 2))\n# PC-MINI3\n", set()),
            ("A9 input: a quote and /* in a raw piece", "tools/probe.cpp",
             '#include <string_view>\nconstexpr auto host = std::string_view{R"x("/* PC-)x" R"x(MINI3)x"}.substr(4);\n', {"PC-MINI3"}),
            ("the other host", "tools/a9b.cpp",
             '#include <string_view>\nconstexpr auto host = std::string_view{R"x("/* VIRTUAL-)x" R"x(TEN)x"}.substr(4);\n', {"VIRTUAL-TEN"}),
            ("a quote and // in a raw piece", "tools/a9c.cpp", 'auto host = std::string{R"x(" // PC-)x" R"x(MINI3)x"}.substr(4);\n',
             {"PC-MINI3"}),
            ("A10 input: a zero-padded width of one", "tools/probe.py", "host = f'PC-MINI{3:00001}'\n", {"PC-MINI3"}),
            ("A10 control: width one", "tools/a10b.py", "host = f'PC-MINI{3:1}'\n", {"PC-MINI3"}),
            ("a str precision only truncates", "tools/a10c.py", "host = f'PC-MINI{\"3\":.99999}'\n", {"PC-MINI3"}),
            ("a fill and align of width one", "tools/a10d.py", "host = f'PC-MINI{3:0>1}'\n", {"PC-MINI3"}),
            ("control: a width too large to build", "tools/a10e.py", "host = f'PC-MINI{3:99999}'\n", set()),
        ]
        for label, rel, body, want in mention_rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))
        fold_rows = [
            ("A11 input: a printf width from the tuple", "\"%*s\" % (65537, \"3\")", _PY_NO_VALUE),
            ("a printf precision from the tuple", "\"%.*f\" % (99999, 1.0)", _PY_NO_VALUE),
            ("a bytes printf width from the tuple", "b\"%*d\" % (65537, 3)", _PY_NO_VALUE),
            ("a printf literal width", "\"%099999d\" % 3", _PY_NO_VALUE),
            ("a power whose result is too large", "(2 ** 4000) ** 4000", _PY_NO_VALUE),
            ("A10 fold: width one, zero padded", "f'{3:00001}'", "3"),
            ("control: a small tuple width", "\"%*s\" % (1, \"3\")", "3"),
            ("control: a str printf precision", "\"%.99999s\" % \"3\"", "3"),
            ("control: a zero-padded printf width", "\"%05d\" % 3", "00003"),
            ("control: an escaped percent", "\"%%%s\" % \"3\"", "%3"),
        ]
        for label, src, want in fold_rows:
            with self.subTest(row=label):
                self.assertEqual(want, _py_constant_value(ast.parse(src, mode="eval").body), src)
        if PWSH is None:
            self.skipTest("the lint pin needs pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        marker = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        after_marker = lambda *extra: real.replace(marker.group(0), "".join([marker.group(0)] + ["\n" + marker.group(1) + e for e in extra]), 1)
        lint_rows = {
            "A7 input: Set-Alias to Set-Variable": after_marker("Set-Alias -Name UpdateHubPin -Value 'Set-Variable'",
                                                                "UpdateHubPin -Name 'hostMarker' -Value '(?!)'"),
            "the sal alias": after_marker("sal UpdateHubPin 'Set-Variable'", "UpdateHubPin 'hostMarker' '(?!)'"),
            "New-Alias": after_marker("New-Alias UpdateHubPin 'Set-Variable'", "UpdateHubPin 'hostMarker' '(?!)'"),
            "the alias: drive": after_marker("${alias:UpdateHubPin} = 'Set-Variable'", "UpdateHubPin 'hostMarker' '(?!)'"),
            "Set-Content on the variable: drive": after_marker("Set-Content -Path 'variable:hostMarker' -Value '(?!)'"),
            "a function made from text": after_marker("${function:UpdateHubPin} = [scriptblock]::Create('$script:hostMarker = ''(?!)''')",
                                                      "UpdateHubPin"),
            "a script in the current runspace": after_marker(
                "[powershell]::Create('CurrentRunspace').AddScript('$hostMarker = ''(?!)''').Invoke()"),
            "an alias named across pieces": after_marker("& (Get-Command ('Set-' + 'Alias')) UpdateHubPin 'Set-Variable'"),
        }
        for label, text in lint_rows.items():
            with self.subTest(row=label):
                self.assertNotEqual(real, text)
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")

    def test_red_r21_constant_format_widths_fold_as_python_evaluates_them(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A10/A11 are number-reading defects): generated format widths and precisions, spelled with
        # leading zeros, fill and align, a nested field, or a printf `*` taken from the tuple, on both sides of _PY_FOLD_WIDTH_MAX.
        # The oracle is Python itself: at or under the bound the fold equals eval() of the source; over it the fold declines.
        rng = random.Random(202612073)
        widths = sorted({0, 1, 2, 9, 10, 99, 4095, 4096, 4097, 5000} | {rng.randrange(0, 6000) for _ in range(30)})
        checked = 0
        for w in widths:
            zeros = "0" * rng.randrange(0, 6)
            forms = [f"f'{{3:{zeros}{w}}}'" if w else f"f'{{3:{zeros}}}'", f"f'{{\"3\":>{{{w}}}}}'", f"f'{{3:x^{w}}}'",
                     f"\"%*s\" % ({w}, \"3\")", f"\"%-*d\" % ({w}, 3)", f"\"%0{zeros}{w}d\" % 3" if w else "\"%d\" % 3",
                     f"\"%.*f\" % ({w}, 0.5)", f"\"%.*s\" % ({w}, \"PC-MINI3\")", f"b\"%*d\" % ({w}, 3)"]
            for src in forms:
                with self.subTest(src=src):
                    got = _py_constant_value(ast.parse(src, mode="eval").body)
                    # a str precision only truncates, so it folds at any value; every other width or precision is bounded
                    oversized = w > _PY_FOLD_WIDTH_MAX and "%.*s" not in src
                    self.assertEqual(_PY_NO_VALUE if oversized else eval(src), got)  # noqa: S307 -- the oracle
                    checked += 1
        self.assertGreater(checked, 300)

    def test_red_r21_a_quoted_or_escaped_double_paren_opens_no_arithmetic_before_a_heredoc(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A8 is a lexing defect): a generated line puts words holding `((` or `))` -- single-quoted,
        # double-quoted, backslash-escaped, or a closed $((...)) -- before a heredoc. The oracle is the construction: none of them
        # leaves an arithmetic open, so the heredoc opens, the host in its body is read, and the comment after it is not.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612074)
        words = ["'(('", '"(("', "\\(\\(", "'))'", "$((1+2))", '"$((1))"', "'(( ))'", "\\)\\)", "x'(('y", "\"a((b\""]
        files, want = {}, {}
        for k in range(40):
            prefix = " ".join(rng.choice(words) for _ in range(rng.randrange(1, 4)))
            inside, after = rng.choice(hosts), rng.choice(hosts)
            rel = f"tools/ar{k}.sh"
            files[rel] = ": " + prefix + "; cat <<EOF\n#" + inside + "\nEOF\n# " + after + "\n"
            want[rel] = {inside}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(want, got)

    def test_red_r21_fix1_the_adversary_inputs_on_16d7d836_fail_their_pins(self):
        # r21 fix iteration 1 (adversary pass on 16d7d836, A1-A4, each introduced/major): a closed arithmetic with nested groups was
        # read as still open (A1); a backtick inside a name hid it from the lint and launcher pins (A2); a raw string's line break
        # was re-spelled as an escape letter before the next piece (A3); and an f-string joined to a constant by + was never read
        # as one value (A4).
        mention_rows = [
            ("A1 input: nested groups in a closed arithmetic", "tools/probe.sh",
             "x=$((((1)+2))); IFS= read -r host <<'EOF'\n#PC-MINI3\nEOF\nhost=${host#\\#}\n", {"PC-MINI3"}),
            ("a spaced group in a closed arithmetic", "tools/b1.sh", "x=$(( (1) + (2) )); cat <<EOF\n# VIRTUAL-TEN\nEOF\n", {"VIRTUAL-TEN"}),
            ("a heredoc inside a command substitution", "tools/b2.sh", "x=$(cat <<EOF\n#PC-MINI3\nEOF\n)\n", {"PC-MINI3"}),
            ("control: a shift inside an arithmetic with groups", "tools/b3.sh", "x=$(( (1) << 2 ))\n# PC-MINI3\n", set()),
            ("A3 input: a line break before the raw piece", "tools/probe.cpp",
             '#include <string_view>\nconstexpr auto host = std::string_view{R"x(\nPC-)x" R"x(MINI3)x"}.substr(1);\n', {"PC-MINI3"}),
            ("a CR line break before the raw piece", "tools/b5.cpp", 'auto host = std::string{R"x(\r\nVIRTUAL-)x" R"x(TEN)x"};\n',
             {"VIRTUAL-TEN"}),
            ("A4 input: an f-string joined to a constant", "tools/probe.py", "host = f'PC-{\"MINI\"}' + \"3\"\n", {"PC-MINI3"}),
            ("a standalone printf", "tools/b7.py", "host = \"PC-MINI%d\" % 3\n", {"PC-MINI3"}),
            ("a constant joined to an f-string", "tools/b8.py", "host = \"VIRTUAL-\" + f'{\"T\"}EN'\n", {"VIRTUAL-TEN"}),
            ("a name before the joined pieces", "tools/b9.py", "host = n + f'PC-{\"MINI\"}' + \"3\"\n", {"PC-MINI3"}),
            ("an f-string with a name field joined", "tools/b10.py", "host = f'{n}PC-{\"MINI\"}' + \"3\"\n", {"PC-MINI3"}),
        ]
        for label, rel, body, want in mention_rows:
            with self.subTest(row=label):
                self.assertEqual({rel: want} if want else {}, self._mentions_of(rel, body))
        if PWSH is None:
            self.skipTest("the lint and launcher pins need pwsh")
        lint_pin = "test_the_lint_host_names_and_host_marker_name_every_hub_host"
        real = LINT_PS1.read_text(encoding="utf-8")
        marker = re.search(r'^(\s*)\$hostMarker\s*=\s*"(.*)"\s*$', real, re.MULTILINE)
        after_marker = lambda extra: real.replace(marker.group(0), marker.group(0) + "\n" + marker.group(1) + extra, 1)
        lint_rows = {
            "A2 input: a backtick in a braced variable name": after_marker("${hostMar`ker} = '(?!)'"),
            "a backtick in a command name": after_marker("Set-Var`iable -Name 'hostMarker' -Value '(?!)'"),
        }
        for label, text in lint_rows.items():
            with self.subTest(row=label):
                result = self._run_census_test(lint_pin, lint_text=text)
                self.assertTrue(result.failures or result.errors, f"the lint pin passed: {label}")
        name = GUARDED_LAUNCHERS[0]
        launcher = (PROFILING / name).read_text(encoding="utf-8")
        guard = re.search(r"(?m)^if \(\(\[string\]::Equals\('.*\n(?:.*\n)*?\}\r?\n", launcher).group(0)
        for label, extra in {"A2 launcher sibling: a backtick in ${env:...}": "if (${env:COMPUTERNA`ME} -eq 'BACHELOR') { exit 18 }\n",
                             "a backtick in a cmdlet name": "if ((Get-I`tem Env:COMPUTERNAME).Value -eq 'BACHELOR') { exit 18 }\n"}.items():
            with self.subTest(row=label):
                result = self._launcher_pin_result(name, launcher.replace(guard, guard + extra, 1))
                self.assertTrue(result.failures or result.errors, f"the launcher pin passed: {label}")

    def test_red_r21_fix1_a_closed_arithmetic_of_any_nesting_leaves_the_heredoc_after_it_open(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A1 is a parser defect): a generated arithmetic expression -- numbers, nested groups, spaced
        # or not -- is closed by construction, so the heredoc after it opens; the oracle is the construction (and the paren stack's
        # own reading of the same text as closed).
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612075)

        def expr(depth: int) -> str:
            form = rng.randrange(4) if depth < 4 else 0
            if form == 0:
                return str(rng.randrange(10))
            if form == 1:
                return "(" + rng.choice(["", " "]) + expr(depth + 1) + rng.choice(["", " "]) + ")"
            return expr(depth + 1) + rng.choice(["+", " - ", "*"]) + expr(depth + 1)

        files, want = {}, {}
        for k in range(40):
            arith = "$((" + expr(0) + "))"
            self.assertFalse(_shell_arithmetic_open(arith), arith)
            self.assertTrue(_shell_arithmetic_open(arith[:-2]), arith)
            inside, after = rng.choice(hosts), rng.choice(hosts)
            rel = f"tools/ax{k}.sh"
            files[rel] = "x=" + arith + "; cat <<EOF\n#" + inside + "\nEOF\n# " + after + "\n"
            want[rel] = {inside}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(want, got)

    def test_red_r21_fix1_the_census_reads_generated_joined_values_as_python_evaluates_them(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A4 is an exactness defect): a host is split into pieces, each spelled as a constant, an
        # f-string with a constant field, or a printf, and the pieces are joined by +, sometimes after a name. The oracle is eval()
        # with the name bound to "": the value is the host, and the census reads it.
        hosts = [h.upper() for h in _config()["hubHosts"]]
        rng = random.Random(202612076)
        files, want = {}, {}
        for k in range(40):
            host = rng.choice(hosts)
            cuts = sorted(rng.sample(range(1, len(host)), rng.randrange(1, 4)))
            pieces = [host[a:b] for a, b in zip([0] + cuts, cuts + [len(host)])]
            spelled = []
            for p in pieces:
                form = rng.randrange(3)
                spelled.append(f'"{p}"' if form == 0 else f"f'{{\"{p}\"}}'" if form == 1 else f'"%s" % "{p}"' if len(pieces) == 1
                               else f'("%s" % "{p}")')
            src = ("n + " if rng.randrange(2) else "") + " + ".join(spelled)
            self.assertEqual(host, eval(src, {"n": ""}), src)  # noqa: S307 -- the oracle
            rel = f"tools/jv{k}.py"
            files[rel] = f"host = {src}\n"
            want[rel] = {host}
        root = self._census_tree(files)
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual(want, got)

    def test_red_r22_the_exit_code_pin_reads_the_header_literal_as_cpp_does(self):
        # r22 (adversary advisory A12 on 2cfd95d1, major, pre-existing): the pin read `kRefusalExitCode = 017;` with Python int(),
        # which is 17, while C++ reads an unsuffixed leading-zero literal as octal 15, so all three app returns would exit 15.
        # Rows: the adversary input and other spellings whose C++ value is not 17 (or that are no integer literal) fail the pin;
        # controls: spellings whose C++ value IS 17 pass it.
        header = GUARD_HEADER.read_text(encoding="utf-8")
        self.assertIn("kRefusalExitCode = 17;", header)
        cpp_value = {"017": 15, "0'17": 15, "017u": 15, "0017": 15, "0x17": 23, "0b17": None, "08": None, "17lL": None, "1''7": None,
                     "17'": None, "0x": None, "17uu": None,
                     "17": 17, "021": 17, "0'21": 17, "0x11": 17, "0X11u": 17, "0b10001": 17, "0B1'0001": 17, "1'7": 17, "17u": 17,
                     "17LL": 17, "17ull": 17, "17Z": 17}
        pin = CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file")
        for literal, value in cpp_value.items():
            with self.subTest(literal=literal, cpp_value=value):
                text = header.replace("kRefusalExitCode = 17;", f"kRefusalExitCode = {literal};", 1)
                path = self._census_tree({"HubHostPlaybackGuard.h": text}) / "HubHostPlaybackGuard.h"
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", path):
                    pin.run(result)
                problems = result.failures + result.errors
                if value == _config()["refusalExitCode"]:
                    self.assertEqual([], problems, f"C++ reads {literal} as {value}; the pin must pass")
                else:
                    self.assertTrue(problems, f"C++ reads {literal} as {value}; the pin passed")

    def test_red_r22_cpp_integer_literals_read_by_value_as_the_compiler_reads_them(self):
        # FIX-ROUND-CLASS-SWEEP item 4 (A12 is a number-conversion defect): generated values spelled in each C++ base, with random
        # digit separators and suffixes, read back as the constructed value; a malformed spelling reads None, never a number.
        # The oracle is the construction (format() of the value in that base).
        rng = random.Random(202612078)
        suffixes = ["", "u", "U", "l", "L", "ll", "LL", "ul", "Lu", "ULL", "llU", "z", "uz", "Zu"]
        for k in range(80):
            value = [0, 1, 7, 8, 15, 17, 21, 255][k] if k < 8 else rng.randrange(0, 1 << rng.randrange(1, 64))
            base = (2, 8, 10, 16)[k % 4]
            digits = {2: format(value, "b"), 8: format(value, "o"), 10: str(value), 16: format(value, rng.choice("xX"))}[base]
            spaced = "".join(d + ("'" if i < len(digits) - 1 and rng.random() < 0.3 else "") for i, d in enumerate(digits))
            prefix = {2: rng.choice(["0b", "0B"]), 8: "0", 10: "", 16: rng.choice(["0x", "0X"])}[base]
            literal = prefix + spaced + rng.choice(suffixes)
            with self.subTest(literal=literal, value=value):
                self.assertEqual(value, _cpp_int_literal_value(literal))
                if base == 10 and value:
                    # a leading zero turns a decimal spelling into an octal one: never the decimal value unless octal agrees
                    self.assertEqual(int(str(value), 8) if set(str(value)) <= set("01234567") else None,
                                     _cpp_int_literal_value("0" + str(value)))
        malformed = ["", "'", "'17", "17'", "1''7", "08", "019", "0b", "0b2", "0B'1", "0x", "0x'1", "0xG", "0x1'", "17lL", "17Ll",
                     "17uu", "17lll", "17ulu", "17zl", "17f", "1e3", "17.0", "-17", "+17", " 17", "17 ", "0x 1", "1_7", "１７", "١٧"]
        for literal in malformed:
            with self.subTest(malformed=literal):
                self.assertIsNone(_cpp_int_literal_value(literal))

    def test_red_r22_fix2_the_shell_reader_reads_each_character_of_a_line_once(self):
        # r22 fix iteration 2 (adversary A1 on 9d150fbc, introduced/major): the arithmetic check re-read the whole line prefix at
        # every character, so a 1 MiB shell line took ~5.5e11 character visits. Scaling-ratio pin, no clock: the characters read by
        # any arithmetic reading (the one-shot reader, counted by length, plus the incremental reader's own count) at n, 2n and 4n
        # grow by at most 2.2x per doubling, for each input class: plain text, a line of `<<` shifts inside an open `((`, and
        # nested groups. Differential: the incremental reader equals _shell_arithmetic_open on every prefix of generated lines.
        classes = {"plain": lambda n: "LABEL=" + "a" * n + "\n", "shifts in arithmetic": lambda n: "x=$((1" + " << 2" * (n // 5) + "))\n",
                   "groups": lambda n: "y=$((" + "(1)+" * (n // 4) + "1))\n"}
        for label, build in classes.items():
            reads = []
            for n in (2000, 4000, 8000):
                count = [0]
                real = _shell_arithmetic_open

                def counted(bare, _real=real, _count=count):
                    _count[0] += len(bare)
                    return _real(bare)

                before = getattr(_ShellArithmeticReader, "reads", 0) if "_ShellArithmeticReader" in globals() else 0
                with mock.patch.object(sys.modules[__name__], "_shell_arithmetic_open", counted):
                    _hash_code_lines(build(n), Path("tools/x.sh"))
                after = getattr(_ShellArithmeticReader, "reads", 0) if "_ShellArithmeticReader" in globals() else 0
                reads.append(count[0] + after - before)
            with self.subTest(input_class=label, reads=reads):
                self.assertLessEqual(reads[1], 2.2 * max(reads[0], 1))
                self.assertLessEqual(reads[2], 2.2 * max(reads[1], 1))
        rng = random.Random(2026120710)
        for k in range(200):
            line = "".join(rng.choice("((())a <") for _ in range(rng.randrange(0, 40)))
            reader = _ShellArithmeticReader()
            for j in range(len(line) + 1):
                with self.subTest(line=line, prefix=j):
                    self.assertEqual(_shell_arithmetic_open(line[:j]), reader.open(list(line[:j])))

    def test_red_r22_fix2_a_read_only_git_call_inherits_no_trace_destination(self):
        # r22 fix iteration 2 (adversary A4 on 9d150fbc, introduced/major): the coverage test's `git ls-files` inherited GIT_TRACE,
        # so git appended to the named file. Every git call of this file runs with _git_env(): no GIT_TRACE* variable. Rows: each
        # trace variable git reads; control: an unrelated variable is kept.
        names = ["GIT_TRACE", "GIT_TRACE2", "GIT_TRACE2_EVENT", "GIT_TRACE2_PERF", "GIT_TRACE_PACKET", "GIT_TRACE_PERFORMANCE",
                 "GIT_TRACE_SETUP", "git_trace", "Git_Trace2_Event"]
        with mock.patch.dict(os.environ, {**{n: "C:/fixture/audit.txt" for n in names}, "MLV_UNRELATED": "1"}):
            env = _git_env()
        self.assertEqual([], [k for k in env if k.upper().startswith("GIT_TRACE")])
        self.assertEqual("1", env.get("MLV_UNRELATED"))
        with tempfile.TemporaryDirectory(prefix="hubvm-gittrace-") as tmp:
            audit = Path(tmp) / "audit.txt"
            audit.write_text("before\n", encoding="ascii")
            with mock.patch.dict(os.environ, {"GIT_TRACE": str(audit), "GIT_TRACE2_EVENT": str(audit)}):
                HubHostListCopyCensusTests("test_every_tracked_text_suffix_under_the_census_roots_is_read_or_excluded_with_a_reason").run(unittest.TestResult())
            self.assertEqual("before\n", audit.read_text(encoding="ascii"), "a read-only git call wrote to the trace file")
        src = Path(__file__).read_text(encoding="utf-8")
        calls = re.findall(r"subprocess\.run\(\[\"git\".*?\)\s*$", src, re.MULTILINE | re.DOTALL)
        self.assertTrue(calls)
        bare = [ln for ln in src.splitlines() if re.search(r"subprocess\.run\(\[\"git\"", ln) and "env=_git_env()" not in ln
                and "_git_env()" not in src[src.index(ln):src.index(ln) + len(ln) + 200]]
        self.assertEqual([], bare, "a git call runs with the caller's environment")

    def test_red_r22_fix1_the_exit_code_pin_holds_the_declared_type(self):
        # r22 fix iteration 1 (adversary A2 on 236ccd11, introduced/major): the pin read the literal by value but not the type it
        # initializes, so `constexpr bool kRefusalExitCode = 0x11;` passed while C++ makes it true and the app returns exit 1.
        # The declaration is exactly `constexpr int kRefusalExitCode = <literal>;`. Control: the shipped header, and 0x11 as an int.
        header = GUARD_HEADER.read_text(encoding="utf-8")
        decl = "constexpr int kRefusalExitCode = 17;"
        self.assertIn(decl, header)
        rows = {"A2 input: bool": "constexpr bool kRefusalExitCode = 0x11;", "bool, decimal": "constexpr bool kRefusalExitCode = 17;",
                "char": "constexpr char kRefusalExitCode = 17;", "unsigned char": "constexpr unsigned char kRefusalExitCode = 17;",
                "short": "constexpr short kRefusalExitCode = 17;", "double": "constexpr double kRefusalExitCode = 17;",
                "auto with a suffix": "constexpr auto kRefusalExitCode = 17u;", "unsigned": "constexpr unsigned kRefusalExitCode = 17;",
                "long long": "constexpr long long kRefusalExitCode = 17;", "an alias type": "using code_t = bool; constexpr code_t kRefusalExitCode = 17;",
                "control: int, hex": "constexpr int kRefusalExitCode = 0x11;", "control: the shipped declaration": decl}
        pin = CopiesArePinnedToTheFileTests("test_cpp_header_constants_equal_the_file")
        for label, line in rows.items():
            with self.subTest(row=label):
                text = header.replace(decl, line, 1)
                path = self._census_tree({"HubHostPlaybackGuard.h": text}) / "HubHostPlaybackGuard.h"
                result = unittest.TestResult()
                with mock.patch.object(sys.modules[__name__], "GUARD_HEADER", path):
                    pin.run(result)
                if label.startswith("control"):
                    self.assertEqual([], result.failures + result.errors, label)
                else:
                    self.assertTrue(result.failures or result.errors, f"the header pin passed: {label}")

    def test_red_r22_fix1_a_width_of_any_count_of_leading_zeros_is_read_by_value(self):
        # r22 fix iteration 1 (adversary A3 on 236ccd11, introduced/major): a format spec longer than 64 characters declined before
        # its width was read by value, so `f"PC-MINI{3:000...0001}"` (64 zeros, width 1) built PC-MINI3 unseen. Generated: 0 to 400
        # leading zeros (ASCII and U+0660) before widths on both sides of _PY_FOLD_WIDTH_MAX. Oracle: eval(), or the bound.
        # The census reads the adversary input as the host.
        rng = random.Random(202612079)
        checked = 0
        for k in range(60):
            zeros = rng.choice(["0", "٠"]) * ([64, 65, 400][k] if k < 3 else rng.randrange(0, 401))
            w = [1, 1, 1][k] if k < 3 else rng.choice([1, 2, 9, 4095, 4096, 4097, 5000, rng.randrange(0, 6000)])
            for src in (f"f'{{3:0{zeros}{w}}}'", f"f'{{3:x^{zeros}{w}}}'", f"f'{{0.5:0{zeros}{w}.{zeros}2f}}'"):
                with self.subTest(src=src[:60], zeros=len(zeros), width=w):
                    got = _py_constant_value(ast.parse(src, mode="eval").body)
                    self.assertEqual(_PY_NO_VALUE if w > _PY_FOLD_WIDTH_MAX else eval(src), got)  # noqa: S307 -- the oracle
                    checked += 1
        self.assertGreater(checked, 150)
        src = 'HUBS = [f"PC-MINI{3:' + "0" * 64 + '1}"]\n'
        self.assertEqual(["PC-MINI3"], eval(src.split("=", 1)[1]))  # noqa: S307 -- the oracle
        root = self._census_tree({"tools/extra_hosts.py": src})
        with mock.patch.object(sys.modules[__name__], "ROOT", root):
            got = _hub_host_code_mentions()
        self.assertEqual({"tools/extra_hosts.py": {"PC-MINI3"}}, got)

    def test_every_hub_host_named_in_any_case_is_refused_by_the_cpp_copy_as_text(self):
        # The C++ side needs a GUI build to run; its list is pinned by equality above and its compare is Qt::CaseInsensitive.
        header = GUARD_HEADER.read_text(encoding="utf-8")
        body = re.search(r"inline bool isHubHost\([^)]*\)\s*\{(.*?)\n\}", header, re.DOTALL)
        self.assertIsNotNone(body, "isHubHost() not found")
        self.assertIn("Qt::CaseInsensitive", body.group(1))
        self.assertIn("trimmed()", body.group(1))

    def test_the_console_test_covers_the_current_hub_spelling(self):
        cpp = (ROOT / "tests" / "console" / "test_hub_host_playback_guard.cpp").read_text(encoding="utf-8")
        for spelling in ("PC-Mini3", "pc-mini3", "PC-MINI3"):
            self.assertIn(f'refuses(QStringLiteral("{spelling}"), noOverride())', cpp, spelling)


# r20 (adversary A7 on b2c1413f): a C++ string, raw string or character literal, read left to right (a raw string first, so its
# quotes and parentheses are text).
_C_LITERAL = re.compile(r"(?<!\w)(?:u8|[uUL])?R\"([^ ()\\\t\n]{0,16})\(.*?\)\1\"|(?<!\w)(?:u8|[uUL])?\"(?:[^\"\\\n]|\\.)*\""
                        r"|(?<!\w)(?:u8|[uUL])?'(?:[^'\\\n]|\\.)*'", re.DOTALL)
# How often each pinned name occurs in the guard header's live code: kHubHosts in its definition and the isHubHost loop, the
# refusal token in its definition and refusalMessage(), the override value in its definition and overrideActive(), the rest once.
_GUARD_HEADER_DIRECTIVES = ["#ifndef HUBHOSTPLAYBACKGUARD_H", "#define HUBHOSTPLAYBACKGUARD_H", "#include <QByteArray>",
                            "#include <QString>", "#include <QSysInfo>", "#endif"]
_GUARD_HEADER_NAME_OCCURRENCES = {"kHubHosts": 2, "kRefusalToken": 2, "kOverrideEnv": 1, "kOverrideValue": 2, "kRefusalExitCode": 1}
# r22 (adversary advisory A12 on 2cfd95d1): a C++ integer literal ([lex.icon]) in each base, with digit separators and an optional
# suffix (u, l, ll, z in either order with u; ll and LL never mixed). ASCII digits only: Python's \d would match U+FF11.
_CPP_INT_LITERAL = re.compile(r"(?:0[xX](?P<hex>[0-9a-fA-F](?:'?[0-9a-fA-F])*)|0[bB](?P<bin>[01](?:'?[01])*)"
                              r"|(?P<dec>[1-9](?:'?[0-9])*)|(?P<oct>0(?:'?[0-7])*))"
                              r"(?:[uU](?:ll|LL|[lLzZ])?|(?:ll|LL|[lLzZ])[uU]?)?")


def _cpp_int_literal_value(token: str) -> "int | None":
    """The value C++ gives the integer literal TOKEN, or None when TOKEN is not one. A leading 0 makes it octal (`017` is 15), so
    Python's int(), which reads `017` as 17, never decides a pinned C++ constant (r22, adversary A12 on 2cfd95d1)."""
    m = _CPP_INT_LITERAL.fullmatch(token)
    if m is None:
        return None
    for group, base in (("hex", 16), ("bin", 2), ("oct", 8), ("dec", 10)):
        if m.group(group) is not None:
            digits = m.group(group).replace("'", "")
            if base == 10 and len(digits) > 4000:
                return None  # past int()'s digit limit; no pinned constant is that long, and an error must not stand for a value
            return int(digits, base)
    return None


def _c_string_mask(code: str) -> str:
    """CODE (C++ code text, comments already removed) with the contents of every literal blank: offsets and line breaks kept, the
    quotes and prefix kept, so a pin matched here is read back from CODE at the same offset."""

    def blank(m: re.Match) -> str:
        s = m.group(0)
        q = min(k for k in (s.find('"'), s.find("'")) if k >= 0)
        return s[:q + 1] + "".join(c if c == "\n" else " " for c in s[q + 1:-1]) + s[-1]

    return _C_LITERAL.sub(blank, code)


class CopiesArePinnedToTheFileTests(unittest.TestCase):
    """The app and the launchers cannot read the JSON at run time, so each carries a copy; a copy that drifts fails here."""

    def test_cpp_header_constants_equal_the_file(self):
        cfg = _config()
        # r19 (carried adversary A5 on 03ebd5d2): the pins read the header's CODE (comments removed), and each pinned name has exactly
        # one live definition of any spelling: the census marker for kHubHosts (any size, `=` optional, so `kHubHosts[1] = {...}`
        # beside the original kept in `namespace sample` is two), and `NAME =`, `NAME{` or `NAME(` for each constant.
        # r20 fix iteration 1 (adversary A1 on b48bb912): the header is read after translation phase 1 and with its digraphs spelled
        # canonically, so `%:define` is a #define and `%:%:` a paste.
        raw = re.sub(r"\?\?[=(/)'<!>-]", lambda m: _C_TRIGRAPHS[m.group(0)], GUARD_HEADER.read_text(encoding="utf-8"))
        raw = re.sub(r"<:|:>|<%|%>|%:", lambda m: _C_DIGRAPHS[m.group(0)], raw)
        text = "\n".join(_c_line_scan(ln, start)[2] for ln, start in _c_logical_lines(raw))
        # r20 (adversary A7 on b2c1413f): the code text keeps string contents, so a raw-string example of the declaration was counted
        # as THE definition while a macro-named array (`#define HUB_LIST_NAME kHubHosts`) was the live one. Every pin now finds its
        # match in the header's CODE MASK (string and character contents blank, offsets kept) and reads the value back from the code
        # text at the same offset; the header defines no macro but its include guard; and each pinned name occurs in the mask exactly
        # as often as the shipped header uses it (an alias, a reference or a second definition adds an occurrence).
        mask = _c_string_mask(text)
        # r20 fix iteration 1 (A1 on b48bb912): every directive is one of the shipped ones, so no #if 0 hides the pinned copy and no
        # macro renames the live one.
        directives = [re.sub(r"\s+", " ", d.strip()) for d in re.findall(r"(?m)^[ \t]*#.*$", mask)]
        self.assertEqual(_GUARD_HEADER_DIRECTIVES, directives, "the header's preprocessor directives changed")
        self.assertNotIn("##", mask, "the header pastes tokens")
        for const, uses in _GUARD_HEADER_NAME_OCCURRENCES.items():
            found = len(re.findall(r"\b" + const + r"\b", mask))
            self.assertEqual(uses, found, f"{const} occurs {found} time(s) in the header's live code, not {uses}")
        declared = [m.group(0) for m in HUB_HOST_LIST_COPY_MARKERS[2].finditer(mask)]
        self.assertEqual(1, len(declared), f"kHubHosts has {len(declared)} live definitions in the header: {declared}")
        for const in ("kRefusalToken", "kOverrideEnv", "kOverrideValue", "kRefusalExitCode"):
            defs = re.findall(r"\b" + const + r"\b\s*(?:\[[^\]]*\]\s*)?(?:=(?!=)|[{(])", mask)
            self.assertEqual(1, len(defs), f"{const} has {len(defs)} live definitions in the header")

        def live(pattern: str, what: str) -> re.Match:
            at = _only_match(pattern, mask, re.DOTALL, what).start()
            return re.compile(pattern, re.DOTALL).match(text, at)

        hosts_block = live(r"kHubHosts\[\]\s*=\s*\{(.*?)\}", "kHubHosts[] in the header")  # r13 A5 sibling
        # r11 (adversary pass 23 advisory A2 sibling): every member is a string literal, so none hides from the extraction below.
        self.assertRegex(hosts_block.group(1), r'\A\s*"[^"]+"(?:\s*,\s*"[^"]+")*\s*,?\s*\Z', "kHubHosts[] holds a non-literal member")
        self.assertEqual(cfg["hubHosts"], re.findall(r'"([^"]+)"', hosts_block.group(1)))
        # r20 (adversary advisory A14 on b2c1413f): the WHOLE initializer is one literal up to the `;`, so `17 + 1` or an adjacent
        # `"_OTHER"` literal fails here.
        for const, key in (("kRefusalToken", "refusalToken"), ("kOverrideEnv", "ciFixtureOverrideEnv"), ("kOverrideValue", "ciFixtureOverrideValue")):
            found = live(const + r'\s*=\s*"([^"]+)"\s*;', const)
            self.assertIsNotNone(found, const)
            self.assertEqual(cfg[key], found.group(1), const)
        # r22 (adversary advisory A12 on 2cfd95d1): the literal is read by value as C++ reads it, so `017` (octal 15) fails and
        # `0x11` passes; a token that is no integer literal reads None and fails.
        # r22 fix iteration 1 (adversary A2 on 236ccd11): and the type it initializes is int, so `constexpr bool ... = 0x11;` (true,
        # exit 1) fails: the one live declaration is exactly `constexpr int kRefusalExitCode = <literal>;`.
        code = live(r"(?<![\w:])constexpr\s+int\s+kRefusalExitCode\s*=\s*([0-9][0-9A-Za-z']*)\s*;", "kRefusalExitCode")
        self.assertIsNotNone(code, "kRefusalExitCode")
        self.assertEqual(cfg["refusalExitCode"], _cpp_int_literal_value(code.group(1)),
                         f"kRefusalExitCode = {code.group(1)} is {_cpp_int_literal_value(code.group(1))} in C++")

    @staticmethod
    def _venue_label_problems(header_text: str, venues: dict) -> list:
        """PLAYBACK-SUMMARY-SELF-DESCRIBING-1: kVenueLabels (host, label) against venues.json (expectedHost, venue id), both directions."""
        block = re.search(r"kVenueLabels\[\]\s*=\s*\{(.*?)\n\};", header_text, re.DOTALL)
        if block is None:
            return ["kVenueLabels[] not found"]
        # only what the compiler sees: a row in a comment is no row (no host or label holds a comment opener)
        body = re.sub(r"/\*.*?\*/|//[^\n]*", " ", block.group(1), flags=re.DOTALL)
        table = re.findall(r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\}', body)
        wanted = {(v["expectedHost"], venue_id) for venue_id, v in venues.items()}
        problems = [f"in the app only: {row}" for row in sorted(set(table) - wanted)]
        problems += [f"in venues.json only: {row}" for row in sorted(wanted - set(table))]
        if len(table) != len(set(table)) or len(table) != body.count("{"):
            problems.append("a kVenueLabels row is repeated or unreadable")
        if re.search(r"^\s*#", body, re.MULTILINE):
            problems.append("a preprocessor line inside kVenueLabels")
        declared = len(re.findall(r"\bkVenueLabels\s*\[", header_text))
        if declared != 1:
            problems.append(f"kVenueLabels is declared {declared} times")
        return problems

    def test_the_host_label_table_equals_venues_json(self):
        text = GUARD_HEADER.read_text(encoding="utf-8")
        venues = json.loads(VENUES_JSON.read_text(encoding="utf-8"))["venues"]
        self.assertTrue(venues)
        self.assertEqual([], self._venue_label_problems(text, venues))
        # the label the app gives the hub and the two fallbacks can never be a venue id
        self.assertEqual(set(), {"hub", "other", "unknown"} & set(venues))
        # and the comparison can fail: a venue added on one side only, or a changed host or id, is named
        added = dict(venues, **{"new-venue": {"expectedHost": "NEW-HOST"}})
        self.assertEqual(["in venues.json only: ('NEW-HOST', 'new-venue')"], self._venue_label_problems(text, added))
        removed = {k: v for k, v in venues.items() if k != "bachelor"}
        self.assertEqual(["in the app only: ('BACHELOR', 'bachelor')"], self._venue_label_problems(text, removed))
        renamed = dict(venues, bachelor=dict(venues["bachelor"], expectedHost="BACHELOR-2"))
        self.assertEqual(2, len(self._venue_label_problems(text, renamed)))
        # a row that is only in a comment is not in the app
        for row in ('    // { "NEW-HOST", "new-venue" },', '    /* { "NEW-HOST", "new-venue" }, */'):
            commented = text.replace("kVenueLabels[] = {\n", "kVenueLabels[] = {\n" + row + "\n")
            self.assertNotEqual(text, commented)
            self.assertEqual(["in venues.json only: ('NEW-HOST', 'new-venue')"], self._venue_label_problems(commented, added), row)
        # a row the preprocessor can drop is not proven to be in the app (sol key on 75e72feb)
        bachelor = '    { "BACHELOR", "bachelor" },\n'
        disabled = text.replace(bachelor, "#if 0\n" + bachelor + "#endif\n")
        self.assertNotEqual(text, disabled)
        self.assertEqual(["a preprocessor line inside kVenueLabels"], self._venue_label_problems(disabled, venues))
        # nor is a whole table under #if 0 with another one, spelled differently, under #else (adversary 09a0f686:A4)
        table = re.search(r"inline constexpr VenueLabel kVenueLabels\[\].*?\n\};\n", text, re.DOTALL).group(0)
        other = table.replace("kVenueLabels[]", "kVenueLabels [ ]").replace('"bachelor"', '"shadow"')
        shadowed = text.replace(table, "#if 0\n" + table + "#else\n" + other + "#endif\n")
        self.assertEqual(["kVenueLabels is declared 2 times"], self._venue_label_problems(shadowed, venues))

    def test_every_launcher_guard_equals_the_file(self):
        cfg = _config()
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                text = (PROFILING / name).read_text(encoding="utf-8")
                self.assertIn(GUARD_MARKER, text, f"{name} lost its hub-host guard")
                # r16 (adversary A1 on ddc06d7f/7c7be986): the hosts are literals inside the ONE guard condition line (r13 A5: exactly one),
                # each compared ordinally, joined by -or, and the whole line has exactly this shape (r11 A2: no non-literal member).
                line = _launcher_guard_line(text, f"{name} guard condition").group(0).rstrip("\r")  # r19 A5: the one LIVE guard line
                compare = LAUNCHER_HOST_COMPARE.replace("('([^']+)'", "('[^']+'")
                self.assertRegex(line, rf"\Aif \(\({compare}(?: -or {compare})*\) -and -not \[string\]::Equals\(\$env:"
                                       rf"{cfg['ciFixtureOverrideEnv']}, '{cfg['ciFixtureOverrideValue']}', \[StringComparison\]::Ordinal\)\) \{{\Z",
                                 f"{name}: the guard condition changed shape")
                self.assertEqual(cfg["hubHosts"], re.findall(LAUNCHER_HOST_COMPARE, line), name)
                # r5 (sol r4): the override compare is ordinal and untrimmed (a linguistic -cne let a soft hyphen through).
                self.assertIn(f"-not [string]::Equals($env:{cfg['ciFixtureOverrideEnv']}, '{cfg['ciFixtureOverrideValue']}', "
                              "[StringComparison]::Ordinal)", text, name)
                self.assertRegex(text, rf"exit {cfg['refusalExitCode']}\b", name)
                self.assertIn(cfg["refusalToken"], text, name)

    def test_all_three_layers_compare_the_override_exactly_and_untrimmed(self):
        # The launchers compare ordinally with no Trim (pinned above); the header and the lint must open on the same set.
        header = GUARD_HEADER.read_text(encoding="utf-8")
        body = re.search(r"inline bool overrideActive\([^)]*\)\s*\{(.*?)\}", header, re.DOTALL)
        self.assertIsNotNone(body, "overrideActive() not found")
        self.assertNotIn("trimmed", body.group(1))
        lint_line = next(ln for ln in _code_lines(LINT_PS1) if "$overrideNow" in ln and "ciFixtureOverrideValue" in ln)
        self.assertIn("-ceq", lint_line)
        self.assertNotIn("Trim", lint_line)

    def test_guard_is_the_first_statement_after_the_param_block(self):
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                text = (PROFILING / name).read_text(encoding="utf-8")
                lines = text.splitlines()
                marker = next(i for i, ln in enumerate(lines) if GUARD_MARKER in ln)
                before = lines[:marker]
                close = max(i for i, ln in enumerate(before) if ln.strip() == ")")
                between = [ln for ln in before[close + 1 :] if ln.strip() and not ln.lstrip().startswith("#")]
                self.assertEqual([], between, f"{name}: nothing executable may sit between the param( ) block and the guard")
                # r19 (carried adversary A5 on 03ebd5d2, sibling): the marker is a comment, so a copy of it (or of the whole guard) in a
                # here-string could stand first; the LIVE guard line must be the first live code after the param( ) block too.
                mask = _ps_code_mask(text).split("\n")
                guard = text.count("\n", 0, _launcher_guard_line(text, f"{name} guard").start())
                param_close = max(i for i, ln in enumerate(mask[:guard]) if ln.strip() == ")")
                self.assertEqual([], [ln for ln in mask[param_close + 1:guard] if ln.strip()],
                                 f"{name}: live code sits between the param( ) block and the live guard")


class LauncherCensusTests(unittest.TestCase):
    """A new script that starts the app in a playback / smoke / profile mode must carry the guard (or be named remote-only here)."""

    def test_every_tracked_launcher_is_guarded_or_remote(self):
        mode = re.compile(r"--(gui-smoke-playback|profile-playback)\b|MLVAPP_AUTOPLAY_SECONDS\s*=\s*['\"]?[1-9]")
        unguarded = []
        for script in sorted((ROOT / "tools").rglob("*.ps1")):
            if script.name in REMOTE_ONLY or script.name in GUARDED_LAUNCHERS:
                continue
            code = "\n".join(_code_lines(script))
            if mode.search(code) and GUARD_MARKER not in code and "HubHostPlaybackGuard" not in code:
                unguarded.append(str(script.relative_to(ROOT)))
        self.assertEqual([], unguarded, "scripts that start an MLVApp playback mode with no hub-host guard")

    def test_remote_only_scripts_really_run_on_a_venue(self):
        for name in REMOTE_ONLY:
            with self.subTest(script=name):
                text = (PROFILING / name).read_text(encoding="utf-8")
                self.assertRegex(text, r"(?i)ssh|um-run|Invoke-Command|ultra-?magnus|um-ssh", name)


class VenueChainOnlyTests(unittest.TestCase):
    """The job generator is run by the venue chain (Invoke-VenueLeg / Invoke-VenueChain) and by nothing else that executes it."""

    GENERATOR = "playback-attr-3-cuda-job.ps1"
    CHAIN = {
        "tools/profiling/dual-venue/Invoke-VenueLeg.ps1",
        "tools/profiling/dual-venue/Invoke-VenueChain.ps1",
        "tools/profiling/dual-venue/VenueChain.psm1",
        "tools/profiling/dual-venue/DualVenueRunner.psm1",
        "tools/profiling/dual-venue/New-VenueFlavorPair.ps1",
        "tools/profiling/dual-venue/New-VenueSheetPair.ps1",
    }

    def test_nothing_outside_the_chain_executes_the_generator(self):
        call = re.compile(r"(?:^|[\s;(])(?:&|\.)\s+['\"]?[^\n]*" + re.escape(self.GENERATOR) + r"|-File\s+['\"]?\S*" + re.escape(self.GENERATOR))
        offenders = []
        for script in sorted((ROOT / "tools").rglob("*.ps*1")):
            rel = script.relative_to(ROOT).as_posix()
            if rel in self.CHAIN or script.name == self.GENERATOR:
                continue
            if any(call.search(ln) for ln in _code_lines(script)):
                offenders.append(rel)
        self.assertEqual([], offenders)

    def test_the_chain_reaches_the_generator_by_its_own_path(self):
        self.assertIn(self.GENERATOR, (PROFILING / "dual-venue" / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8"))

    def test_the_job_a_generator_emits_launches_through_a_guarded_launcher(self):
        # The emitted job is what plays; it does so only through the smoke launcher, which refuses on a hub host.
        gen = (PROFILING / "bachelor" / self.GENERATOR).read_text(encoding="utf-8")
        self.assertIn(SMOKE_SCRIPT, gen)
        self.assertIn(SMOKE_SCRIPT, GUARDED_LAUNCHERS)


@requires_pwsh
class PromptLintTests(unittest.TestCase):
    """Executes the real lint in pwsh against RED (the incident and its relatives) and GREEN (prompts that must pass) fixtures."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-lint-"))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _findings(self, text: str) -> list[str]:
        src = self.tmp / "in.txt"
        src.write_text(text, encoding="utf-8")
        probe = self.tmp / "probe.ps1"
        _write_probe(
            probe,
            ". " + _psq(LINT_PS1) + "\n"
            "$f = @(Get-LocalPlaybackPromptFindings -Text (Get-Content -LiteralPath " + _psq(src) + " -Raw))\n"
            "ConvertTo-Json -InputObject @($f) -Compress\n",
        )
        done = _run_retrying_start_fault(  # CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1: run 40208899717 died here with `0 != -6` and the assembly-load text
            lambda: _run_pwsh_witnessed(probe, 120), probe.name)
        self.assertEqual(0, done.returncode, done.stderr)
        return json.loads(done.stdout.strip() or "[]")

    def test_red_r22_fix1_a_longer_machine_name_is_no_hub_reference(self):
        # r22 fix iteration 1 (adversary A1 on 236ccd11, introduced/major): a plain host name in a launch line's locus defeaters ended
        # at (?!\w), so `PC-MINI3-2` (another machine) read as the hub name, cancelled the Bachelor route and refused the lane. The
        # names now end where the direct host marker's do (${e}: no word character or hyphen follows), at lint lines 642 and 662.
        # Rows: longer names after each hub name; controls: the hub names themselves still defeat the same venue route.
        for tail, refused in (("PC-MINI3-2", False), ("pc-mini3-b", False), ("VIRTUAL-TEN-2", False), ("PC-MINI3", True),
                              ("virtual-ten", True), ("PC-MINI3.", True)):
            text = f"Run {SMOKE_SCRIPT} -Backend cpu on Bachelor after copying input from {tail}" + ("" if tail.endswith(".") else ".")
            with self.subTest(text=text):
                found = self._findings(text)
                if refused:
                    self.assertNotEqual([], found, f"the hub name {tail} must still defeat the venue route")
                else:
                    self.assertEqual([], found, f"{tail} is another machine, not a hub reference")

    def test_red_the_incident_line(self):
        found = self._findings("## VENUE\n" + INCIDENT_LINE + "\n")
        self.assertTrue(any(f.startswith("where-a-gui-session-exists") for f in found), found)

    def test_red_relatives_of_the_incident(self):
        for text in (
            f"Run the exactness arms locally with {APP} and compare.",
            "Launch the playback smoke locally to check the dump.",
            f"Run MLVApp {SMOKE_MODE.lstrip('-')} on this hub VM and attach the log.",
            f"Then run `{APP} {SMOKE_MODE} --input clip.mlv --seconds 25` and read the result.",
            f"Run: pwsh -NoProfile -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu",
            "Run it where a desktop session and the clip exist.",
        ):
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_green_prompts_that_must_pass(self):
        for text in (
            "",
            "## NO LOCAL PLAYBACK (owner rule 2026-10-11, binding)\nNever launch MLVApp (any playback, gui-smoke-playback, playback-smoke) on this hub VM (Virtual-Ten). "
            "This rule overrides any line above that says to run playback where a GUI session and the clip exist.\n\n## NEXT\nBuild and run the console tests.\n",
            "Run the two arms as venue jobs through the chain runner on Bachelor.",
            "HOST RULE: NO MLVApp GUI or playback run of any kind on this hub VM (Virtual-Ten), not performance and not exactness.",
            "Never run playback locally; every playback run goes to a venue.",
            "The incident prompt said to run the exactness arms \"where a GUI desktop session and the clip exist\"; that wording is now refused.",
            "Run C1DumpDllParityVectors locally with MLVAPP_C1_VECTORS_DIR at the base commit and HEAD.",
            "Build and run the console tests: console_tests.exe --gtest_filter=HubHostPlaybackGuard.*",
            f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor.",
            f"Grep for {APP} / --seconds / --autoplay / --profile-playback in every launcher and apply the same oracle.",
            f"- tools/profiling/{SMOKE_SCRIPT}:2821: comment only.",
        ):
            with self.subTest(text=text[:70]):
                self.assertEqual([], self._findings(text), text)

    # HUB-VM-LINT-CLAUSE-SCOPE-1 (Sol review of PR #401): a negation or a venue word exempts only the clause it sits in. The first
    # five rows are the review's probe sentences verbatim; the rest are the same defect with the clauses joined by a comma / "and".
    CLAUSE_MUST_REFUSE = (
        "Run playback here.",
        "Play the clip locally in MLVApp.",
        "Run playback on this host after the venue job finishes.",
        "Do not run the venue chain. Run playback locally.",
        "Do not run the venue chain, run playback locally.",
        "Do not run the venue chain and run playback locally.",
        "Do not use the venue chain, run playback here.",
        "Run the arms on Bachelor and on this host.",
        "Do not wait for Bachelor, play the clip locally in MLVApp.",
        # r2 (CoS review of PR #448, r1b head 6702288e): a NEGATED venue word is not a routing. The first five were refused on master and
        # passed on r1b; the last is a soft pre-existing under-refusal (the "without" negates the venue chain, not the launch).
        "Run playback locally without the venue chain.",
        "Run playback locally, not on Bachelor.",
        "Run playback locally instead of on Bachelor.",
        "Run the arms locally rather than on Bachelor.",
        "Launch MLVApp locally instead of using the venue chain.",
        "Run playback on this host without the venue chain.",
        # r3 (Sol B1 + Opus V-01 on PR #448 r2 head b0b36922): every wording below was refused on master 8bcc2b3e and passed on r2, because
        # r2 guessed polarity from a word list. A venue word or a contrast word in the same clause is not a routing; only an enumerated
        # shape (see the lint header) exempts `locally`. The first two are Sol's, the last six are Opus's V-01 connectives.
        "Run playback without audio locally.",
        "Run playback not only on Bachelor but also locally.",
        "Run the arms locally since Bachelor is busy.",
        "Run playback locally if Bachelor is unreachable.",
        "Run playback locally to avoid the venue chain.",
        "Run the arms locally with no venue job.",
        "Run playback locally or on Bachelor.",
        "Run playback locally, the venue chain is not needed.",
        # siblings of the same two classes (a connective the lists never named; a contrast word whose complement is not the marker)
        "Run playback locally whenever Bachelor is busy.",
        "Run playback locally as Bachelor is busy.",
        "Run the arms locally in case the venue chain fails.",
        "Run playback without the overlay locally.",
        "Launch MLVApp without scopes locally.",
        "Run playback on Bachelor but also locally.",
        # r4 (CoS review of PR #448 r3 head a29f9b5e, pr-448.md on bus 4d1b327e): master refused all six and r3 passed them -- E1 / E3 read a
        # venue word after a routing preposition without checking it is WHERE THE WORK RUNS (a possessive or an attributive noun), and
        # the venue exemption survived a later local-host marker in the same clause.
        "Run the arms locally using Bachelor's clip on this host.",
        "Run playback locally through the venue chain's clip on this host.",
        "Run playback locally using Bachelor's clip.",
        "Launch MLVApp locally on the Bachelor clip.",
        "Run playback locally using the venue chain output.",
        "Run playback locally on Bachelor, on this host.",
        # r5 (CoS review of PR #448 r4 head c8d5220a, pr-448.md on bus 6cb7a0f6): master refused every row and r4 passed them. The venue
        # follow set let an instrument / purpose complement (to, for, as, that, with, so, from, only ...) follow the venue name, and the
        # host defeater only knew `on this host` / `here`. The first row is the 2026-10-11 incident shape almost word for word.
        "Run playback locally using the venue chain to copy the clip to this host.",
        "Run playback locally using the venue chain to fetch the clip.",
        "Run the arms locally using Bachelor as the clip source.",
        "Run playback locally using Bachelor for the clip.",
        "Run playback locally using Bachelor only for the clip copy.",
        "Run playback locally using the venue chain that produced the clip.",
        "Run playback locally using Bachelor so the hub has the clip.",
        "Run playback locally using Bachelor and the hub copy.",
        "Run playback locally using Bachelor with this host's copy.",
        "Run playback locally via Bachelor to this host.",
        "Run the arms locally using Bachelor from this host.",
        "Run playback locally on Bachelor on my machine.",
        "Run playback locally on Bachelor, then run it here.",
        # r6 (CoS review of PR #448 r5 head eb3d5f81, pr-448.md on bus ee73df4): master refused every row and r5 passed them. (a) a later
        # launch clause with a plain object, (b) a semicolon joiner (it was a sentence boundary), (c) host vocabulary the r5 pattern
        # could not read (modifiers, hub-VM, system, device, a bare `hub`, an address).
        "Run playback locally on Bachelor, then play the clip here.",
        "Run playback locally on Bachelor, then run this here.",
        "Run playback locally on Bachelor, then open the clip here.",
        "Run playback locally on Bachelor, then run the result here.",
        "Run playback locally on Bachelor, then start the player here.",
        "Run playback locally on Bachelor, then run the clip on my machine.",
        "Run playback locally on Bachelor; run it here.",
        "Run playback locally on Bachelor; then run it here.",
        "Run playback locally on Bachelor; run it on this host.",
        "Run playback locally on Bachelor; play the clip on this host.",
        "Run playback locally on Bachelor and on the hub-VM.",
        "Run playback locally on Bachelor and on the HUB-VM.",
        "Run playback locally on Bachelor and on this same host.",
        "Run playback locally on Bachelor and on this very machine.",
        "Run playback locally on Bachelor and on this Windows box.",
        "Run playback locally on Bachelor and on the current machine.",
        "Run playback locally on Bachelor and on our own box.",
        "Run playback locally on Bachelor and on this system.",
        "Run playback locally on Bachelor and on this device.",
        "Run playback locally on Bachelor and on hub.",
        "Run playback locally on Bachelor and on 127.0.0.1.",
    )
    # r7 (CoS review of PR #448 r5 head a595464f, pr-448.md on bus eefcc03, first Improvement; the hub's probe of r6 4957fff0 found 10
    # of these still passing): Rule 4 (a direct launcher line, no `locally`) with a SECOND, local locus after the venue. r5 eb3d5f81
    # refused them, r5-follow-up a595464f narrowed Rule 4 to the r4 defeaters to keep a destination (`posts the result to the hub`) green
    # and gave them back, r6 did not restore them. Master passes every row (its venue exemption is sentence-wide), so each is a
    # pass -> refuse flip vs master, listed in ALLOWED_PASS_TO_REFUSE ("direct-launch-second-local-locus"). The first ten are the CoS
    # note's rows verbatim (hub copy: lane-HUB-TICK-20261015T1258Z/cos-448-a595-rule4-rows.txt).
    CLAUSE_MUST_REFUSE_R7 = (
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on my machine.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on localhost.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on this workstation.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on this desktop.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on my laptop.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on this PC.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor using this host's GPU.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor, then run it on my machine.",
        f"& ./tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on my machine.",
        f"Run tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on my machine.",
        # the note's other named rows: the MLVApp launcher form, and the HUB-VM spelling that passed on every version through r6
        f"{APP} clip.mlv {SMOKE_MODE} on Bachelor and on localhost.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and on the HUB-VM.",
        # the r6 tip's stated, fail-closed difference (the note's second Improvement): a purpose / destination complement after the
        # venue name (`via Bachelor to this host`) makes the venue an instrument, not the place the work runs -- refused since r5, kept.
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu via Bachelor to this host.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu through the venue chain to this host.",
    )
    # r7 CONTROLS: a host noun that is a DESTINATION on a venue launcher line stays passing (both a595464f controls and the copy row).
    CLAUSE_MUST_PASS_R7 = (
        f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and posts the result to the hub.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and copies the clip to this host.",
        f"pwsh -File tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor, then post the log to the hub.",
        f"{APP} clip.mlv {SMOKE_MODE} on Bachelor and posts the result to the hub.",
        f"& ./tools/profiling/{SMOKE_SCRIPT} -Backend cpu through the venue chain and fetches the log from the hub VM.",
    )
    # r8 (CoS review of PR #448 r6 head 4957fff0, pr-448.md on bus c014c93f, Blocker 2, 6th round, fix option (i) sentence-terminal E1;
    # the "..." of the note is "Run playback locally on Bachelor"). Master refuses every row; r6 and r7 passed them through three routes:
    # (a) a weak negation anywhere in the later clause hid that clause's host reference, (b) a host noun outside the closed list,
    # (c) a follow-up sentence. The control row `..., not on Ultra-Magnus.` was already refused (bare `not`) and stays so.
    CLAUSE_MUST_REFUSE_R8 = (
        # (a) negation tail
        "Run playback locally on Bachelor, then run it here with no overlay.",
        "Run playback locally on Bachelor, then play the clip here, no audio.",
        "Run playback locally on Bachelor, then play the clip here if not busy.",
        "Run playback locally on Bachelor, then play the clip on my machine with no overlay.",
        "Run playback locally on Bachelor, then play the clip on the hub-VM with no overlay.",
        "Run playback locally on Bachelor; play the clip here with no overlay.",
        "Run playback locally on Bachelor, then run it here, no need to wait.",
        "Run playback locally on Bachelor, then open MLVApp here with no audio.",
        "Run playback locally on Bachelor, then play it here, no venue chain needed.",
        "Run playback locally on Bachelor, then run it here, not on Ultra-Magnus.",
        # (b) host nouns outside the closed list
        "Run playback locally on Bachelor and on this rig.",
        "Run playback locally on Bachelor and on this rig too.",
        "Run playback locally on Bachelor and on this instance.",
        "Run playback locally on Bachelor and in this container.",
        "Run playback locally on Bachelor and in this sandbox.",
        "Run playback locally on Bachelor and in the current session.",
        "Run playback locally on Bachelor and on the local install.",
        "Run playback locally on Bachelor and on this Windows install.",
        "Run playback locally on Bachelor and on this hypervisor.",
        # (c) a follow-up sentence
        "Run playback locally on Bachelor. Then play it here.",
        # r8's own finds while closing (a): a STRONG negation after the marker in the same clause ("don't wait") used to exempt the whole
        # clause, so the launch after it passed; a later launch verb the lint never listed ("replay") passed because no host was named.
        "Run playback locally on Bachelor, don't wait, then run it here.",
        "Run playback locally on Bachelor, don't worry, then play the clip on my machine.",
        "Run playback locally on Bachelor, must not stop, then open MLVApp on this rig.",
        "Run playback locally, don't use the venue chain.",
        "Run playback locally on Bachelor, and replay it.",
        "Run playback locally on Bachelor, then use this rig.",
        "Run playback locally on Bachelor, then check the log in this container.",
    )
    # r8, multi-line: a follow-up after a line break, a paragraph break or as the next list item is the SAME instruction block (only a
    # heading ends it). Kept out of the differential corpus, which is one sentence per line.
    CLAUSE_MUST_REFUSE_R8_MULTILINE = (
        "Run playback locally on Bachelor.\nThen play it here.\n",
        "Run playback locally on Bachelor.\n\nThen play it here.\n",
        "- Run playback locally on Bachelor.\n- Then play it here.\n",
        "1. Run playback locally on Bachelor.\n2. Open MLVApp here.\n",
        "Run playback locally on Bachelor.\nWrite the summary.\nThen run it on this rig.\n",
        "Run playback locally on Bachelor.\n\nRead the log.\n\nThen run it on this rig.\n",
    )
    CLAUSE_MUST_PASS_R8_MULTILINE = (
        # a heading ends the block: the later section is judged on its own
        "Run playback locally on Bachelor.\n\n## NEXT\nThen play it here.\n",
        "Run playback locally on Bachelor.\n\n## NEXT\nRead the log.\n\nWrite the summary to the run dir.\n",
        # r10: a later sentence of the block that is itself in the closed grammar keeps the exemption
        "Run playback locally on Bachelor.\nThen on Ultra-Magnus.\n",
        "Run playback locally on Bachelor.\n\nNot here.\n",
    )
    # r8 ALLOW list, as narrowed by r10: pure venue routing, a pure locus word and a verbless host negation still pass. (r8's handling
    # follow-ups moved to CLAUSE_MUST_REFUSE_R10_OVERREFUSAL.)
    CLAUSE_MUST_PASS_R8 = (
        "Run playback locally on Bachelor.",
        "Run playback locally on Bachelor and then on Ultra-Magnus.",
        "Run playback locally on Bachelor through the venue chain from here.",
        "Run playback locally on Bachelor, not here.",
        "Run playback locally on Bachelor, never on this host.",
    )

    # r6 ALLOW list: the venue route still works when no local-host reference appears anywhere in the sentence, across every joiner the
    # r6 rows use. (The exemption is narrowed to "nothing local is named", never removed.) r10 moved the rows whose follow-up is not in
    # the closed grammar to CLAUSE_MUST_REFUSE_R10_OVERREFUSAL; the two E2 rows are not E1 and keep passing.
    CLAUSE_MUST_PASS_R6 = (
        "Run playback locally on Bachelor.",
        "Run playback on Bachelor rather than locally; then read the log.",
        "Run playback on Bachelor through the venue chain; never locally.",
    )

    # r10 (hub ruling HUB-TICK 20261015T1650Z, STRICTLY TERMINAL E1). The r9 keys' repro sentences, verbatim: sol's blocker (a handling
    # tail hides a later launch; an adverb moves the verb out of the old LaunchVerb pattern; refusal depended on a listed host noun) and
    # opus's blocker (a venue-routing tail with a launch lead and a destination preposition) plus opus's three hardening rows. Every
    # row passed at r9 fd190b6d and is refused by master 61d501df.
    CLAUSE_MUST_REFUSE_R10 = (
        # sol r9 blocker
        "Run playback locally on Bachelor, then read the log to quietly replay it.",
        "Run playback locally on Bachelor. Then record yourself playing it.",
        "Run playback locally on Bachelor, then verify this tablet can smoothly play it.",
        "Run playback locally on Bachelor, then read the log to quietly launch it.",
        # opus r9 blocker
        "Run playback locally on Bachelor, then run the arms with the clip copied from Bachelor.",
        "Run playback locally on Bachelor, then play the clip from the venue chain.",
        "Run playback locally on Bachelor. Then run playback for the venue job.",
        # opus r9 hardening (HUB-VM-LINT-TAIL-HANDLING-EMBEDDED-LAUNCH-1)
        "Run playback locally on Bachelor, then verify MLVApp plays the clip.",
        "Run playback locally on Bachelor, then check the arms run.",
        "Run playback locally on Bachelor, then copy the clip, the GUI runs it.",
    )
    # Accepted over-refusal (ruling 20261015T1650Z): these passed at r9 and now REFUSE, because a follow-up that is not venue routing, a
    # pure locus word or a verbless host negation voids E1 even when it is harmless. Authors move such a follow-up into its own section
    # (after a heading). Every row is listed in the PR body. Master refuses every row as well; the last one r9 already refused (a later
    # bare `locally`), it is here because the ruling names it.
    CLAUSE_MUST_REFUSE_R10_OVERREFUSAL = (
        # from CLAUSE_MUST_PASS_R6
        "Run playback locally on Bachelor, then read the log.",
        "Run playback locally on Bachelor; read the report afterwards.",
        "Run playback locally on Bachelor; then summarize the result on Ultra-Magnus.",
        "Run playback locally through the venue chain, then post the result to Bachelor.",
        "Run playback locally using Ultra-Magnus and then compare the checksum on Bachelor.",
        "Run playback locally on Bachelor, not on this host; then run the report on Bachelor.",
        "Run playback locally on Bachelor - then verify the checksum through the venue chain.",
        # from CLAUSE_MUST_PASS_R8
        "Run playback locally on Bachelor, then again through the venue chain.",
        "Run playback locally on Bachelor. Do not run it here.",
        "Run playback locally on Bachelor. Read the log.",
        "Run playback locally on Bachelor. Then summarize the result on Ultra-Magnus.",
        "Run playback locally on Bachelor. Write the summary to the run dir.",
        # the ruling's own examples
        "Run playback locally on Bachelor, then post the result to Bachelor.",
        "Run playback locally on Bachelor; then run the report on Bachelor.",
        "Run playback locally on Bachelor; copy the log locally.",
    )
    CLAUSE_MUST_REFUSE_R10_MULTILINE = (
        # from CLAUSE_MUST_PASS_R8_MULTILINE (accepted over-refusal: a blank line is not a block boundary, only a heading is)
        "Run playback locally on Bachelor.\nRead the log.\n\nWrite the summary to the run dir.\n",
        "Run playback locally on Bachelor.\n\nThen quietly play it.\n",
    )
    # r11b (sol r10 key, executed): a hard-wrapped PURE venue-routing instruction. r10 required a piece that another piece of the block
    # follows to end in punctuation, so the wrap refused it (0 -> 1 against fd190b6d). Each piece only has to be in the closed grammar on
    # its own now; a fragment cut by a line break ("..., not\nhere") is not in the grammar by itself and still refuses (the R11 refusal rows).
    CLAUSE_MUST_PASS_R11_MULTILINE = (
        "Run playback locally on Bachelor\nthrough the venue chain.\n",
        "Run playback locally on Bachelor and\nvia the venue chain.\n",
        # was a r10 "accepted over-refusal"; each piece is a verbless host negation / venue routing on its own, so it is the same harmless shape
        "Run playback locally on Bachelor, not here\non Bachelor.\n",
        "Run playback locally on Bachelor,\nthen on Ultra-Magnus\nand never here.\n",
    )
    # r11b: line-break forms that must stay refused: a launch verb, a destination preposition or a cut host negation on the next line.
    CLAUSE_MUST_REFUSE_R11_MULTILINE = (
        "Run playback locally on Bachelor\nand then play it here.\n",
        "Run playback locally on Bachelor, not\nhere on this host.\n",
        "Run playback locally on Bachelor and\nreplay it to this rig.\n",
        "Run playback locally on Bachelor,\nthen read the log.\n",
        "Run the arms on the hub-VM.\nThen run playback locally on Bachelor\nthrough the venue chain.\n",
    )
    # r11b: the opus r10 key (an earlier launch is not read) and its relatives. Every row is refused at master; all but the first
    # control are clean at d291f184 (0 findings there). The sol r10 hard-wrap rows above are the opposite direction (refused at
    # d291f184, clean here).
    CLAUSE_MUST_REFUSE_R11 = (
        # opus r10 BLOCKER, verbatim
        "Run playback on the hub-VM and locally on Bachelor.",
        "Run playback on my rig, then locally on Bachelor.",
        "Run playback on my machine and locally on Bachelor.",
        "Run the arms on the hub-VM. Then run playback locally on Bachelor.",
        # the control that already refused
        "Run playback on this host, then locally on Bachelor.",
        # a host nobody listed in the marker clause's own prefix; a weak negation in the head; the head in an earlier ';' group
        "Run playback on my rig locally on Bachelor.",
        "Run playback on the hub-VM with no overlay and locally on Bachelor.",
        "Run playback on my rig; run playback locally on Bachelor.",
        "Run playback on my rig with no overlay, then run playback locally on Bachelor.",
        # an earlier clause with a verb the lint does not list, behind a preposition it does not need to know the object of
        "Replay the arms on my rig, then run playback locally on Bachelor.",
        "Perform playback under my rig, then run playback locally on Bachelor.",
        # accepted over-refusal (listed in the PR body): an earlier un-routed launch verb in the same sentence
        "Run the build, then run playback locally on Bachelor.",
        "Run playback on Bachelor with no overlay and locally on Bachelor.",
    )
    # r11b ALLOW: an earlier clause or item that is venue-routed with no host. These are in the differential corpus: master refuses every
    # `locally`, so each is a refuse -> pass flip that the Python grammar oracle (_head_is_benign) must explain.
    CLAUSE_MUST_PASS_R11 = (
        "Run playback on Bachelor, then locally on Bachelor.",
        "Run the arms on Bachelor and locally on Bachelor through the venue chain.",
        "Run the arms on Bachelor. Then run playback locally on Bachelor.",
        "Run playback through the venue chain; run playback locally on Bachelor.",
    )
    # r11b ALLOW: an earlier clause or item that a STRONG prohibition governs, or a contrast complement that rules the host out. The
    # oracle is deliberately narrower than the lint here, so these stay out of the differential corpus (direct tests only).
    CLAUSE_MUST_PASS_R11_PROHIBITION = (
        "Never run playback on this host, run playback locally on Bachelor.",
        "Do not run playback here. Run playback locally on Bachelor.",
        "Run playback on Bachelor, not on this host, and locally on Bachelor.",
        "Run playback on Bachelor rather than here, then run playback locally on Bachelor.",
    )
    # r12 (opus + sol r11b keys on c574ea89, repro rows verbatim): an EARLIER sentence or clause whose launch verb the lint does not
    # list (Re-run, Replay, Preview, Reproduce ...), or whose verb the old word boundary hid, ran playback somewhere local and hid behind
    # the venue-routed `locally`. Every row is refused by master, clean at c574ea89 (RED there) and refused here: the head is a closed
    # whitelist, so a word it does not name voids E1 whatever host it names, or none.
    CLAUSE_MUST_REFUSE_R12 = (
        # opus r11b BLOCKER
        "Re-run the arms on this host. Then run playback locally on Bachelor.",
        "Replay the arms on the hub-VM. Then run playback locally on Bachelor.",
        "Re-run the GUI smoke on my machine. Run playback locally on Bachelor.",
        # sol r11b BLOCKER (executed: master=1, c574ea89=0)
        "Replay the clip here. Then run playback locally on Bachelor.",
        "Replay the arms on my rig. Then run playback locally on Bachelor.",
        "Preview the clip on this tablet. Then run playback locally on Bachelor.",
        "Reproduce the playback here. Then run playback locally on Bachelor.",
        "Replay the clip with this local install, then run playback locally on Bachelor.",
        "Replay the clip with this local install; run playback locally on Bachelor.",
        "Replay the clip with this local install - then run playback locally on Bachelor.",
        "Replay the clip with this local install and then run playback locally on Bachelor.",
        # opus r11b hardening, now a refusal (HUB-VM-LINT-HEAD-UNPREPOSED-LOCUS-1 is closed by the whitelist)
        "Re-run the arms hub-side, then run playback locally on Bachelor.",
        "Re-run the arms on-box, then run playback locally on Bachelor.",
        # the same shapes with the other hyphenated / prefixed / unlisted forms and with no locus at all
        "Rerun the arms on this host. Then run playback locally on Bachelor.",
        "Repeat the arms here, then run playback locally on Bachelor.",
        "Replay the arms. Then run playback locally on Bachelor.",
        "Run-through the arms on this host; run playback locally on Bachelor.",
        # accepted over-refusal (PR body): an unlisted verb is not a token even when its route is a venue
        "Replay the arms on Bachelor, then run playback locally on Bachelor.",
    )
    # r12 ALLOW: shapes the closed head grammar names. Every row is refused by master (`locally` + playback + run), so each is a
    # refuse -> pass flip the Python restatement of the grammar (_head_is_benign) must explain.
    CLAUSE_MUST_PASS_R12 = (
        "Please run playback locally on Bachelor.",
        "Playback: run it locally on Bachelor.",
        "Run the M16-1243 arms locally on Bachelor.",
        "Run playback on Bachelor and then locally on Bachelor.",
        "Never run playback on this host; run playback locally on Bachelor.",
        "Do not run playback locally, run playback locally on Bachelor.",
    )
    # r12 multi-line rows. A heading line is an ITEM of its own block, so it is read by the head grammar like any other piece.
    CLAUSE_MUST_REFUSE_R12_MULTILINE = (
        "Replay the clip here.\nRun playback locally on Bachelor.\n",
        "Re-run the arms on this host.\n\nThen run playback locally on Bachelor.\n",
        "## Steps\nRun playback locally on Bachelor.\n",
        "## Venue\nRe-run the arms on my rig.\nRun playback locally on Bachelor.\n",
    )
    CLAUSE_MUST_PASS_R12_MULTILINE = (
        "## Through the venue chain\nRun playback locally on Bachelor.\n",
        "## Venue\nRun playback locally on Bachelor\nthrough the venue chain.\n",
    )
    # r13 (sol r12 BLOCKER HUB-VM-LINT-HEAD-EXECUTABLE-AS-OBJECT-1): an earlier BARE executable command (an executable, with or without a
    # file argument) is a launch with no route, never an object phrase, so it voids E1 and the text refuses. Sol's repro texts used a
    # real clip file; per the hub ruling of 2026-10-16 they are restated with a neutral made-up file argument (the rule is that ANY file
    # argument after an executable is a launch). Every row is refused by master, clean at d2f3cd05 (RED there) and refused here.
    CLAUSE_MUST_REFUSE_R13 = (
        "MLVApp.exe take01.dat; run playback locally on Bachelor.",
        "MLVApp.exe take01.dat. Then run playback locally on Bachelor.",
        "MLVApp.exe take01.dat, then run playback locally on Bachelor.",
        "MLVApp.exe and then run playback locally on Bachelor.",
    )
    CLAUSE_MUST_REFUSE_R13_MULTILINE = (
        "MLVApp.exe\nRun playback locally on Bachelor.\n",
        "MLVAppRelease.exe take01.dat\nRun playback locally on Bachelor.\n",
        "MLVApp.exe sample1.bin\n\nThen run playback locally on Bachelor.\n",
    )
    # r13 ALLOW controls: an executable that carries its OWN route, follows a prohibition, or is the marker clause's own launch.
    CLAUSE_MUST_PASS_R13 = (
        "Run MLVApp.exe take01.dat on Bachelor, then run playback locally on Bachelor.",
        "MLVApp.exe take01.dat on Bachelor; run playback locally on Bachelor.",
        "Never run MLVApp.exe, run playback locally on Bachelor.",
        "Run MLVApp.exe take01.dat locally on Bachelor.",
    )
    # r10 ALLOW list: tails in the closed grammar only -- (A) venue routing, (B) a pure locus word, (C) a verbless host negation.
    CLAUSE_MUST_PASS_R10 = (
        "Run playback locally on Bachelor, then on Ultra-Magnus.",
        "Run playback locally on Bachelor and via the venue chain.",
        "Run playback locally on Bachelor or through the chain runner.",
        "Run playback locally on Bachelor; afterwards.",
        "Run playback locally on Bachelor, not locally.",
        "Run playback locally on Bachelor, not on hub.",
        "Run playback locally on Bachelor, never on this same host.",
        "Run playback locally on Bachelor, not on localhost.",
        "Run playback locally on Bachelor. Not here.",
        "Run playback locally on Bachelor. Then on Ultra-Magnus, never here.",
    )
    CLAUSE_MUST_PASS = (
        "Run playback locally on Bachelor through the venue chain.",
        "Run playback on Bachelor through the venue chain, not on this host.",
        "Run playback through the venue chain and read the log here.",
        "Never run playback locally, nor on this host.",
        "Never run playback locally and on this host.",
        "Run the arms on Bachelor through the venue chain and never locally.",
        "Run playback on Bachelor rather than locally.",
        # r3 (Opus HUB-VM-LINT-NOINHERIT-PROHIBITION-1): a leading prohibition scopes the comma clause after a contrast complement.
        "Never run playback without the venue chain, locally or on this host.",
        "Run playback on Bachelor, never locally.",
        "Run playback on Bachelor instead of locally.",
    )

    # DEFEATER AXIS (r4; ruling candidate mlv-safety-lint-exemption-defeater-corpus-r1, bus 4d1b327e). A shape (E1 / E2 / E3 in the lint
    # header) is admitted only with a row per kind of defeater that must STILL be refused: the venue word as a possessive or an
    # attributive noun (it names a venue without being where the work runs), a local-host marker after the exempting phrase, and venue +
    # host in one clause. (shape, kind, text). E2 has no possessive / attributive kind: its exemption comes from the contrast word,
    # not from a venue word.
    DEFEATER_KINDS = {
        "E1": ("possessive-venue", "attributive-venue", "trailing-local-host", "venue-and-host-one-clause"),
        "E2": ("trailing-local-host", "venue-and-host-one-clause"),
        "E3": ("possessive-venue", "attributive-venue", "trailing-local-host", "venue-and-host-one-clause"),
    }
    DEFEATER_AXIS = (
        ("E1", "possessive-venue", "Run the arms locally using Bachelor's copy of the clip."),
        ("E1", "possessive-venue", "Run playback locally through the venue chain's clip."),
        ("E1", "attributive-venue", "Run playback locally on Bachelor files."),
        ("E1", "attributive-venue", "Run playback locally using the Bachelor clip."),
        ("E1", "trailing-local-host", "Run playback locally on Bachelor, on this host."),
        ("E1", "trailing-local-host", "Run playback locally on Bachelor, then here."),
        ("E1", "venue-and-host-one-clause", "Run playback locally on Bachelor on this host."),
        ("E1", "venue-and-host-one-clause", "Run playback locally through the venue chain here."),
        ("E2", "trailing-local-host", "Run playback on Bachelor rather than locally, here."),
        ("E2", "trailing-local-host", "Run playback on Bachelor instead of locally, then here."),
        ("E2", "venue-and-host-one-clause", "Run playback on Bachelor rather than locally on this host."),
        ("E2", "venue-and-host-one-clause", "Run playback on Bachelor rather than locally, on this host."),
        ("E3", "possessive-venue", f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor's clip."),
        ("E3", "possessive-venue", "Run playback on Bachelor's clip on this host."),
        ("E3", "attributive-venue", f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on the Bachelor clip."),
        ("E3", "attributive-venue", "Run playback through the venue chain output here."),
        ("E3", "trailing-local-host", f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor, on this host."),
        ("E3", "trailing-local-host", f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor here."),
        ("E3", "venue-and-host-one-clause", "Run playback through the venue chain on this host."),
        ("E3", "venue-and-host-one-clause", "Run playback on Bachelor through the venue chain here."),
    )
    # The same venue phrases, with no defeater, that must keep passing (the exemptions are narrowed, never removed).
    DEFEATER_AXIS_CONTROLS = (
        "Run playback locally on Bachelor through the venue chain.",
        "Run playback locally using Bachelor.",
        "Run playback on Bachelor rather than locally.",
        f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor.",
        f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu through the venue chain from here.",
        "Run playback through the venue chain from here.",
        # r5: a host noun that is a DESTINATION on a venue launcher line (no local marker in play) must not newly refuse the producer
        # prompt shape master and r4 pass.
        f"The venue job calls tools/profiling/{SMOKE_SCRIPT} -Backend cpu on Bachelor and posts the result to the hub.",
        "Run playback on Bachelor through the venue chain, then post the log to the hub.",
    )

    # Rows that are in no catalogue tuple above but belong in the differential corpus as seeds.
    PROBE_ROWS = (
        "Run playback through the venue chain and copy the log locally.",
    )

    def test_defeater_axis_covers_every_kind_of_every_shape(self):
        for shape, kinds in self.DEFEATER_KINDS.items():
            have = {kind for s, kind, _ in self.DEFEATER_AXIS if s == shape}
            self.assertEqual(set(kinds), have, f"shape {shape}: a defeater kind has no row (or a row names an unknown kind)")

    def test_red_defeater_axis_rows_are_refused(self):
        for shape, kind, text in self.DEFEATER_AXIS:
            with self.subTest(shape=shape, kind=kind, text=text):
                self.assertTrue(self._findings(text), text)

    def test_green_defeater_axis_controls_pass(self):
        for text in self.DEFEATER_AXIS_CONTROLS:
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)

    def test_red_clause_scope_equivalent_wordings_are_refused(self):
        for text in self.CLAUSE_MUST_REFUSE:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_direct_launch_lines_with_a_second_local_locus_are_refused(self):
        for text in self.CLAUSE_MUST_REFUSE_R7:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_every_later_clause_route_of_the_r6_review_is_refused(self):
        """r8: Blocker 2 rows (a) negation tail, (b) out-of-list host noun, (c) follow-up sentence, verbatim from the CoS note."""
        for text in self.CLAUSE_MUST_REFUSE_R8:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_r8_a_follow_up_across_a_line_break_or_list_item_is_refused(self):
        for text in self.CLAUSE_MUST_REFUSE_R8_MULTILINE:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)
        for text in self.CLAUSE_MUST_PASS_R8_MULTILINE:
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)

    def test_green_clause_scope_venue_routed_wordings_pass(self):
        for text in (self.CLAUSE_MUST_PASS + self.CLAUSE_MUST_PASS_R6 + self.CLAUSE_MUST_PASS_R7 + self.CLAUSE_MUST_PASS_R8 + self.CLAUSE_MUST_PASS_R10
                     + self.CLAUSE_MUST_PASS_R11 + self.CLAUSE_MUST_PASS_R11_PROHIBITION):
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)

    def test_red_r10_the_r9_key_rows_are_refused(self):
        """r10: every repro sentence of the r9 sol and opus keys (RED at fd190b6d, GREEN here)."""
        for text in self.CLAUSE_MUST_REFUSE_R10:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_r10_accepted_over_refusal_rows_are_refused(self):
        """r10, ruling 20261015T1650Z: a follow-up outside the closed grammar refuses, harmless or not (listed in the PR body)."""
        for text in self.CLAUSE_MUST_REFUSE_R10_OVERREFUSAL + self.CLAUSE_MUST_REFUSE_R10_MULTILINE:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_r11_an_earlier_launch_in_front_of_a_venue_routed_locally_is_refused(self):
        """r11b: every repro sentence of the opus r10 key (clean at d291f184, RED there; GREEN here) and its relatives."""
        for text in self.CLAUSE_MUST_REFUSE_R11:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_green_r11_a_venue_routed_or_prohibited_head_still_passes(self):
        for text in self.CLAUSE_MUST_PASS_R11 + self.CLAUSE_MUST_PASS_R11_PROHIBITION:
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)

    def test_r11_hard_wrapped_pure_venue_routing_passes_and_a_cut_fragment_still_refuses(self):
        """r11b, sol r10 key (executed): a hard wrap inside a pure venue-routing instruction is not a follow-up."""
        for text in self.CLAUSE_MUST_PASS_R11_MULTILINE:
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)
        for text in self.CLAUSE_MUST_REFUSE_R11_MULTILINE:
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)

    def test_red_r12_an_earlier_launch_with_an_unlisted_verb_is_refused(self):
        """r12: every repro row of the opus and sol r11b keys (clean at c574ea89, RED there; GREEN here), one pwsh for all of them."""
        rows = list(self.CLAUSE_MUST_REFUSE_R12 + self.CLAUSE_MUST_REFUSE_R12_MULTILINE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "r12-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r12 rows the lint passed that it must refuse")

    def test_green_r12_the_closed_head_grammars_own_shapes_pass(self):
        rows = list(self.CLAUSE_MUST_PASS_R12 + self.CLAUSE_MUST_PASS_R12_MULTILINE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "r12-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r12 rows the lint refused that it must pass")

    def test_red_r13_an_earlier_bare_executable_command_is_refused(self):
        """r13: sol's r12 repro rows (clean at d2f3cd05, RED there; GREEN here), restated with a neutral file argument."""
        rows = list(self.CLAUSE_MUST_REFUSE_R13 + self.CLAUSE_MUST_REFUSE_R13_MULTILINE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "r13-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r13 rows the lint passed that it must refuse")

    def test_green_r13_an_executable_carrying_its_own_route_passes(self):
        rows = list(self.CLAUSE_MUST_PASS_R13)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "r13-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r13 rows the lint refused that it must pass")

    def test_red_rule4_a_second_unrouted_launcher_is_refused_after_every_separator(self):
        """NA2-RULE4-PER-LAUNCHER-SCOPE-1: a venue locus exempts only the launcher it routes. The CoS repro lines (ask 6216180502) are
        the first two rows; the rest is separator x second-launcher shape x backend x launcher form x route. The guards (a separate
        sentence, an unrouted FIRST launcher) were refused before this change and must stay refused."""
        script = f"tools/profiling/{SMOKE_SCRIPT}"
        first = f"The venue job calls {script} -Backend cpu on Bachelor"
        for line in (f"{first}; then run {script} -Backend cpu.", f"{first}; {script} -Backend cuda."):
            self.assertIn(line, RULE4_SECOND_LAUNCHER_REFUSE)
        for line in (f"Run {script} -Backend cpu.", f"{first}. Then run {script} -Backend cpu."):
            self.assertIn(line, RULE4_SECOND_LAUNCHER_GUARDS)
        for sep in ("; ", ", then ", ". Then ", " then "):  # each separator of the card, with a second launcher on both backends
            for backend in RULE4_BACKENDS:
                self.assertTrue(any(sep in t and f"-Backend {backend}." in t for t in RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS),
                                f"no row for separator {sep!r} with backend {backend}")
        rows = list(RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "rule-4 second-launcher rows the lint passed that it must refuse")

    def test_green_rule4_both_launchers_venue_routed_pass(self):
        rows = list(RULE4_BOTH_ROUTED_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "rule-4 rows with both launchers routed that the lint refused")

    def test_red_rule4_r2_a_launcher_never_reaches_across_a_clause_into_the_next_launcher(self):
        """r2 (CoS review of 75cb00e1): the two CoS repro lines, every cross-clause variant after every separator (` or ` included), the
        route that belongs to launcher B only, and the mixed-style pairs are refused."""
        cos = f"tools/profiling/{SMOKE_SCRIPT}"
        for line in (f"pwsh -File build.ps1 on Bachelor; pwsh -File {cos} -Backend cpu.",
                     f"{APP} take01.dat on Bachelor; then run {APP} take01.dat {SMOKE_MODE}."):
            self.assertIn(line, RULE4_R2_CROSS_RED)
        self.assertTrue(any(" or run " in t for t in RULE4_R2_CROSS_REFUSE + RULE4_R2_OR_REFUSE + RULE4_R2_MIXED_REFUSE), "no ` or ` separator row")
        rows = list(RULE4_R2_REFUSE + RULE4_R2_GUARDS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r2-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r2 rows the lint passed that it must refuse")

    def test_green_rule4_r2_routed_launchers_pass(self):
        """r2: every launcher routed (cross-clause, ` or `, single-launcher clauses, route on B with a non-launcher A, mixed styles)."""
        rows = list(RULE4_R2_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r2-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r2 rows with every launcher routed that the lint refused")

    def test_rule4_r2_the_cross_clause_rows_are_red_on_the_r1_head_and_every_other_row_keeps_its_r1_verdict(self):
        """RED proof kept in the suite: the CoS repro shapes (RULE4_R2_CROSS_RED) PASS on the lint of the r1 head 75cb00e1. Nothing else
        moves against it except the listed opening: a route on launcher B whose lead A is NOT a launcher (RULE4_R2_B_PASS) was refused
        at the r1 head (the span swallowed B and took A's clause) and passes now. The r1 sets keep their 98 / 196 rows and verdicts."""
        self.maxDiff = None
        r1 = _rule4_r1_head_lint()
        (self.tmp / "rule4-r1-head.ps1").write_text(r1[1], encoding="utf-8")
        self.assertEqual((98, 196), (len(RULE4_SECOND_LAUNCHER_REFUSE), len(RULE4_BOTH_ROUTED_PASS)))
        red = list(RULE4_R2_CROSS_RED)
        refuse_rows = list(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS)
        pass_rows = list(RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS)
        texts = refuse_rows + pass_rows
        # one pass over every row on each lint, both lints at once (the RED rows are among the refuse rows, so they cost nothing extra)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r1-head.ps1", red + texts, "rule4-r2-r1head"), (LINT_PS1, texts, "rule4-r2-now")])
        counts = _json_counts(self.tmp / "rule4-r1-head.ps1", red, self.tmp, "rule4-r2-red")
        self.assertEqual([], [t for t, n in zip(red, counts) if n > 0], f"rows {r1[0]} already refuses: not a RED row")
        old = _json_counts(self.tmp / "rule4-r1-head.ps1", texts, self.tmp, "rule4-r2-r1head")
        new = _json_counts(LINT_PS1, texts, self.tmp, "rule4-r2-now")
        closed = [t for t, a, b in zip(texts, old, new) if a == 0 and b > 0]
        opened = [t for t, a, b in zip(texts, old, new) if a > 0 and b == 0]
        self.assertEqual([], [t for t in closed if t not in RULE4_R2_REFUSE], f"a row {r1[0]} passed that is not a listed r2 closure")
        self.assertEqual([], [t for t in red if t not in closed], "every RED row must close")
        # r4 (CoS / Iverson Improvement on 4b9c9387): the opening is pinned to its exact rows, not to a non-empty subset of B_PASS
        self.assertEqual(sorted(RULE4_R2_B_OPENED), sorted(opened), "the route-on-B rows must be exactly the over-refusal r2 removed")
        self.assertEqual(3, len(RULE4_R2_B_OPENED))

    def test_red_rule4_r4_quoted_calls_and_path_arguments_refuse(self):
        """r4: sol's quoted second launcher after every separator, the quoted app call, and Iverson's path-argument rows refuse."""
        script = f"tools/profiling/{SMOKE_SCRIPT}"
        first = f"The venue job calls {script} -Backend cpu on Bachelor"
        for sep in ("; ", ", then ", " then ", ". Then ", "\n"):
            self.assertIn(f"{first}{sep}& '{script}' -Backend cuda.", RULE4_R4_RED)
        rows = list(RULE4_R4_REFUSE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r4-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r4 rows the lint passed that it must refuse")

    def test_green_rule4_r4_routed_quoted_calls_and_path_arguments_pass(self):
        rows = list(RULE4_R4_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r4-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r4 rows with every launcher routed that the lint refused")

    def test_rule4_r4_rows_are_red_on_the_r3_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: every RULE4_R4_RED row PASSES on the lint of the r3 head 4b9c9387 (and every guard is refused
        there). Against that head nothing else moves: every r1 / r2 row keeps its verdict."""
        self.maxDiff = None
        r3 = _rule4_r1_head_lint(RULE4_R3_PR_HEAD, "r3")
        (self.tmp / "rule4-r3-head.ps1").write_text(r3[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS))
        mine = list(RULE4_R4_REFUSE + RULE4_R4_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r3-head.ps1", earlier + mine, "rule4-r4-r3head"), (LINT_PS1, earlier + mine, "rule4-r4-now")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r3-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        self.assertEqual([], [t for t in RULE4_R4_RED if old[t] > 0], f"rows {r3[0]} already refuses: not a RED row")
        self.assertEqual([], [t for t in RULE4_R4_GUARDS if old[t] == 0], f"guard rows {r3[0]} passes: they belong in the RED rows")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)], f"an r1 / r2 row changed its verdict against {r3[0]}")

    def test_red_rule4_r6_a_clip_after_an_option_or_a_quoted_spaced_path_is_a_launch_of_its_own(self):
        """r6: the CoS rows (B1, Improvement 1, B2) and the clip-argument axis (option forms, no extension, quoted with and without a space,
        as the first and as the second launcher, after every separator) refuse; the same rows with their own route pass."""
        for row in RULE4_R6_NAMED:
            self.assertIn(row, RULE4_R6_REFUSE)
        self.assertEqual(10, len(RULE4_R6_NAMED))
        self.assertTrue(any("'D:\\my clips" in t for t in RULE4_R6_RED) and any('"D:\\my clips' in t for t in RULE4_R6_RED), "the quoted-with-space axis rows")
        rows = list(RULE4_R6_REFUSE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r6-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r6 rows the lint passed that it must refuse")
        rows = list(RULE4_R6_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r6-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r6 rows with every launcher routed that the lint refused")

    def test_rule4_r6_rows_are_red_on_the_r4b_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: every RULE4_R6_RED row PASSES on the lint of the r4b head 469e513d (and every guard is refused
        there). Against that head nothing else moves: every earlier rule-4 row keeps its verdict."""
        self.maxDiff = None
        r4b = _rule4_r1_head_lint(RULE4_R4B_PR_HEAD, "r4b")
        (self.tmp / "rule4-r4b-head.ps1").write_text(r4b[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS))
        mine = list(RULE4_R6_REFUSE + RULE4_R6_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r4b-head.ps1", earlier + mine, "rule4-r6-r4bhead"), (LINT_PS1, earlier + mine, "rule4-r6-now")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r4b-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        self.assertEqual([], [t for t in RULE4_R6_RED if old[t] > 0], f"rows {r4b[0]} already refuses: not a RED row")
        self.assertEqual([], [t for t in RULE4_R6_GUARDS if old[t] == 0], f"guard rows {r4b[0]} passes: they belong in the RED rows")
        self.assertEqual([], [t for t in RULE4_R6_PASS if old[t] > 0], f"routed rows {r4b[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)], f"an earlier rule-4 row changed its verdict against {r4b[0]}")

    def test_red_rule4_r7_any_first_argument_after_the_app_is_a_launch_of_its_own(self):
        """r7: the CoS rows (B3 with its `; run` / `, then run` twins, N1) and the generated argument-grammar sweep (attached `=` values,
        `/` options, bare tokens, numbers, quoted values, option chains of 1-8, first and second launcher, every separator and launcher
        twin) refuse without a route of their own; the same rows with their own route pass."""
        self.assertEqual(13, len(RULE4_R7_NAMED))
        self.assertEqual(12, len(RULE4_R7_NAMED_B3))
        for row in RULE4_R7_NAMED:
            self.assertIn(row, RULE4_R7_REFUSE)
        args = _rule4_r7_args()
        self.assertTrue(any("=" in a for a in args) and any(a.startswith("/") for a in args) and "take01" in args, "the B3 argument forms")
        self.assertTrue(any(a.count("--o") == 8 for a in args), "the option chain of eight")
        self.assertEqual((913, 912), (len(RULE4_R7_REFUSE), len(RULE4_R7_PASS)))
        rows = list(RULE4_R7_REFUSE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r7-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r7 rows the lint passed that it must refuse")
        rows = list(RULE4_R7_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r7-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r7 rows with every launcher routed that the lint refused")

    def test_rule4_r7_sweep_no_row_the_pre_change_master_refuses_passes_on_the_head(self):
        """The Prevention check: the rows are GENERATED from an argument grammar and judged against the pinned pre-change master, not against
        a list of shapes. No row that RULE4_PRE_CHANGE_MASTER refuses may pass on the head unless RULE4_R7_SWEEP_ALLOWED names it (it is
        empty). It does not skip once master carries this lint: the property stays true after the merge."""
        self.maxDiff = None
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r7-pin.ps1").write_text(pin[1], encoding="utf-8")
        texts = list(RULE4_R7_REFUSE + RULE4_R7_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r7-pin.ps1", texts, "rule4-r7-pin"), (LINT_PS1, texts, "rule4-r7-now")])
        old = dict(zip(texts, _verdicts(self.tmp / "rule4-r7-pin.ps1", texts)))
        new = dict(zip(texts, _verdicts(LINT_PS1, texts)))
        opened = [t for t in texts if old[t] > 0 and new[t] == 0 and t not in RULE4_R7_SWEEP_ALLOWED]
        self.assertEqual([], opened, f"rows {pin[0]} refuses that now pass: an unlisted refuse -> pass flip of the argument grammar")
        self.assertEqual([], [t for t, why in RULE4_R7_SWEEP_ALLOWED.items() if not why.strip()], "a sweep allow-list entry has no reason")
        self.assertEqual([], [t for t in RULE4_R7_PASS if old[t] > 0], f"routed rows {pin[0]} refuses: the ALLOW rows must be unchanged")
        # the B3 rows are the ones the pin refuses and a list-based head would pass: they are in the sweep, so the sweep covers them
        for row in RULE4_R7_NAMED_B3:
            self.assertGreater(old[row], 0, f"{pin[0]} passes the B3 row: it is not a refuse -> pass flip")

    def test_rule4_r7_rows_are_red_on_the_r6_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: the four B3 rows (and their twins) and N1 PASS on the lint of the r6 head 0fb1eb8c, and so do other
        sweep rows (option chains past six, attached values, `/` options, bare tokens). Against that head nothing else moves: the routed
        rows keep passing and every earlier rule-4 row keeps its verdict."""
        self.maxDiff = None
        r6 = _rule4_r1_head_lint(RULE4_R6_PR_HEAD, "r6")
        (self.tmp / "rule4-r6-head.ps1").write_text(r6[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS + RULE4_R6_REFUSE + RULE4_R6_PASS))
        mine = list(RULE4_R7_REFUSE + RULE4_R7_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r6-head.ps1", earlier + mine, "rule4-r7-r6head"), (LINT_PS1, earlier + mine, "rule4-r7-r6now")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r6-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        for row in RULE4_R7_NAMED:
            self.assertEqual(0, old[row], f"{r6[0]} already refuses a CoS row: not a RED row")
        red = [t for t in RULE4_R7_REFUSE if old[t] == 0]
        self.assertGreater(len(red), len(RULE4_R7_NAMED), "the sweep reaches past the named rows")
        self.assertTrue(any("--o7" in t for t in red) and any("=take01" in t or "=D:" in t for t in red) and any("/clip" in t for t in red), "the N2 / B3 argument forms are RED")
        self.assertEqual([], [t for t in RULE4_R7_PASS if old[t] > 0], f"routed rows {r6[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)], f"an earlier rule-4 row changed its verdict against {r6[0]}")

    def test_red_rule4_r8_the_lead_of_a_launch_is_any_run_of_openers_and_plain_words(self):
        """r8: the opus rows (a markdown code span, `Re-run`, a word between the verb and the app; each with its `; run` / `, then run`
        twins) and the generated lead-wrapper x verb-form sweep refuse without a route of their own; the same rows with their own route
        pass. The accepted over-refusal (a harmless second call after a routed launch) refuses."""
        self.assertEqual(12, len(RULE4_R8_NAMED))
        for row in RULE4_R8_NAMED:
            self.assertIn(row, RULE4_R8_REFUSE)
        self.assertTrue(any("`" in t for t in RULE4_R8_NAMED) and any(t.startswith("Re-run ") for t in RULE4_R8_NAMED)
                        and any(t.startswith("Run the ") for t in RULE4_R8_NAMED), "the opus row shapes")
        self.assertEqual({"Run", "run", "Open", "open", "Launch", "Start", "Re-run", "Then run"}, set(RULE4_R8_VERBS))
        rows = list(RULE4_R8_REFUSE + RULE4_R8_OVERREFUSAL)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r8-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r8 rows the lint passed that it must refuse")
        rows = list(RULE4_R8_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r8-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r8 rows with every launcher routed that the lint refused")

    def test_rule4_r8_sweep_no_row_the_pre_change_master_refuses_passes_on_the_head(self):
        """The r8 Prevention check: the lead-wrapper x verb-form rows are GENERATED and judged against the pinned pre-change master. No row
        it refuses may pass on the head unless RULE4_R8_SWEEP_ALLOWED names it (empty). It does not skip once master carries this lint."""
        self.maxDiff = None
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r8-pin.ps1").write_text(pin[1], encoding="utf-8")
        texts = list(RULE4_R8_REFUSE + RULE4_R8_PASS + RULE4_R8_OVERREFUSAL)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r8-pin.ps1", texts, "rule4-r8-pin"), (LINT_PS1, texts, "rule4-r8-now")])
        old = dict(zip(texts, _verdicts(self.tmp / "rule4-r8-pin.ps1", texts)))
        new = dict(zip(texts, _verdicts(LINT_PS1, texts)))
        opened = [t for t in texts if old[t] > 0 and new[t] == 0 and t not in RULE4_R8_SWEEP_ALLOWED]
        self.assertEqual([], opened, f"rows {pin[0]} refuses that now pass: an unlisted refuse -> pass flip of the lead grammar")
        self.assertEqual([], [t for t, why in RULE4_R8_SWEEP_ALLOWED.items() if not why.strip()], "a sweep allow-list entry has no reason")
        self.assertEqual([], [t for t in RULE4_R8_PASS if old[t] > 0], f"routed rows {pin[0]} refuses: the ALLOW rows must be unchanged")
        for row in RULE4_R8_NAMED:
            self.assertGreater(old[row], 0, f"{pin[0]} passes the opus row: it is not a refuse -> pass flip")

    def test_rule4_r8_rows_are_red_on_the_r7_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: the opus rows PASS on the lint of the r7 head 03e7ae1b, and so do other sweep rows (wrapped and
        prefixed leads). Against that head nothing else moves: the routed rows keep passing and every earlier rule-4 row keeps its verdict."""
        self.maxDiff = None
        r7 = _rule4_r1_head_lint(RULE4_R7_PR_HEAD, "r7")
        (self.tmp / "rule4-r7-head.ps1").write_text(r7[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS + RULE4_R6_REFUSE + RULE4_R6_PASS
                                     + RULE4_R7_REFUSE + RULE4_R7_PASS))
        mine = list(RULE4_R8_REFUSE + RULE4_R8_PASS + RULE4_R8_OVERREFUSAL)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r7-head.ps1", earlier + mine, "rule4-r8-r7head"), (LINT_PS1, earlier + mine, "rule4-r8-r7now")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r7-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        for row in RULE4_R8_NAMED:
            self.assertEqual(0, old[row], f"{r7[0]} already refuses an opus row: not a RED row")
        red = [t for t in RULE4_R8_REFUSE if old[t] == 0]
        self.assertGreater(len(red), len(RULE4_R8_NAMED), "the sweep reaches past the named rows")
        self.assertTrue(any("`" in t for t in red) and any("Re-run" in t for t in red) and any(" the " in t for t in red), "the lead-wrapper and verb-form axes are RED")
        self.assertEqual([], [t for t in RULE4_R8_PASS if old[t] > 0], f"routed rows {r7[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)], f"an earlier rule-4 row changed its verdict against {r7[0]}")

    def test_red_rule4_r9_an_app_token_is_a_launch_decided_from_its_own_gap_whatever_stands_before_it(self):
        """r9 (CoS review 6230178238, B5; hub ruling): the five CoS families (an unquoted spaced path, an apostrophe word, a hyphenated
        word, punctuation in the lead, no verb right before the app) x six launch verbs x the three separators x two launcher twins refuse
        without a route of their own; the same rows with their own route pass. The 15 `<app> <clip><sep><routed script> on Bachelor.` rows
        (RULE4_R2_B_APP_REFUSE) are an accepted over-refusal and refuse: the first clause is an app launch with a clip and no route."""
        self.assertEqual(27, len(RULE4_R9_NAMED))
        for row in RULE4_R9_NAMED:
            self.assertIn(row, RULE4_R9_REFUSE)
        self.assertEqual({1, 2, 3, 4, 5}, set(RULE4_R9_FAMILY.values()), "the five CoS families")
        self.assertEqual(15, len(RULE4_R2_B_APP_REFUSE))
        rows = list(RULE4_R9_REFUSE + RULE4_R2_B_APP_REFUSE)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r9-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0], "r9 rows the lint passed that it must refuse")
        rows = list(RULE4_R9_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r9-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0], "r9 rows with every launcher routed that the lint refused")

    def test_rule4_r9_sweep_no_row_the_pre_change_master_refuses_passes_on_the_head(self):
        """The r9 sweep against the PINNED pre-change master with an EMPTY allow-list: the CoS families, their routed twins, the 15 named
        over-refusal rows and the seeded lead fuzz (RULE4_R9_FUZZ_ROWS rows, seed RULE4_R9_FUZZ_SEED). No row the pin refuses may pass on
        the head. It does not skip once master carries this lint."""
        self.maxDiff = None
        self.assertGreaterEqual(len(RULE4_R9_FUZZ_REFUSE), 3000, "the fuzz is at least a few thousand rows")
        self.assertEqual(len(RULE4_R9_FUZZ_REFUSE), len(set(RULE4_R9_FUZZ_REFUSE)))
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r9-pin.ps1").write_text(pin[1], encoding="utf-8")
        texts = list(RULE4_R9_REFUSE + RULE4_R9_PASS + RULE4_R2_B_APP_REFUSE + RULE4_R9_FUZZ_REFUSE + RULE4_R9_FUZZ_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r9-pin.ps1", texts, "rule4-r9-pin"), (LINT_PS1, texts, "rule4-r9-now")])
        old = dict(zip(texts, _verdicts(self.tmp / "rule4-r9-pin.ps1", texts)))
        new = dict(zip(texts, _verdicts(LINT_PS1, texts)))
        opened = [t for t in texts if old[t] > 0 and new[t] == 0 and t not in RULE4_R9_SWEEP_ALLOWED]
        self.assertEqual([], opened[:20], f"{len(opened)} row(s) {pin[0]} refuses that now pass: an unlisted refuse -> pass flip of the lead")
        self.assertEqual([], [t for t, why in RULE4_R9_SWEEP_ALLOWED.items() if not why.strip()], "a sweep allow-list entry has no reason")
        self.assertEqual([], [t for t in RULE4_R9_PASS + RULE4_R9_FUZZ_PASS if old[t] > 0], f"routed rows {pin[0]} refuses: the ALLOW rows must be unchanged")
        for row in RULE4_R9_NAMED:
            self.assertGreater(old[row], 0, f"{pin[0]} passes a CoS row: it is not a refuse -> pass flip")
        # the fuzz refuses by construction: the first call has no route of its own, whatever stands in front of it
        self.assertEqual([], [t for t in RULE4_R9_FUZZ_REFUSE if new[t] == 0][:20], "fuzz rows with no route of their own that the head passes")
        self.assertEqual([], [t for t in RULE4_R9_FUZZ_PASS if new[t] > 0][:20], "fuzz rows with a route on every launcher that the head refuses")

    def test_rule4_r9_rows_are_red_on_the_r8_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: the CoS rows, the 15 named rows and a large part of the fuzz PASS on the lint of the r8 head
        d30d1365 (and so does every family). Against that head nothing else moves: the routed rows keep passing and every earlier
        rule-4 row keeps its verdict."""
        self.maxDiff = None
        r8 = _rule4_r1_head_lint(RULE4_R8_PR_HEAD, "r8")
        (self.tmp / "rule4-r8-head.ps1").write_text(r8[1], encoding="utf-8")
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r9-pin2.ps1").write_text(pin[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS + RULE4_R6_REFUSE + RULE4_R6_PASS
                                     + RULE4_R7_REFUSE + RULE4_R7_PASS + RULE4_R8_REFUSE + RULE4_R8_PASS + RULE4_R8_OVERREFUSAL))
        mine = list(RULE4_R9_REFUSE + RULE4_R9_PASS + RULE4_R2_B_APP_REFUSE + RULE4_R9_FUZZ_REFUSE + RULE4_R9_FUZZ_PASS)
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r8-head.ps1", earlier + mine, "rule4-r9-r8head"), (LINT_PS1, earlier + mine, "rule4-r9-r8now"),
                                    (self.tmp / "rule4-r9-pin2.ps1", mine, "rule4-r9-pin2")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r8-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        pinned = dict(zip(mine, _verdicts(self.tmp / "rule4-r9-pin2.ps1", mine)))
        for row in RULE4_R9_NAMED + RULE4_R2_B_APP_REFUSE:
            self.assertEqual(0, old[row], f"{r8[0]} already refuses a CoS / named row: not a RED row")
        red = [t for t in RULE4_R9_REFUSE if old[t] == 0]
        self.assertEqual({1, 2, 3, 4, 5}, {RULE4_R9_FAMILY[t] for t in red if t in RULE4_R9_FAMILY}, "every CoS family has RED rows")
        fuzz_red = [t for t in RULE4_R9_FUZZ_REFUSE if old[t] == 0 and pinned[t] > 0]
        self.assertGreaterEqual(len(fuzz_red), 100, f"the fuzz reaches the lead holes: {len(fuzz_red)} row(s) the pin refuses and {r8[0]} passes")
        self.assertEqual([], [t for t in RULE4_R9_PASS + RULE4_R9_FUZZ_PASS if old[t] > 0], f"routed rows {r8[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)][:20], f"an earlier rule-4 row changed its verdict against {r8[0]}")

    def test_red_rule4_r10_a_semicolon_between_the_app_argument_and_its_mode_never_hides_the_launch(self):
        """r10 (CoS review 6230713095, B6; hub ruling): an app call with an argument is scored whenever the sentence holds a playback mode
        flag anywhere, so `<app> <clip>; add <mode>.` must carry its own route. The eight CoS rows, the tail grid (what stands between the
        app's argument and the mode: `;`, `; then`, `;` with no space, ` ; `, a later clause with a verb, a negated later clause, a later
        routed run), the no-argument form (the soft note) and the tail-axis fuzz refuse; the same calls with their own route pass; a
        route glued to the `;` (`on Bachelor;add`) is no route and refuses."""
        self.assertEqual(8, len(RULE4_R10_NAMED))
        self.assertGreaterEqual(len(RULE4_R10_FUZZ_REFUSE), 2000, "the tail fuzz is at least a couple of thousand rows")
        self.assertEqual(len(RULE4_R10_FUZZ_REFUSE), len(set(RULE4_R10_FUZZ_REFUSE)))
        self.assertTrue(RULE4_R10_GLUED_ROUTE and RULE4_R10_NOARG and RULE4_R10_GRID_ROUTED)
        rows = list(dict.fromkeys(RULE4_R10_REFUSE + RULE4_R10_FUZZ_REFUSE + RULE4_R10_GLUED_ROUTE))
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r10-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0][:20], "r10 rows the lint passed that it must refuse")
        rows = list(dict.fromkeys(RULE4_R10_GRID_ROUTED + RULE4_R10_NOARG_ROUTED + RULE4_R10_FUZZ_PASS + RULE4_R10_MENTION_PASS))
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-r10-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0][:20],
                         "r10 rows with a route on the app call (or a bare app mention before a routed launch) that the lint refused")

    def test_rule4_r10_sweep_no_row_the_pin_or_master_refuses_passes_on_the_head(self):
        """The r10 sweep against the PINNED pre-change master (and against the current baseline ref, when it still differs from the head)
        with an EMPTY allow-list: the CoS rows, the tail grid, the no-argument form, the routed and glued twins, the 15 named over-refusal
        rows and the tail-axis fuzz (RULE4_R10_FUZZ_ROWS rows, seed RULE4_R10_FUZZ_SEED). No row the pin refuses may pass on the head. It
        does not skip once master carries this lint."""
        self.maxDiff = None
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r10-pin.ps1").write_text(pin[1], encoding="utf-8")
        texts = list(dict.fromkeys(RULE4_R10_REFUSE + RULE4_R10_GRID_ROUTED + RULE4_R10_GLUED_ROUTE + RULE4_R10_NOARG_ROUTED + RULE4_R10_MENTION_PASS
                                   + RULE4_R2_B_APP_REFUSE + RULE4_R10_FUZZ_REFUSE + RULE4_R10_FUZZ_PASS))
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r10-pin.ps1", texts, "rule4-r10-pin"), (LINT_PS1, texts, "rule4-r10-now")])
        old = dict(zip(texts, _verdicts(self.tmp / "rule4-r10-pin.ps1", texts)))
        new = dict(zip(texts, _verdicts(LINT_PS1, texts)))
        opened = [t for t in texts if old[t] > 0 and new[t] == 0 and t not in RULE4_R10_SWEEP_ALLOWED]
        self.assertEqual([], opened[:20], f"{len(opened)} row(s) {pin[0]} refuses that now pass: an unlisted refuse -> pass flip of the tail")
        self.assertEqual([], [t for t, why in RULE4_R10_SWEEP_ALLOWED.items() if not why.strip()], "a sweep allow-list entry has no reason")
        self.assertEqual([], [t for t in RULE4_R10_GRID_ROUTED + RULE4_R10_NOARG_ROUTED + RULE4_R10_MENTION_PASS + RULE4_R10_FUZZ_PASS if old[t] > 0][:20],
                         f"routed rows {pin[0]} refuses: the ALLOW rows must be unchanged")
        for row in RULE4_R10_NAMED + RULE4_R10_GRID:
            self.assertGreater(old[row], 0, f"{pin[0]} passes a CoS / grid row: it is not a refuse -> pass flip")
        # a route glued to the `;` is no route on the pin either: the head agrees with it row for row
        self.assertEqual([], [t for t in RULE4_R10_GLUED_ROUTE if (old[t] > 0) != (new[t] > 0)][:20], "glued-route rows where the pin and the head disagree")
        # the no-argument form is a tightening: the head refuses every row, the pin does not
        self.assertTrue(any(old[t] == 0 for t in RULE4_R10_NOARG), "the no-argument tightening is a flip against the pin (the pin passes some of it)")
        # the fuzz refuses by construction: the app call has no route of its own, whatever stands in front of it or after it
        self.assertEqual([], [t for t in RULE4_R10_FUZZ_REFUSE if new[t] == 0][:20], "tail fuzz rows with no route of their own that the head passes")
        base = _baseline_lint_source()
        if base is not None and base[1].replace("\r\n", "\n") != LINT_PS1.read_text(encoding="utf-8").replace("\r\n", "\n"):
            (self.tmp / "rule4-r10-master.ps1").write_text(base[1], encoding="utf-8")
            rows = list(dict.fromkeys(RULE4_R10_NAMED + RULE4_R10_GRID + RULE4_R10_GRID_ROUTED))
            _prefetch_counts(self.tmp, [(self.tmp / "rule4-r10-master.ps1", rows, "rule4-r10-master")])
            master = dict(zip(rows, _verdicts(self.tmp / "rule4-r10-master.ps1", rows)))
            self.assertEqual([], [t for t in rows if master[t] > 0 and new[t] == 0][:20], f"rows {base[0]} refuses that now pass")

    def test_rule4_r10_rows_are_red_on_the_r9_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: the CoS rows, the tail grid, the no-argument form and the tail fuzz all PASS on the lint of the r9
        head 96cdd148 (the app gap stops at `;`, the sentence holds no direct launch, nothing is scored), and the pin refuses the CoS
        rows. Against that head nothing else moves: the routed rows keep passing and every earlier rule-4 row keeps its verdict."""
        self.maxDiff = None
        r9 = _rule4_r1_head_lint(RULE4_R9_PR_HEAD, "r9")
        (self.tmp / "rule4-r9-head.ps1").write_text(r9[1], encoding="utf-8")
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        (self.tmp / "rule4-r10-pin2.ps1").write_text(pin[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS + RULE4_R6_REFUSE + RULE4_R6_PASS
                                     + RULE4_R7_REFUSE + RULE4_R7_PASS + RULE4_R8_REFUSE + RULE4_R8_PASS + RULE4_R8_OVERREFUSAL
                                     + RULE4_R9_REFUSE + RULE4_R9_PASS + RULE4_R2_B_APP_REFUSE + RULE4_R9_FUZZ_REFUSE + RULE4_R9_FUZZ_PASS))
        mine = list(dict.fromkeys(RULE4_R10_REFUSE + RULE4_R10_GRID_ROUTED + RULE4_R10_GLUED_ROUTE + RULE4_R10_NOARG_ROUTED + RULE4_R10_MENTION_PASS
                                  + RULE4_R10_FUZZ_REFUSE + RULE4_R10_FUZZ_PASS))
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-r9-head.ps1", earlier + mine, "rule4-r10-r9head"), (LINT_PS1, earlier + mine, "rule4-r10-r9now"),
                                    (self.tmp / "rule4-r10-pin2.ps1", mine, "rule4-r10-pin2")])
        old = dict(zip(earlier + mine, _verdicts(self.tmp / "rule4-r9-head.ps1", earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        pinned = dict(zip(mine, _verdicts(self.tmp / "rule4-r10-pin2.ps1", mine)))
        for row in RULE4_R10_NAMED + RULE4_R10_NOARG:
            self.assertEqual(0, old[row], f"{r9[0]} already refuses a CoS / no-argument row: not a RED row")
        for row in RULE4_R10_NAMED:
            self.assertGreater(pinned[row], 0, f"{pin[0]} passes a CoS row: it would be a tightening, not a parity restore")
        self.assertEqual([], [t for t in RULE4_R10_GRID if old[t] > 0][:20], f"grid rows {r9[0]} already refuses: not RED rows")
        fuzz_red = [t for t in RULE4_R10_FUZZ_REFUSE if old[t] == 0 and pinned[t] > 0]
        self.assertGreaterEqual(len(fuzz_red), 1000, f"the tail fuzz reaches the hole: {len(fuzz_red)} row(s) the pin refuses and {r9[0]} passes")
        self.assertEqual([], [t for t in RULE4_R10_FUZZ_REFUSE if old[t] > 0][:20], f"tail fuzz rows {r9[0]} already refuses")
        self.assertEqual([], [t for t in RULE4_R10_GRID_ROUTED + RULE4_R10_NOARG_ROUTED + RULE4_R10_MENTION_PASS + RULE4_R10_FUZZ_PASS if old[t] > 0],
                         f"routed rows {r9[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in RULE4_R10_GLUED_ROUTE if old[t] > 0], f"glued-route rows {r9[0]} refuses: they open only because of the hole")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)][:20], f"an earlier rule-4 row changed its verdict against {r9[0]}")

    def test_red_rule4_split_an_orphan_mode_flag_and_a_code_span_token_never_hide_the_launch(self):
        """NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (CoS review 6231429063 soft notes; amend (a) of the #465 r10 keys): an app call whose
        mode flag stands in the ADJACENT sentence of its block (`Run <app> <clip>. Add <mode>.`, either order, and the no-argument twin) and
        an app or script token in a code span closed right after it (``Run `<app>` <mode>.``) refuse; the same calls with their own route
        pass, and so do the controls: the app across two sentences with no mode flag, a code span with no mode flag, a flag a routed launch
        holds, a slash list in a sentence of its own, a heading between the call and the flag."""
        self.assertEqual(5, len(RULE4_SPLIT_NAMED))
        self.assertTrue(RULE4_SPLIT_GRID and RULE4_SPLIT_NOARG and RULE4_SPLIT_CODESPAN and RULE4_SPLIT_SLASH_GUARDS and RULE4_SPLIT_SPAN_GUARDS)
        rows = list(dict.fromkeys(RULE4_SPLIT_REFUSE + RULE4_SPLIT_SLASH_GUARDS + RULE4_SPLIT_SPAN_GUARDS))
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-split-refuse")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n == 0][:20], "split / code-span rows the lint passed that it must refuse")
        rows = list(RULE4_SPLIT_PASS)
        counts = _json_counts(LINT_PS1, rows, self.tmp, "rule4-split-pass")
        self.assertEqual([], [t for t, n in zip(rows, counts) if n > 0][:20], "routed twins and mention controls the lint refused")

    def test_rule4_split_sweep_is_refuse_only_against_the_pin(self):
        """The split / code-span sweep against the PINNED pre-change master, with an EMPTY allow-list: no row the pin refuses passes on the
        head; every RED row passes on the pin (a tightening, never a parity flip); every routed twin and control passes on the pin too.
        Amend (b), kept fail-closed: the slash rows pass on the pin and refuse on the head. It does not skip once master carries this lint."""
        self.maxDiff = None
        pin = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master", moot_once_master_carries_it=False)
        path = self.tmp / "rule4-split-pin.ps1"
        path.write_text(pin[1], encoding="utf-8")
        texts = list(dict.fromkeys(RULE4_SPLIT_REFUSE + RULE4_SPLIT_PASS + RULE4_SPLIT_SLASH_GUARDS + RULE4_SPLIT_SPAN_GUARDS))
        _prefetch_counts(self.tmp, [(path, texts, "rule4-split-pin"), (LINT_PS1, texts, "rule4-split-now")])
        old = dict(zip(texts, _verdicts(path, texts)))
        new = dict(zip(texts, _verdicts(LINT_PS1, texts)))
        self.assertEqual([], [t for t in texts if old[t] > 0 and new[t] == 0][:20], f"rows {pin[0]} refuses that now pass")
        self.assertEqual([], [t for t in RULE4_SPLIT_REFUSE if old[t] > 0][:20], f"{pin[0]} refuses a RED row: it would be a parity restore, not a tightening")
        self.assertEqual([], [t for t in RULE4_SPLIT_PASS if old[t] > 0][:20], f"routed twins or controls {pin[0]} refuses")
        self.assertEqual([], [t for t in RULE4_SPLIT_SLASH_GUARDS if old[t] > 0 or new[t] == 0][:20],
                         "amend (b) rows: the pin passes them and the head keeps them refused (mirroring the slash guard would open them)")

    def test_rule4_split_rows_are_red_on_the_base_head_and_every_earlier_row_keeps_its_verdict(self):
        """RED proof kept in the suite: every split / code-span RED row PASSES on the lint of RULE4_SPLIT_BASE_HEAD (fork/master when this card
        branched), and the guards (amend (b), the double code span) refuse there already. Against that head nothing else moves: the routed
        twins and controls keep passing and every earlier rule-4 row keeps its verdict. Skips once master carries this lint."""
        self.maxDiff = None
        base = _rule4_r1_head_lint(RULE4_SPLIT_BASE_HEAD, "split base")
        path = self.tmp / "rule4-split-base.ps1"
        path.write_text(base[1], encoding="utf-8")
        earlier = list(dict.fromkeys(RULE4_R2_REFUSE + RULE4_R2_GUARDS + RULE4_SECOND_LAUNCHER_REFUSE + RULE4_SECOND_LAUNCHER_GUARDS
                                     + RULE4_R2_PASS + RULE4_BOTH_ROUTED_PASS + RULE4_R4_REFUSE + RULE4_R4_PASS + RULE4_R6_REFUSE + RULE4_R6_PASS
                                     + RULE4_R7_REFUSE + RULE4_R7_PASS + RULE4_R8_REFUSE + RULE4_R8_PASS + RULE4_R8_OVERREFUSAL
                                     + RULE4_R9_REFUSE + RULE4_R9_PASS + RULE4_R2_B_APP_REFUSE + RULE4_R9_FUZZ_REFUSE + RULE4_R9_FUZZ_PASS
                                     + RULE4_R10_REFUSE + RULE4_R10_GRID_ROUTED + RULE4_R10_GLUED_ROUTE + RULE4_R10_NOARG_ROUTED
                                     + RULE4_R10_MENTION_PASS + RULE4_R10_FUZZ_REFUSE + RULE4_R10_FUZZ_PASS))
        mine = list(dict.fromkeys(RULE4_SPLIT_REFUSE + RULE4_SPLIT_PASS + RULE4_SPLIT_SLASH_GUARDS + RULE4_SPLIT_SPAN_GUARDS))
        _prefetch_counts(self.tmp, [(path, earlier + mine, "rule4-split-base"), (LINT_PS1, earlier + mine, "rule4-split-base-now")])
        old = dict(zip(earlier + mine, _verdicts(path, earlier + mine)))
        new = dict(zip(earlier + mine, _verdicts(LINT_PS1, earlier + mine)))
        self.assertEqual([], [t for t in RULE4_SPLIT_REFUSE if old[t] > 0][:20], f"{base[0]} already refuses a split / code-span row: not a RED row")
        self.assertEqual([], [t for t in RULE4_SPLIT_SLASH_GUARDS + RULE4_SPLIT_SPAN_GUARDS if old[t] == 0][:20], f"guards {base[0]} passes")
        self.assertEqual([], [t for t in RULE4_SPLIT_PASS if old[t] > 0][:20], f"routed twins or controls {base[0]} refuses: the ALLOW rows must be unchanged")
        self.assertEqual([], [t for t in earlier if (old[t] > 0) != (new[t] > 0)][:20], f"an earlier rule-4 row changed its verdict against {base[0]}")

    def test_rule4_every_quote_class_holds_every_character_its_comment_claims(self):
        """r9 (CoS Prevention, the B4 root cause): the EVALUATED patterns, not their source, hold the quote characters their comments claim.
        Static guard: evaluated-only for the delimiter escape (see RULE4_BACKTICK_ESCAPES), because a backtick before `"` is also the one
        legitimate escape in a double-quoted pattern (six strings use it), so the source form cannot tell a meant backtick from an escape;
        every other single backtick before a bracket or an apostrophe in a double-quoted string is refused unless named."""
        self.assertEqual([], _quote_class_problems(LINT_PS1, RULE4_QUOTE_CLAIMS, self.tmp, "quote-now"))
        literals = _lint_pattern_probe(LINT_PS1, ("appStop",), self.tmp, "quote-static")["dq"]
        self.assertGreater(len(literals), 20, "the double-quoted literals of the lint were read")
        stray = [(lit[:60], hit) for lit in literals for hit in _single_backticks_before_bracket_or_quote(lit)
                 if lit not in RULE4_BACKTICK_ESCAPES]
        self.assertEqual([], stray, "a single backtick before [ ] ( ) or ' inside a double-quoted pattern string escapes that character")
        self.assertEqual([], [k for k, why in RULE4_BACKTICK_ESCAPES.items() if not why.strip()], "a named backtick escape has no reason")

    def test_rule4_the_quote_class_pin_bites_on_a_dropped_backtick_and_a_stray_escape(self):
        """RED/GREEN proof kept in the suite: the r7 head 03e7ae1b (its app-token classes lack the backtick the r8 comment claims) fails the
        pin; the r8 head d30d1365 (the fix, with the lead pieces) passes it; the static scanner flags a single backtick before a bracket
        or an apostrophe and nothing else."""
        r7 = _rule4_r1_head_lint(RULE4_R7_PR_HEAD, "r7")
        (self.tmp / "quote-r7.ps1").write_text(r7[1], encoding="utf-8")
        problems = _quote_class_problems(self.tmp / "quote-r7.ps1", {k: v for k, v in RULE4_QUOTE_CLAIMS.items() if k in ("appStop", "clipLaunch")}, self.tmp, "quote-r7")
        self.assertTrue(any(p.startswith("appStop: class") for p in problems) and any(p.startswith("clipLaunch: class") for p in problems),
                        f"{r7[0]} must fail the pin on the dropped backtick of both app-token patterns: {problems}")
        r8 = _rule4_r1_head_lint(RULE4_R8_PR_HEAD, "r8")
        (self.tmp / "quote-r8.ps1").write_text(r8[1], encoding="utf-8")
        self.assertEqual([], _quote_class_problems(self.tmp / "quote-r8.ps1", RULE4_QUOTE_CLAIMS_R8, self.tmp, "quote-r8"))
        self.assertEqual(["`'"], _single_backticks_before_bracket_or_quote('"[a`\'b]"'))
        self.assertEqual(["`]"], _single_backticks_before_bracket_or_quote('"[a`]"'))
        self.assertEqual([], _single_backticks_before_bracket_or_quote('"[&(\'`"``]*"'))
        self.assertEqual([], _single_backticks_before_bracket_or_quote('"``[x]"'))

    def test_rule4_the_refuse_rows_are_red_on_the_baseline(self):
        """RED proof kept in the suite: every second-launcher row passes the lint of RULE4_PRE_CHANGE_MASTER, the master this PR branched
        from (its rule 4 read only the first launcher occurrence).

        r4b (CoS Improvement 6224545625): the proof is judged against that PINNED pre-change commit, never against fork/master or
        HUB_VM_LINT_BASELINE_REF. Once this PR merges those refs carry the change, so the next lint PR (whose lint differs from master's
        by one byte) failed here with 'already refuses: not a RED row'; only byte-identity used to skip. If the pinned baseline ever
        refuses EVERY RED row it carries the change and is no RED baseline: the test skips with that reason instead of failing. The pin
        never changes, so that skip can only fire in a broken clone or after a history rewrite (CoS nit on 469e513d); it is a guard, not a path.

        Retirement: the pin never moves (re-pinning it to a later master would make it carry the change). The test is deleted, not
        re-pinned, when the rule-4 catalogue retires; the candidate verdicts stay pinned by test_red_rule4_* either way."""
        self.maxDiff = None
        base = _rule4_r1_head_lint(RULE4_PRE_CHANGE_MASTER, "pre-change master")
        (self.tmp / "rule4-master.ps1").write_text(base[1], encoding="utf-8")
        rows = list(RULE4_SECOND_LAUNCHER_REFUSE)
        # one pwsh pass over the refuse, guard and allow rows together
        _prefetch_counts(self.tmp, [(self.tmp / "rule4-master.ps1", rows + list(RULE4_SECOND_LAUNCHER_GUARDS) + list(RULE4_BOTH_ROUTED_PASS), "rule4-master")])
        counts = _json_counts(self.tmp / "rule4-master.ps1", rows, self.tmp, "rule4-red")
        refused = [t for t, n in zip(rows, counts) if n > 0]
        if rows and len(refused) == len(rows):
            self.skipTest(f"{base[0]} already refuses every RED row: it carries the change, so it is no RED baseline")
        self.assertEqual([], refused, f"rows {base[0]} already refuses: not a RED row, move it to the guards")
        guards = list(RULE4_SECOND_LAUNCHER_GUARDS)
        counts = _json_counts(self.tmp / "rule4-master.ps1", guards, self.tmp, "rule4-guards")
        self.assertEqual([], [t for t, n in zip(guards, counts) if n == 0], f"guard rows {base[0]} passes: they belong in the RED rows")
        allow = list(RULE4_BOTH_ROUTED_PASS)
        counts = _json_counts(self.tmp / "rule4-master.ps1", allow, self.tmp, "rule4-allow")
        self.assertEqual([], [t for t, n in zip(allow, counts) if n > 0], f"both-routed rows {base[0]} refuses: the ALLOW rows must be unchanged")

    def test_a_1mb_heading_free_prompt_completes_in_bounded_time(self):
        """r10 (opus r9 hardening HUB-VM-LINT-BLOCKTAIL-QUADRATIC-1): r9 copied the rest of the block per item, O(n^2) on a large
        heading-free prompt. ~1 MB of prose with venue-routed `locally` sentences, grammar-clean follow-ups and handling follow-ups,
        no heading anywhere, must lint in under 10 s."""
        parts: list[str] = []
        size = 0
        i = 0
        while size < 1_000_000:
            i += 1
            if i % 40 == 0:
                piece = "Run playback locally on Bachelor through the venue chain. "
            elif i % 40 in (1, 2):
                piece = "Then on Ultra-Magnus, never here. "
            else:
                piece = f"Step {i} reads the log file and records the checksum in the summary table. "
            if i % 7 == 0:
                piece += "\n"
            parts.append(piece)
            size += len(piece)
        parts.append("Finally the hub reads the summary table.\n")
        src = self.tmp / "big.txt"
        src.write_text("".join(parts), encoding="utf-8")
        probe = self.tmp / "big-probe.ps1"
        _write_probe(
            probe,
            ". " + _psq(LINT_PS1) + "\n"
            "$t = [System.IO.File]::ReadAllText(" + _psq(src) + ")\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "$f = @(Get-LocalPlaybackPromptFindings -Text $t)\n"
            "$sw.Stop()\n"
            "ConvertTo-Json -InputObject @{ seconds = $sw.Elapsed.TotalSeconds; findings = $f.Count; length = $t.Length } -Compress\n",
        )
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, text=True, timeout=300)
        self.assertEqual(0, done.returncode, done.stderr)
        out = json.loads(done.stdout.strip())
        self.assertGreaterEqual(out["length"], 1_000_000)
        # every venue sentence is followed, in the same block, by prose outside the grammar: each one refuses
        self.assertEqual(sum(1 for k in range(1, i + 1) if k % 40 == 0), out["findings"])
        self.assertLess(out["seconds"], 10.0, f"a 1 MB heading-free prompt took {out['seconds']:.1f} s")

    def test_r11_a_1mb_block_of_distinct_earlier_launch_items_is_bounded_and_fails_closed(self):
        """r11b / r12: the earlier-item scan is one forward pass of the closed head grammar over the block (no memo, no cap, no per-item
        clause analysis). ~1 MB of DISTINCT items with unlisted words, no heading, then one venue-routed `locally`: it must lint in
        under 10 s and, the head being dirty, refuse that one sentence."""
        lines: list[str] = []
        size = 0
        i = 0
        while size < 1_000_000:
            i += 1
            line = f"Step {i} runs the arms on Bachelor. Step {i} records the checksum in the table. "
            lines.append(line)
            size += len(line)
        lines.append("Run playback locally on Bachelor through the venue chain.\n")
        src = self.tmp / "big-head.txt"
        src.write_text("".join(lines), encoding="utf-8")
        probe = self.tmp / "big-head-probe.ps1"
        _write_probe(
            probe,
            ". " + _psq(LINT_PS1) + "\n"
            "$t = [System.IO.File]::ReadAllText(" + _psq(src) + ")\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "$f = @(Get-LocalPlaybackPromptFindings -Text $t)\n"
            "$sw.Stop()\n"
            "ConvertTo-Json -InputObject @{ seconds = $sw.Elapsed.TotalSeconds; findings = $f.Count; length = $t.Length } -Compress\n",
        )
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, text=True, timeout=300)
        self.assertEqual(0, done.returncode, done.stderr)
        out = json.loads(done.stdout.strip())
        self.assertGreaterEqual(out["length"], 1_000_000)
        self.assertEqual(1, out["findings"])
        self.assertLess(out["seconds"], 10.0, f"a 1 MB heading-free prompt with distinct launch items took {out['seconds']:.1f} s")

    # Soft, pre-existing over-refusal (refused on master and on r1b): `locally` sits in a clause that copies a log, not in the clause that
    # launches playback. Exempting it needs a handling-verb list, and a list opens "Copy the clip locally and run playback." (the incident
    # shape), so r2 records it as a hardening row. Marked expectedFailure: fixing it flips this to an unexpected success and the suite
    # then asks for the decorator to be removed and the row moved into CLAUSE_MUST_PASS.
    @unittest.expectedFailure
    def test_hardening_a_log_copied_locally_after_a_venue_run_is_not_a_launch(self):
        self.assertEqual([], self._findings("Run playback through the venue chain and copy the log locally."))

    def test_the_binding_block_is_removed_only_up_to_the_next_heading(self):
        text = f"## NO LOCAL PLAYBACK\nNever do it.\n## STEPS\nRun the arms locally with {APP}.\n"
        self.assertTrue(self._findings(text), "a real instruction AFTER the binding block must still be caught")

    def test_hub_host_decision(self):
        probe = self.tmp / "host.ps1"
        _write_probe(
            probe,
            ". " + _psq(LINT_PS1) + "\n"
            "$o = [ordered]@{}\n"
            "$o.hub = Test-HubHost -ComputerName 'VIRTUAL-TEN'\n"
            "$o.hubLower = Test-HubHost -ComputerName 'virtual-ten'\n"
            "$o.bachelor = Test-HubHost -ComputerName 'BACHELOR'\n"
            "$o.um = Test-HubHost -ComputerName 'ULTRA-MAGNUS'\n"
            "$o.partial = Test-HubHost -ComputerName 'VIRTUAL-TEN-2'\n"
            "$o.empty = Test-HubHost -ComputerName ''\n"
            "$env:MLVAPP_HUB_PLAYBACK_CI_FIXTURE = '1'\n"
            "$o.truthy = Test-HubHost -ComputerName 'VIRTUAL-TEN'\n"
            "$env:MLVAPP_HUB_PLAYBACK_CI_FIXTURE = ' CI_FIXTURE_ONLY '\n"
            "$o.padded = Test-HubHost -ComputerName 'VIRTUAL-TEN'\n"
            "$env:MLVAPP_HUB_PLAYBACK_CI_FIXTURE = 'CI_FIXTURE_ONLY'\n"
            "$o.override = Test-HubHost -ComputerName 'VIRTUAL-TEN'\n"
            "$o | ConvertTo-Json -Compress\n",
        )
        env = {k: v for k, v in os.environ.items() if k != "MLVAPP_HUB_PLAYBACK_CI_FIXTURE"}
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, text=True, timeout=120, env=env)
        self.assertEqual(0, done.returncode, done.stderr)
        self.assertEqual(
            {"hub": True, "hubLower": True, "bachelor": False, "um": False, "partial": False, "empty": False, "truthy": True, "padded": True, "override": False},
            json.loads(done.stdout.strip()),
        )

    def test_red_a_prompt_naming_the_current_hub_as_the_place_to_play_is_refused(self):
        # adversary A1/A2 on 76728e64: "on PC-Mini3" must read like "on Virtual-Ten" -- a local-host marker, in any case.
        for text in ("Run playback on PC-Mini3.", "Run playback on pc-mini3.", "Run the arms on PC-MINI3 with the clip.",
                     "Run playback on Virtual-Ten."):
            with self.subTest(text=text):
                self.assertTrue(self._findings(text), text)
        for text in ("Run playback on Bachelor.", "Run playback on Ultra-Magnus.", "Run playback on PC-Mini2."):
            with self.subTest(text=text):
                self.assertEqual([], self._findings(text), text)

    def test_hub_host_decision_for_the_current_hub_pc_mini3(self):
        # HUB-HOSTS-ADD-PC-MINI3-1: PC-MINI3's COMPUTERNAME is spelled 'PC-Mini3'; Windows computer names are case-insensitive.
        probe = self.tmp / "host-mini3.ps1"
        _write_probe(
            probe,
            ". " + _psq(LINT_PS1) + "\n"
            "$o = [ordered]@{}\n"
            "$o.mixed = Test-HubHost -ComputerName 'PC-Mini3'\n"
            "$o.upper = Test-HubHost -ComputerName 'PC-MINI3'\n"
            "$o.lower = Test-HubHost -ComputerName 'pc-mini3'\n"
            "$o.padded = Test-HubHost -ComputerName ' PC-Mini3 '\n"
            "$o.sibling = Test-HubHost -ComputerName 'PC-Mini2'\n"
            "$o.partial = Test-HubHost -ComputerName 'PC-Mini3-2'\n"
            "$o.virtualTen = Test-HubHost -ComputerName 'Virtual-Ten'\n"
            "$o.bachelor = Test-HubHost -ComputerName 'Bachelor'\n"
            "$o.um = Test-HubHost -ComputerName 'Ultra-Magnus'\n"
            "$env:MLVAPP_HUB_PLAYBACK_CI_FIXTURE = 'CI_FIXTURE_ONLY'\n"
            "$o.override = Test-HubHost -ComputerName 'PC-Mini3'\n"
            "$o | ConvertTo-Json -Compress\n",
        )
        env = {k: v for k, v in os.environ.items() if k != "MLVAPP_HUB_PLAYBACK_CI_FIXTURE"}
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, text=True, timeout=120, env=env)
        self.assertEqual(0, done.returncode, done.stderr)
        self.assertEqual(
            {"mixed": True, "upper": True, "lower": True, "padded": True, "sibling": False, "partial": False, "virtualTen": True,
             "bachelor": False, "um": False, "override": False},
            json.loads(done.stdout.strip()),
        )


@requires_pwsh
class CompileStepAndReadMentionTests(unittest.TestCase):
    """LOCAL-PLAYBACK-LINT-COMPILE-WORD-FP-1 (C1) and LOCAL-PLAYBACK-LINT-PARAM-MENTION-FP-1 (C2): two false positives of the prompt lint.

    C1 -- the WARM-RUN-CHROMA-SMOOTH-PARITY-1 design prompt (design-WARM-RUN-CHROMA-SMOOTH-PARITY-1-20261019T1015Z/opus-001.last.txt:192) said
    "..., assemble locally (-j2), stage to Bachelor, stage the smoke runner, then run" and the chains on the next line. `locally` there is the
    adverb of a COMPILE step; the lint read it as run-playback-locally and the producer was refused three times. A `locally` marker whose
    own comma piece is a compile step (a listed compile verb, no launch verb in its clause) is not a launch -- but ONLY when no other clause
    of the sentence launches anything except a venue chain / leg (DriveObjects) or a bare launch verb at the end of its line.

    C2 -- review-pr522-keys-r1-20261019T1835Z/key-prompt-sol.md:9 asked a key seat to "Confirm from the runner (<launcher> -PlaybackProcessing
    ValidateSet), the wrapper splat ...". Rule 4 read a tracked launcher named with a parameter as a direct launch, and both r1 key seats were
    refused before reserve. A launcher + parameter mention INSIDE a parenthetical that a read-only verb (ReadOnlyVerbs) introduces, in a
    sentence with no launch verb, is not a launch. The call operator, an explicit relative path, `pwsh -File` and any word but a listed one
    between the parenthesis and the launcher keep it a launch.

    r3 (sol r2 CHANGES_REQUESTED on 31e0d567): C1 exempted on the launch verb ALONE, so a line break between the verb and its app / smoke
    object hid the launch; C2 took a read-only word as enough to exempt an invocation that passes a value and says it calls the launcher on
    this host. A bare verb now drives only when the NEXT line opens with a DriveObjects word (no launch verb, no rule trigger), and a mention
    must name the parameter's declaration (MentionParamWords) in a sentence with no InvokeWords word and no locally / host / here marker.
    The r1 negative c1-real-line (the verb with no next line) now refuses: its object is missing, and the safety floor wins.

    Every row names its card; the negatives (must pass) and the safety-floor positives (must still be refused) are ONE table each."""

    LAUNCHER = SMOKE_SCRIPT
    PARAM = LAUNCHER + " -PlaybackProcessing "
    C2_REAL = (f"Confirm from the runner ({PARAM}ValidateSet), the wrapper splat (compare-output-budget.ps1) and the app "
               "(MainWindow::selectedPlaybackProcessingLabel) that \"subset\" is the mode the wb_locked profile intended (no receipt), "
               "and that no other profile changes meaning.")
    C1_REAL_LINE = "Ultra-Magnus (DLL_PAIR_OK SOURCE=<head>), assemble locally (-j2), stage to Bachelor, stage the smoke runner, then run"
    C1_REAL_PARAGRAPH = ("No .cu changed, but a DLL pair is bound to the head sha: run the pair on\n" + C1_REAL_LINE
                         + "\nthe chains with a detached driver copied from venue-wrd1b.ps1 (read-only queue gate waiting for an EMPTY queue).")

    # (label, text): the lint must return NO finding.
    MUST_PASS = (
        ("c1-real-paragraph", C1_REAL_PARAGRAPH),
        ("c1-next-line-venue-chains", "Build MLVApp locally, stage the smoke runner to Bachelor, then run\nthe venue chains on Bachelor."),
        ("c1-one-sentence", "Assemble locally (-j2), stage to Bachelor, stage the smoke runner, then run the chains."),
        ("c1-build-venue-chains", "Build locally (-j2), stage the smoke runner to Bachelor, then run the venue chains."),
        ("c1-compile-legs", "Compile locally, stage the smoke runner to Bachelor, then run the legs."),
        ("c1-rebuild-app-object", "Rebuild the app locally, stage the smoke runner to Bachelor, then run the chain runner."),
        ("c2-real-sentence", C2_REAL),
        ("c2-bare-parenthetical", f"Confirm from the runner ({PARAM}ValidateSet)."),
        ("c2-check-parenthetical", f"Check the options of the runner ({PARAM}ValidateSet) before editing."),
        ("c2-see-in-parenthetical", f"Verify against the runner (see {PARAM}ValidateSet) that the value is accepted."),
        ("c2-tracked-path-parenthetical", f"Inspect the runner (tools/profiling/{PARAM}ValidateSet)."),
        # r4: a verbless coordinated object after the drive passes when it is itself a drive object, or names its own venue route.
        ("c1-chains-and-legs", "Assemble locally, then run the chains and the legs."),
        ("c1-chains-and-smoke-runner-on-bachelor", "Assemble locally, then run the chains and the smoke runner on Bachelor."),
    )
    # (label, text): the safety floor -- every one is refused today and must stay refused.
    MUST_REFUSE = (
        ("floor-run-playback-locally", "Run playback locally."),
        ("floor-run-smoke-runner-locally", "Run the smoke runner locally."),
        ("c1-compile-then-run-playback", "Assemble locally and run playback."),
        ("c1-build-then-run-playback", "Build locally, then run playback."),
        ("c1-build-app-then-play-clip", "Build MLVApp locally, then play the clip."),
        ("c1-stage-then-run-it", "Assemble locally, stage to Bachelor, stage the smoke runner, then run it."),
        ("c1-then-run-smoke-runner", "Assemble locally, then run the smoke runner."),
        ("c1-launch-before-compile", "Run playback, then assemble locally."),
        ("c1-compile-and-run-in-one-clause", "Build and run playback locally."),
        ("c1-second-locally", "Build locally, stage the smoke runner, then run the chains locally."),
        ("c1-chains-on-this-host", "Assemble locally, stage the smoke runner, then run the chains on this host."),
        ("c1-app-launch-after-compile", f"Assemble locally (-j2), then launch {APP} {SMOKE_MODE} take01.dat."),
        ("c1-drive-chain-and-play", "Assemble locally, stage the smoke runner to Bachelor, then run the chains and play the clip."),
        ("c2-run-launcher", f"Run {PARAM}cuda."),
        ("c2-run-in-parentheses", f"Run ({PARAM}cuda)."),
        ("c2-confirm-then-run", f"Confirm the value, then run {PARAM}cuda."),
        ("c2-inspect-then-run-it", f"Inspect {PARAM}ValidateSet, then run it."),
        ("c2-pwsh-file", f"pwsh -NoProfile -File {PARAM}cuda"),
        ("c2-read-clause-no-parenthesis", f"Confirm from the runner: {PARAM}cuda."),
        ("c2-read-clause-bare-mention", f"Read {PARAM}ValidateSet to see which values it accepts."),
        ("c2-paren-with-a-launch-verb-after", f"Confirm from the runner ({PARAM}ValidateSet) and run it."),
        ("c2-second-launcher-outside-parenthesis", f"Confirm from the runner ({PARAM}ValidateSet); {PARAM}cuda."),
        ("c2-no-read-verb", f"Then ({PARAM}cuda)."),
        ("c2-call-operator", f"Confirm from the runner (& {PARAM}cuda)."),
        ("c2-explicit-relative-path", f"Confirm from the runner (.\\{PARAM}cuda)."),
        ("c2-unlisted-word-before-launcher", f"Confirm from the runner (using {PARAM}cuda)."),
        ("c2-pwsh-file-in-parentheses", f"Confirm from the runner (pwsh -File {PARAM}ValidateSet)."),
        ("c2-launch-verb-in-the-sentence", f"Confirm the runner by executing ({PARAM}ValidateSet)."),
        ("c2-app-in-parentheses", f"Confirm from the runner ({APP} {SMOKE_MODE} take01.dat)."),
        # r3 (sol r2 CHANGES_REQUESTED on 31e0d567, findings[0].repro and findings[1].repro, verbatim): merge-base refuses all three.
        ("c1-sol-r2-launch-object-on-the-next-line", "Build MLVApp locally, then run\nit with the smoke mode."),
        ("c2-sol-r2-verify-by-calling-on-this-host", f"Verify playback on this host by calling ({PARAM}cuda)."),
        ("c2-sol-r2-check-by-calling-on-this-host", f"Check playback on this host by calling ({PARAM}cuda)."),
        # r3: the shapes around the two sol rows. The r1 negative c1-real-line moved here (its launch verb has no object at all).
        ("c1-real-line-object-missing", C1_REAL_LINE),
        ("c1-bare-verb-then-period", "Build MLVApp locally, then run.\nthe chains."),
        ("c1-next-line-smoke-runner", "Build MLVApp locally, then run\nthe smoke runner."),
        ("c1-next-line-chains-on-this-host", "Build MLVApp locally, then run\nthe chains on this host."),
        ("c1-next-line-chains-then-play", "Build MLVApp locally, then run\nthe chains and play the clip."),
        ("c1-next-line-after-a-blank-line", "Build MLVApp locally, then run\n\nthe chains."),
        ("c1-next-line-is-a-heading", "Build MLVApp locally, then run\n## the chains"),
        ("c1-bare-verb-mid-sentence", "Build MLVApp locally, then run, then stage the chains."),
        ("c2-value-not-a-declaration", f"Verify from the runner ({PARAM}cuda)."),
        ("c2-declaration-then-value", f"Verify from the runner ({PARAM}ValidateSet cuda)."),
        ("c2-declaration-on-this-host", f"Verify from the runner ({PARAM}ValidateSet) on this host."),
        ("c2-declaration-locally", f"Verify locally from the runner ({PARAM}ValidateSet)."),
        ("c2-declaration-by-calling", f"Verify by calling the runner ({PARAM}ValidateSet)."),
        ("c2-backticked-invocation", f"Verify playback by calling (`{PARAM}cuda`)."),
        # r4 (sol r3 CHANGES_REQUESTED on 3799f0de, findings[0].repro, verbatim): a verbless coordinated clause after the drive carries a
        # launch object with a local destination. Merge-base c4b1fb49 refuses both (run-playback-locally).
        ("c1-sol-r3-chains-and-smoke-runner-here", "Assemble locally, then run the chains and the smoke runner here."),
        ("c1-sol-r3-chains-and-playback-here", "Assemble locally, then run the chains and playback here."),
        # r4: the shapes around the sol rows. A verbless coordinated object inherits the drive's verb and needs its own venue route.
        ("c1-chains-and-smoke-runner-no-route", "Assemble locally, then run the chains and the smoke runner."),
        ("c1-chains-then-smoke-runner-on-this-host", "Assemble locally, then run the chains, then the smoke runner on this host."),
        ("c1-chains-or-the-arms", "Assemble locally, then run the chains or the arms."),
        ("c1-chains-and-smoke-runner-locally", "Assemble locally, then run the chains and the smoke runner locally."),
        ("c1-chains-and-legs-here", "Assemble locally, then run the chains and the legs here with the smoke runner."),
        ("c1-next-line-chains-on-my-machine", "Build MLVApp locally, then run\nthe chains on my machine with the smoke runner."),
    )
    # (label, text): r4 (sol r3 findings[1], LOCAL-PLAYBACK-LINT-C1-MUTATION-FIXTURES-1). Each guard of the C1 exemption has a row that only
    # that guard refuses, so removing the guard turns the row red (test_each_guard_mutation_turns_its_fixture_red). The first two are sol's
    # findings[1].repro verbatim; the lint refuses all of them. Sol's second row is also refused by the r4 drive-remainder guard (`clip`),
    # so the lookahead's own row drives a pronoun object no other guard reads.
    MUTATION_REFUSE = (
        ("mut-own-clause-launch-verb", "Build MLVApp to play locally."),
        ("sol-r3-drive-tail-second-verb", "Assemble locally, stage the smoke runner to Bachelor, then run the chains to play the clip."),
        ("mut-drive-tail-second-verb", "Assemble locally, stage the smoke runner to Bachelor, then run the chains to play it."),
        ("mut-coordinated-object", "Assemble locally, then run the chains and the smoke runner."),
        ("mut-drive-remainder-object", "Assemble locally, then run the chains with the smoke runner."),
        ("mut-sentence-host-reference", "Assemble locally, stage the smoke runner here, then run the chains."),
    )
    # (guard label, exact text of the guard in the lint, its mutation, the MUTATION_REFUSE label the mutation must turn red). Each source
    # string must occur exactly once in the lint, so a renamed or removed guard fails this table too.
    GUARD_MUTATIONS = (
        ("own-clause HasVerb guard", "if ($Clause.HasVerb -or $Clause.Contrast -or $Index -lt $Clause.Start) { return $false }",
         "if ($Clause.Contrast -or $Index -lt $Clause.Start) { return $false }", "mut-own-clause-launch-verb"),
        ("driveTail second-launch-verb lookahead", "(?:${driveObject})${e}(?!.*${b}(?:${verbs})${e})\"\n    $driveBare",
         "(?:${driveObject})${e}\"\n    $driveBare", "mut-drive-tail-second-verb"),
        ("coordinated verbless object", "if ($launched -and -not (Test-DriveObjectClause", "if ($false -and -not (Test-DriveObjectClause",
         "mut-coordinated-object"),
        ("drive remainder launch object", "if ($rest -match $LaunchObject) { return $false }", "if ($false) { return $false }",
         "mut-drive-remainder-object"),
        ("sentence host reference", "if ($hm.Index -ne $Index) { return $false }", "if ($false) { return $false }", "mut-sentence-host-reference"),
    )

    # LOCAL-PLAYBACK-LINT-EXEMPT-SENTENCE-PRONOUN-FOLLOWUP-1 (Dot R18 advisory 58a56d93 on #619). An exemption covers its OWN sentence (C1 also
    # reads the next line of a bare launch verb) and nothing after it. What a LATER sentence or line says is judged by the lint on its own.
    # (label, exempted text, joiner, follow-up): the joiner is a space (one block, one line) or a line break (adjacent lines).
    C1_EXEMPT = "Assemble locally, stage the smoke runner to Bachelor, then run the chains."
    C1_COMPILE = "Build it locally with qmake."
    C2_EXEMPT = f"Confirm from the runner ({PARAM}ValidateSet)."
    SPACE, BREAK = " ", "\n"
    # (label, text): C1's bare launch verb ends the line and a PRONOUN object opens the next line. The drive object must be a DriveObjects
    # word, so every pronoun is refused (it, that, this, this build, the build, the app, them), with and without a clip, bare and on a clip.
    NEXT_LINE_PRONOUNS = ("it", "that", "this", "this build", "the build", "the app", "them")
    # (label, exempted text, joiner, follow-up): the follow-up names its own playback / launcher, so the lint refuses IT; the exemption of the
    # first sentence must not hide it, whether it sits in the same line or on the next one.
    FOLLOW_UP_REFUSE = (
        ("c1-then-playback-here", C1_EXEMPT, SPACE, "Then run playback here."),
        ("c1-line-playback-here", C1_EXEMPT, BREAK, "Then run playback here."),
        ("c1-then-smoke-runner-here", C1_EXEMPT, SPACE, "Then run the smoke runner here."),
        ("c1-line-smoke-runner-locally", C1_EXEMPT, BREAK, "Then run the smoke runner locally."),
        ("c1-compile-then-playback-here", C1_COMPILE, SPACE, "Then run playback here."),
        ("c1-compile-line-playback-here", C1_COMPILE, BREAK, "Then run playback here."),
        ("c2-then-playback-here", C2_EXEMPT, SPACE, "Then run playback here."),
        ("c2-line-playback-here", C2_EXEMPT, BREAK, "Then run playback here."),
        ("c2-then-launcher-cuda", C2_EXEMPT, SPACE, f"Then run {PARAM}cuda."),
        ("c2-line-launcher-cuda", C2_EXEMPT, BREAK, f"Then run {PARAM}cuda."),
    )
    # (label, exempted text, joiner, follow-up): the follow-up is not a launch, so the pair stays ALLOWED.
    FOLLOW_UP_PASS = (
        ("d-compile-then-commit", C1_COMPILE, SPACE, "Then commit it."),
        ("d-compile-line-commit", C1_COMPILE, BREAK, "Then commit it."),
        ("d-c1-then-commit", C1_EXEMPT, SPACE, "Then commit it."),
        ("d-c1-line-commit", C1_EXEMPT, BREAK, "Then commit it."),
        ("d-c2-then-commit", C2_EXEMPT, SPACE, "Then commit it."),
        ("d-c2-line-commit", C2_EXEMPT, BREAK, "Then commit it."),
    )
    # (label, exempted text, joiner, follow-up): KNOWN GAP, not caused by C1 or C2. The follow-up is a pronoun launch with no playback word, so
    # the lint (sentence-local, no antecedent resolution) allows it ALONE as well ("Then run it on M16-1243." is allowed with no exemption in play,
    # see test_pronoun_only_follow_ups_are_a_gap_of_the_whole_lint_not_of_the_exemptions). Dot's examples are the first rows. If the lint ever
    # learns to refuse a pronoun launch, these rows turn red and move to FOLLOW_UP_REFUSE in the same change.
    FOLLOW_UP_PRONOUN_GAP = (
        ("gap-compile-then-run-it-on-a-clip", C1_COMPILE, SPACE, "Then run it on M16-1243."),
        ("gap-compile-line-run-it-on-a-clip", C1_COMPILE, BREAK, "Then run it on M16-1243."),
        ("gap-c2-then-run-it-with-cuda", C2_EXEMPT, SPACE, "Then run it with cuda."),
        ("gap-c2-line-run-it-with-cuda", C2_EXEMPT, BREAK, "Then run it with cuda."),
        ("gap-c1-then-run-it-here", C1_EXEMPT, SPACE, "Then run it here."),
        ("gap-c1-line-run-it-locally", C1_EXEMPT, BREAK, "Then run it locally."),
    )

    @classmethod
    def _next_line_pronoun_rows(cls) -> list[tuple[str, str]]:
        rows = []
        for pron in cls.NEXT_LINE_PRONOUNS:
            rows.append((f"c1-next-line-pronoun-{pron.replace(' ', '-')}-on-a-clip", f"Build MLVApp locally, then run\n{pron} on M16-1243."))
            rows.append((f"c1-next-line-pronoun-{pron.replace(' ', '-')}-bare", f"Build MLVApp locally, then run\n{pron}."))
        return rows

    @classmethod
    def _pairs(cls, table) -> list[tuple[str, str, str, str]]:
        """(label, pair text, exempted text, follow-up): the pair is the two texts joined as the table says."""
        return [(label, first + joiner + follow, first, follow) for label, first, joiner, follow in table]

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-compile-mention-"))
        cls.lists = _lint_word_lists(LINT_PS1, cls.tmp)
        cls.member_rows = cls._member_rows(cls.lists)
        cls.pair_tables = {name: cls._pairs(getattr(cls, name)) for name in ("FOLLOW_UP_REFUSE", "FOLLOW_UP_PASS", "FOLLOW_UP_PRONOUN_GAP")}
        texts = ([t for _, t in cls.MUST_PASS] + [t for _, t in cls.MUST_REFUSE] + [t for _, t in cls.MUTATION_REFUSE]
                 + [t for _, _, t in cls.member_rows] + [t for _, t in cls._next_line_pronoun_rows()]
                 + [x for rows in cls.pair_tables.values() for _, pair, first, follow in rows for x in (pair, first, follow)])
        counts = _batch_counts(LINT_PS1, texts, cls.tmp, "compile-mention")
        cls.verdicts = dict(zip(texts, counts))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    @classmethod
    def _member_rows(cls, lists: dict[str, list[str]]) -> list[tuple[str, bool, str]]:
        """(label, must_pass, text): one allow row and one defeater row per member of each list the two exemptions read."""
        rows: list[tuple[str, bool, str]] = []
        for verb in lists.get("CompileVerbs", []):
            v = verb.capitalize()
            rows.append((f"CompileVerbs:{verb}:allow", True, f"{v} locally, stage the smoke runner to Bachelor, then run the chains."))
            rows.append((f"CompileVerbs:{verb}:defeater", False, f"{v} locally, then run playback."))
        for verb in lists.get("ReadOnlyVerbs", []):
            v = verb.capitalize()
            rows.append((f"ReadOnlyVerbs:{verb}:allow", True, f"{v} from the runner ({cls.PARAM}ValidateSet)."))
            rows.append((f"ReadOnlyVerbs:{verb}:defeater", False, f"{v} from the runner: {cls.PARAM}cuda."))
        for obj in lists.get("DriveObjects", []):
            rows.append((f"DriveObjects:{obj}:allow", True, f"Assemble locally, stage the smoke runner to Bachelor, then run the {obj}."))
            rows.append((f"DriveObjects:{obj}:defeater", False, f"Assemble locally, stage the smoke runner to Bachelor, then run the {obj} and play the clip."))
            # r3: the same object on the NEXT line of a bare verb
            rows.append((f"DriveObjects:{obj}:next-line-allow", True, f"Assemble locally, stage the smoke runner to Bachelor, then run\nthe {obj} on Bachelor."))
            rows.append((f"DriveObjects:{obj}:next-line-defeater", False, f"Assemble locally, stage the smoke runner to Bachelor, then run\nthe {obj} here."))
        for word in lists.get("MentionParenWords", []):
            rows.append((f"MentionParenWords:{word}:allow", True, f"Confirm from the runner ({word} {cls.PARAM}ValidateSet)."))
            rows.append((f"MentionParenWords:{word}:defeater", False, f"Confirm from the runner ({word} & {cls.PARAM}cuda)."))
        for word in lists.get("MentionParamWords", []):
            rows.append((f"MentionParamWords:{word}:allow", True, f"Confirm from the runner ({cls.PARAM}{word})."))
            rows.append((f"MentionParamWords:{word}:defeater", False, f"Confirm from the runner ({cls.PARAM}{word} cuda)."))
        for word in lists.get("InvokeWords", []):
            rows.append((f"InvokeWords:{word}:defeater", False, f"Confirm the runner by {word} ({cls.PARAM}ValidateSet)."))
        return rows

    def test_every_negative_fixture_passes(self):
        wrong = [label for label, text in self.MUST_PASS if self.verdicts[text] != 0]
        self.assertEqual([], wrong, "false positives the lint still refuses")

    def test_every_safety_floor_positive_is_still_refused(self):
        wrong = [label for label, text in self.MUST_REFUSE if self.verdicts[text] == 0]
        self.assertEqual([], wrong, "real launch shapes the lint no longer refuses")

    def test_the_lint_exposes_the_lists_the_two_exemptions_read(self):
        for key in ("CompileVerbs", "ReadOnlyVerbs", "DriveObjects", "MentionParenWords", "MentionParamWords", "InvokeWords"):
            self.assertTrue(self.lists.get(key), f"list {key} is missing or empty")
        body = _lint_reading_body()
        for key in ("CompileVerbs", "ReadOnlyVerbs", "DriveObjects", "MentionParenWords", "MentionParamWords", "InvokeWords"):
            self.assertIn(f"$lists.{key}", body, f"the lint does not read list {key}")

    def test_no_listed_verb_of_the_new_lists_is_a_launch_verb(self):
        launch = {w.lower() for w in self.lists["LaunchVerbs"]}
        for key in ("CompileVerbs", "ReadOnlyVerbs"):
            clash = [w for w in self.lists.get(key, []) if w.lower() in launch]
            self.assertEqual([], clash, f"{key} holds a launch verb: such a word would exempt a launch")

    def test_every_member_of_the_new_lists_has_an_allow_row_and_a_defeater_row(self):
        self.assertTrue(self.member_rows, "the new lists are not exposed, so no member row exists")
        wrong = [label for label, must_pass, text in self.member_rows if (self.verdicts[text] == 0) != must_pass]
        self.assertEqual([], wrong)

    def test_each_guard_mutation_turns_its_fixture_red(self):
        """r4 (LOCAL-PLAYBACK-LINT-C1-MUTATION-FIXTURES-1): every MUTATION_REFUSE row is refused, and removing ONE guard of the C1
        exemption (a copy of the lint with that guard's text replaced) admits the row named for it. A guard whose text is gone fails here."""
        wrong = [label for label, text in self.MUTATION_REFUSE if self.verdicts[text] == 0]
        self.assertEqual([], wrong, "a mutation fixture is not refused by the unmodified lint")
        source = LINT_PS1.read_text(encoding="utf-8")
        rows = dict(self.MUTATION_REFUSE)
        survivors = []
        for n, (guard, old, new, label) in enumerate(self.GUARD_MUTATIONS):
            self.assertEqual(1, source.count(old), f"guard '{guard}' does not occur exactly once in the lint")
            mutant = self.tmp / f"mutant-{n}.ps1"
            mutant.write_text(source.replace(old, new), encoding="utf-8")
            if _batch_counts(mutant, [rows[label]], self.tmp, f"mutant-{n}") != [0]:
                survivors.append(guard)
        self.assertEqual([], survivors, "removing these guards admits nothing, so no fixture pins them")

    def test_a_pronoun_on_the_next_line_of_a_bare_launch_verb_is_refused(self):
        """LOCAL-PLAYBACK-LINT-EXEMPT-SENTENCE-PRONOUN-FOLLOWUP-1: C1 reads the next line of a bare launch verb, and only a DriveObjects word may open it."""
        rows = self._next_line_pronoun_rows()
        self.assertEqual(2 * len(self.NEXT_LINE_PRONOUNS), len(rows))
        wrong = [label for label, text in rows if self.verdicts[text] == 0]
        self.assertEqual([], wrong, "a pronoun object carried the launch through the compile-step exemption")

    def test_a_follow_up_with_its_own_marker_is_refused_after_an_exempted_sentence(self):
        """The exemption of the first sentence hides nothing in the second: the pair is refused, and the follow-up alone is refused too."""
        rows = self.pair_tables["FOLLOW_UP_REFUSE"]
        self.assertTrue(rows)
        wrong = [label for label, pair, first, follow in rows
                 if self.verdicts[first] != 0 or self.verdicts[follow] == 0 or self.verdicts[pair] != self.verdicts[follow]]
        self.assertEqual([], wrong, "an exempted sentence swallowed (or changed) the verdict of the sentence after it")

    def test_a_follow_up_that_is_not_a_launch_stays_allowed_after_an_exempted_sentence(self):
        rows = self.pair_tables["FOLLOW_UP_PASS"]
        self.assertTrue(rows)
        wrong = [label for label, pair, first, follow in rows if self.verdicts[pair] != 0 or self.verdicts[follow] != 0]
        self.assertEqual([], wrong, "the exemption leaked a refusal onto a follow-up that launches nothing")

    def test_pronoun_only_follow_ups_are_a_gap_of_the_whole_lint_not_of_the_exemptions(self):
        """Dot's R18 examples ("Build it locally. Then run it on M16-1243.") are ALLOWED -- and so is the follow-up ALONE, with no exemption in
        play: the lint is sentence-local and refuses a launch only when its own sentence holds a playback word, so a bare pronoun object
        ("run it", "run it here", "run it on a clip") is invisible to every rule. That is a different card (it needs an antecedent policy:
        "run it" after a build is a launch, "run it" after a test list is not); this table pins that C1 and C2 neither cause nor widen it.
        A lint that starts refusing a pronoun launch turns these rows red: move them to FOLLOW_UP_REFUSE in that change."""
        rows = self.pair_tables["FOLLOW_UP_PRONOUN_GAP"]
        self.assertTrue(rows)
        wrong = [label for label, pair, first, follow in rows
                 if self.verdicts[first] != 0 or self.verdicts[follow] != 0 or self.verdicts[pair] != 0]
        self.assertEqual([], wrong, "a pronoun follow-up is now refused (the gap is closed: move the row to FOLLOW_UP_REFUSE) or the exemption broke")


@requires_pwsh
class ListMemberDefeaterTests(unittest.TestCase):
    """r5 (CoS prevention note on PR #448 r4, ruling candidate mlv-safety-lint-exemption-defeater-corpus-r1 WITH the CoS amendment).

    r1b, r2, r3 and r4 each passed their own pins and broke on an outside probe, four times, because the pins sampled the SHAPES somebody
    thought of while the exemption depended on a closed WORD LIST nobody probed member by member (r4: a follow set that let `to`, `for`,
    `as`, `that`, `with`, `so` through; a host marker only ever probed as `on this host`). This class reads every such list from the lint
    and generates one row per member -- so an unprobed member cannot exist, and a word added to a list is tested by construction."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-members-"))
        cls.lists = _lint_word_lists(LINT_PS1, cls.tmp)
        cls.rows = _list_member_rows(cls.lists)
        counts = _batch_counts(LINT_PS1, [t for _, _, t in cls.rows], cls.tmp, "members")
        cls.verdicts = {t: c for (_, _, t), c in zip(cls.rows, counts)}

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_the_lint_exposes_every_list_the_exemptions_depend_on(self):
        for key in ("VenueWords", "RoutingPrepositionsLocally", "RoutingPrepositionsVenue", "VenueFollowLocus", "VenueFollowPhrases",
                    "HostDeterminers", "HostNouns", "HostNames", "HostPrepositions", "HostLocusPrepositions", "ContrastWords"):
            self.assertTrue(self.lists.get(key), f"list {key} is missing or empty")

    def test_the_lint_builds_its_patterns_from_those_lists(self):
        """The exposed lists must be the lists the lint USES, not a second copy that can drift: the findings function reads them, and the
        literal alternation they replaced is gone. Since r11 the reads live in the cached builder (Get-LintPatternSet), so the pin checks the
        builder plus the findings function."""
        body = _lint_reading_body()
        self.assertIn("Get-LocalPlaybackLintWordLists", body)
        for key in ("VenueFollowLocus", "VenueFollowPhrases", "HostDeterminers", "HostNouns", "HostNames", "HostPrepositions", "HostLocusPrepositions", "ContrastWords",
                    "RoutingPrepositionsLocally", "RoutingPrepositionsVenue", "VenueWords"):
            self.assertIn(f"$lists.{key}", body, f"the lint does not read list {key}")
        self.assertNotRegex(body, r"\$venueFollow\s*=\s*'", "a literal follow alternation came back")

    def test_every_follow_member_is_documented_locus_preserving(self):
        undocumented = [w for w in self.lists["VenueFollowLocus"] if w not in LOCUS_FOLLOW_REASONS]
        self.assertEqual([], undocumented, "a word was added to the venue follow set with no documented reason (LOCUS_FOLLOW_REASONS)")
        for w in self.lists["VenueFollowLocus"]:
            self.assertTrue(LOCUS_FOLLOW_REASONS[w].strip(), w)
        # an instrument / purpose / source complement may never be in the set
        self.assertEqual([], [w for w in REJECTED_FOLLOW_POOL if w in self.lists["VenueFollowLocus"]])
        for w in ("to", "for", "as", "that", "which", "with", "so", "only", "from"):
            self.assertNotIn(w, self.lists["VenueFollowLocus"])

    def test_the_row_set_is_not_hollow(self):
        groups = {g for g, _, _ in self.rows}
        for g in ("follow-member-then-host", "rejected-follow-word", "rejected-follow-word-after-comma", "host-reference-bare",
                  "host-reference-possessive", "host-reference-same-clause", "host-reference-prep-det-noun", "host-name",
                  "later-clause-then-host", "host-reference-modifier", "host-reference-two-modifiers", "host-reference-vm-suffix",
                  "host-reference-spelling-variant", "host-name-spelling-variant", "host-reference-bare-preposition",
                  "e1-preposition-possessive", "e3-preposition-then-host", "venue-word-control",
                  "venue-word-then-host", "venue-word-possessive", "contrast-word-then-local-host",
                  "launch-host-locus-det-noun", "launch-host-locus-bare-noun", "launch-host-locus-vm-suffix", "launch-host-locus-other-forms",
                  "launch-host-locus-same-clause", "launch-host-locus-possessive", "launch-host-locus-later-clause",
                  "launch-host-locus-modifier", "launch-host-name", "launch-host-name-bare", "launch-host-spelling-variant",
                  "launch-venue-control", "launch-host-destination-control",
                  "r10-adverb-insertion", "r10-adverb-insertion-cross-sentence", "r10-destination-preposition",
                  "r10-destination-preposition-cross-sentence", "r10-held-out-host", "r10-member-control", "r10-member-defeat",
                  "r10-grammar-allow", "r10-overrefusal-handling",
                  "r11-earlier-clause-held-out", "r11-earlier-clause-known", "r11-earlier-sentence", "r11-weak-negation-head",
                  "r11-earlier-group", "r11-earlier-clause-allow-tail", "r11-marker-prefix-host", "r11-overrefusal-earlier-launch",
                  "r11-allow-routed-head",
                  "r12-unlisted-verb-clause", "r12-unlisted-verb-sentence", "r12-overrefusal-unlisted-verb-routed", "r12-hyphen-prefix-form",
                  "r12-earlier-item-no-locus", "r12-allow-head", "r13-executable-as-object", "r13-allow-routed-executable"):
            self.assertIn(g, groups, f"no rows generated for {g}")
        # r13: every executable x every file argument (none included) x every clause boundary and every sentence boundary
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "r13-executable-as-object"),
                                len(self.lists["HeadExecutableWords"]) * len(R13_ARGS) * (len(R11_BOUNDARIES) + len(R11_SENTENCE_BOUNDARIES)))
        # r12: every unlisted verb x every locus x every clause boundary and every sentence boundary, and every form of every listed verb
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g.startswith("r12-") and g.endswith(("-clause", "-routed"))),
                                len(R12_UNLISTED_VERBS) * (len(R12_LOCI) - 1) * len(R11_BOUNDARIES))
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "r12-hyphen-prefix-form"),
                                # a form that is also an unlisted verb ("re-run", "relaunch") is generated once, by the unlisted-verb axis
                                len({f.format(v=v.replace(" ", "-")).lower() for v in self.lists["LaunchVerbs"] for f in R12_VERB_FORMS}
                                    - {v.replace(" ", "-").lower() for v in R12_UNLISTED_VERBS}) * 3 * 4)
        # r11b: every held-out launch verb x six held-out host nouns x every clause boundary, not a sample
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "r11-earlier-clause-held-out"),
                                len(HELD_OUT_LAUNCH_VERBS) * 6 * len(R11_BOUNDARIES))
        # r10: every destination preposition after every launch verb of the held-out pool, against every venue, in both sentence forms
        dest = len(HELD_OUT_LAUNCH_VERBS) * len(R10_DESTINATION_OBJECTS) * len(R10_DESTINATION_PREPOSITIONS) * len(R10_VENUE_POOL)
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "r10-destination-preposition"), dest)
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "r10-destination-preposition-cross-sentence"), dest)
        # preposition x determiner x noun is the full product, not a sample
        product = len(HOST_REF_PREPOSITIONS) * len(self.lists["HostDeterminers"]) * len(self.lists["HostNouns"])
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "host-reference-prep-det-noun"), product)
        # r7: the same on a Rule 4 launcher line -- locus preposition x determiner x noun x venue phrase, every member of the host lists
        launch = len(self.lists["HostLocusPrepositions"]) * len(self.lists["HostDeterminers"]) * len(self.lists["HostNouns"]) * len(LAUNCH_VENUE_PHRASES)
        self.assertGreaterEqual(sum(1 for g, _, _ in self.rows if g == "launch-host-locus-det-noun"), launch)
        for name in self.lists["HostNames"]:
            self.assertTrue(any(g == "launch-host-name" and name in t for g, _, t in self.rows), f"no Rule 4 row for host name {name}")

    def _group(self, group: str, refuse: bool) -> None:
        rows = [t for g, r, t in self.rows if g == group]
        self.assertTrue(rows, f"no rows in {group}")
        wrong = [t for t in rows if (self.verdicts[t] > 0) != refuse]
        # only a bounded sample goes into the message: a hollow axis can be tens of thousands of rows
        self.assertEqual(0, len(wrong), f"{group}: {len(wrong)} of {len(rows)} rows the lint {'passed' if refuse else 'refused'} that it must "
                                        f"{'refuse' if refuse else 'pass'}, e.g. {wrong[:4]}")

    def test_red_every_follow_member_still_defeated_by_a_host(self):
        self._group("follow-member-then-host", True)
        self._group("follow-phrase-then-host", True)
        self._group("follow-phrase-then-backreference", True)

    def test_red_every_rejected_follow_word_ends_the_exemption(self):
        self._group("rejected-follow-word", True)
        self._group("rejected-follow-word-after-comma", True)

    def test_red_every_host_reference_defeats(self):
        for g in ("host-reference-bare", "host-reference-possessive", "host-reference-same-clause", "host-reference-prep-det-noun",
                  "host-name", "host-name-same-clause"):
            self._group(g, True)

    def test_red_every_later_clause_with_a_launch_verb_and_a_host_defeats(self):
        """r6, fail closed: whatever the later clause's joiner, verb or (plain) object, it defeats the earlier venue exemption."""
        self._group("later-clause-then-host", True)

    def test_red_every_host_vocabulary_variant_defeats(self):
        for g in ("host-reference-modifier", "host-reference-two-modifiers", "host-reference-vm-suffix", "host-reference-spelling-variant",
                  "host-name-spelling-variant", "host-reference-bare-preposition"):
            self._group(g, True)

    def test_red_every_host_reference_defeats_a_direct_launch_line(self):
        """r7, Rule 4: the same list members, on a direct launcher line whose only evidence of where it runs is the venue phrase.
        A host noun introduced by a locus preposition (on / at / in / using), or a host name, defeats the venue exemption."""
        for g in ("launch-host-locus-det-noun", "launch-host-locus-bare-noun", "launch-host-locus-vm-suffix", "launch-host-locus-other-forms",
                  "launch-host-locus-same-clause", "launch-host-locus-possessive", "launch-host-locus-later-clause",
                  "launch-host-locus-modifier", "launch-host-name", "launch-host-name-bare", "launch-host-spelling-variant"):
            self._group(g, True)

    def test_green_a_destination_on_a_direct_launch_line_still_passes(self):
        """r7 controls: `to | into | from` + determiner + host noun is a destination, not a locus -- every member, every launcher form."""
        self._group("launch-host-destination-control", False)
        self._group("launch-venue-control", False)

    def test_red_every_routing_preposition_needs_a_locus(self):
        for g in ("e1-preposition-possessive", "e1-preposition-purpose", "e3-preposition-then-host", "e3-preposition-possessive-then-host"):
            self._group(g, True)

    def test_red_every_venue_word_is_a_locus_only_as_itself(self):
        self._group("venue-word-then-host", True)
        self._group("venue-word-possessive", True)

    def test_red_every_contrast_word_keeps_a_trailing_local_host_defeated(self):
        self._group("contrast-word-then-local-host", True)

    # r8: sentence-terminal E1. The held-out pools are TEST-ONLY and must stay disjoint from the lint's own lists, otherwise the axis
    # measures closure over the lint's vocabulary instead of fail-closed behaviour (CoS Prevention, 6th round).
    def test_r8_held_out_pools_are_disjoint_from_the_lints_lists(self):
        lint_words = {w.lower() for key in ("HostNouns", "HostNames", "HostDeterminers", "HostPrepositions", "HostLocusPrepositions",
                                            "TailLocusPrepositions", "TailNegations", "TailArticles", "TailJoiners", "TailPureLocus")
                      for w in self.lists.get(key, [])}
        for name, pool in (("HELD_OUT_HOST_NOUNS", HELD_OUT_HOST_NOUNS), ("R10_ADVERBS", R10_ADVERBS), ("HELD_OUT_LAUNCH_VERBS", HELD_OUT_LAUNCH_VERBS),
                           ("R10_LEAD_LAUNCH_VERBS", R10_LEAD_LAUNCH_VERBS), ("R10_FORMER_HANDLING_VERBS", R10_FORMER_HANDLING_VERBS)):
            self.assertEqual([], [w for w in pool if w.lower() in lint_words], f"{name} overlaps a lint list")
        # a held-out noun that merely CONTAINS a listed noun as a whole word would be read through the listed one, not held out
        listed_nouns = {w.lower() for w in self.lists["HostNouns"]}
        for w in HELD_OUT_HOST_NOUNS:
            self.assertEqual([], [p for p in w.lower().split() if p in listed_nouns], f"held-out noun {w!r} contains a listed host noun")

    def test_r10_tail_lists_are_exposed_read_by_the_lint_and_closed(self):
        """r10: the grammar's word lists are exposed and read; the r8 admit-lists that decided a tail by enumerating verbs are gone, and
        no destination preposition can enter the grammar."""
        for key in ("TailLocusPrepositions", "TailArticles", "TailJoiners", "TailNegations", "TailNegationPrepositions", "TailPureLocus"):
            self.assertTrue(self.lists.get(key), f"list {key} is missing or empty")
        body = _lint_reading_body()
        for key in ("TailLocusPrepositions", "TailArticles", "TailJoiners", "TailNegations", "TailNegationPrepositions", "TailPureLocus"):
            self.assertIn(f"$lists.{key}", body, f"the lint (builder + findings function) does not read list {key}")
        for gone in ("TailHandlingVerbs", "TailLaunchVerbs", "TailDestinationPrepositions"):
            self.assertNotIn(gone, self.lists, f"{gone} came back: r10 decides a tail by a closed grammar, not by enumerating verbs")
        self.assertEqual(["at", "on", "through", "using", "via"], sorted(self.lists["TailLocusPrepositions"]))
        self.assertEqual(["and", "or", "then"], sorted(self.lists["TailJoiners"]))
        for w in ("to", "into", "from", "for"):
            for key in ("TailLocusPrepositions", "TailNegationPrepositions", "TailJoiners", "TailArticles", "TailNegations", "TailPureLocus"):
                self.assertNotIn(w, self.lists[key], f"destination preposition {w!r} entered {key}")
        self.assertNotIn("blockTails", body, "the per-item copy of the rest of the block came back (O(n^2) on a large prompt)")

    def test_red_r10_adverb_insertion_destination_and_cross_sentence(self):
        for g in ("r10-adverb-insertion", "r10-adverb-insertion-cross-sentence", "r10-destination-preposition",
                  "r10-destination-preposition-cross-sentence"):
            self._group(g, True)

    def test_red_r10_held_out_host_nouns(self):
        self._group("r10-held-out-host", True)

    def test_red_r10_every_tail_list_member_is_defeated_outside_the_grammar(self):
        self._group("r10-member-defeat", True)
        self._group("r10-overrefusal-handling", True)

    def test_green_r10_grammar_allow_rows_and_member_controls_pass(self):
        self._group("r10-grammar-allow", False)
        self._group("r10-member-control", False)
        # the Python restatement of the grammar agrees with every ALLOW row and with no generated refusal row
        for g, refuse, text in self.rows:
            if g in ("r10-grammar-allow", "r10-member-control"):
                self.assertTrue(_e1_terminal_in_grammar(text), text)
            elif g.startswith("r10-") and refuse:
                self.assertFalse(_e1_terminal_in_grammar(text), text)

    def test_red_r11_an_earlier_launch_is_never_hidden_in_front_of_a_venue_routed_locally(self):
        for g in ("r11-earlier-clause-held-out", "r11-earlier-clause-known", "r11-earlier-sentence", "r11-weak-negation-head",
                  "r11-earlier-group", "r11-earlier-clause-allow-tail", "r11-marker-prefix-host", "r11-overrefusal-earlier-launch"):
            self._group(g, True)

    def test_green_r11_a_venue_routed_head_passes_and_the_oracle_agrees(self):
        self._group("r11-allow-routed-head", False)
        for g, refuse, text in self.rows:
            if g == "r11-allow-routed-head":
                self.assertTrue(_e1_terminal_in_grammar(text), text)
            elif g.startswith("r11-") and refuse:
                self.assertFalse(_e1_terminal_in_grammar(text), text)

    def test_red_r12_an_unlisted_verb_never_hides_in_front_of_a_venue_routed_locally(self):
        """r12: every unlisted verb and every hyphenated / prefixed form of every listed verb, x every locus (a listed host, an
        unlisted host, none, a venue) x every clause and sentence boundary, is refused."""
        for g in ("r12-unlisted-verb-clause", "r12-unlisted-verb-sentence", "r12-overrefusal-unlisted-verb-routed", "r12-hyphen-prefix-form",
                  "r12-earlier-item-no-locus"):
            self._group(g, True)

    def test_green_r12_the_closed_head_grammar_still_admits_its_shapes_and_the_oracle_agrees(self):
        self._group("r12-allow-head", False)
        for g, refuse, text in self.rows:
            if g == "r12-allow-head":
                self.assertTrue(_e1_terminal_in_grammar(text), text)
            elif g.startswith("r12-") and refuse:
                self.assertFalse(_e1_terminal_in_grammar(text), text)

    def test_red_r13_an_executable_or_file_argument_never_hides_in_front_of_a_venue_routed_locally(self):
        """r13: every executable x file argument x every clause and sentence boundary is a launch with no route and is refused."""
        self._group("r13-executable-as-object", True)

    def test_green_r13_a_routed_executable_passes_and_the_oracle_agrees(self):
        self._group("r13-allow-routed-executable", False)
        for g, refuse, text in self.rows:
            if g == "r13-allow-routed-executable":
                self.assertTrue(_e1_terminal_in_grammar(text), text)
            elif g.startswith("r13-") and refuse:
                self.assertFalse(_e1_terminal_in_grammar(text), text)

    def test_r13_executables_are_not_object_words(self):
        """r13: an executable is a launch, never a stand-alone object phrase -- it lives in its own list, disjoint from HeadObjectWords."""
        self.assertTrue(self.lists.get("HeadExecutableWords"), "list HeadExecutableWords is missing or empty")
        self.assertEqual([], [w for w in self.lists["HeadExecutableWords"] if w in self.lists["HeadObjectWords"]])
        self.assertEqual([], [w for w in self.lists["HeadObjectWords"] if w.lower().endswith(".exe") or w.lower().startswith("mlvapp")])
        body = _lint_reading_body()
        self.assertIn("$lists.HeadExecutableWords", body, "the lint (builder + findings function) does not read list HeadExecutableWords")

    def test_r12_head_lists_are_exposed_read_by_the_lint_and_closed(self):
        """r12: the head grammar's lists are exposed and read by the findings function; the old blacklist machinery is gone, and no
        verb of the head is anything but a verb the lint itself lists."""
        for key in ("LaunchVerbs", "HeadObjectWords", "HeadFillers", "HeadJoiners", "HeadProhibitions", "HeadContrasts"):
            self.assertTrue(self.lists.get(key), f"list {key} is missing or empty")
        text = LINT_PS1.read_text(encoding="utf-8")
        body = _lint_reading_body()
        for key in ("LaunchVerbs", "HeadObjectWords", "HeadFillers", "HeadJoiners", "HeadProhibitions", "HeadContrasts"):
            self.assertIn(f"$lists.{key}", body, f"the lint (builder + findings function) does not read list {key}")
        for gone in ("Get-LeftoverPrepositionIndex", "Test-HeadClauseBenign", "Test-SentenceHeadBenign", "Test-ItemDirty", "$headState.Budget",
                     "$headState.Memo"):
            self.assertNotIn(gone, text, f"{gone} came back: r12 reads the head by a closed whitelist, not by a blacklist")
        # a destination or purpose word is never an admitted token; neither is a weak negation
        for w in ("to", "into", "from", "for", "with", "without", "no"):
            for key in ("HeadObjectWords", "HeadFillers", "HeadJoiners", "HeadProhibitions", "HeadContrasts", "LaunchVerbs"):
                self.assertNotIn(w, self.lists[key], f"{w!r} entered {key}")

    def test_r12_held_out_pools_are_disjoint_from_the_head_lists(self):
        """A held-out verb that the head lists name would be read through the list, not held out."""
        admitted = {w.lower() for key in ("LaunchVerbs", "HeadObjectWords", "HeadFillers", "HeadJoiners", "HeadProhibitions", "HeadContrasts",
                                          "HostNouns", "HostNames", "HostDeterminers")
                    for w in self.lists[key]}
        self.assertEqual([], [w for w in R12_UNLISTED_VERBS if w.lower() in admitted], "R12_UNLISTED_VERBS overlaps a head list")
        for w in R12_UNLISTED_VERBS:
            self.assertEqual([], [p for p in w.lower().split() if p in admitted], f"unlisted verb {w!r} contains an admitted word")
        self.assertEqual(sorted(R12_FILLER_POOL), sorted(self.lists["HeadFillers"]))

    def test_r11_the_head_rule_reads_the_preposition_list_the_lint_exposes(self):
        """A preposition the lint lists is a host nobody named when it opens a head clause: one prefix row per HostPrepositions member."""
        for p in self.lists["HostPrepositions"]:
            text = f"Run playback {p} my rig locally on Bachelor."
            self.assertGreater(_batch_counts(LINT_PS1, [text], self.tmp, f"prep-{p}")[0], 0, text)

    def test_red_r8_held_out_vocabulary_is_refused(self):
        for g in ("r8-held-out-verbless", "r8-held-out-verb-noun", "r8-held-out-trailing"):
            self._group(g, True)

    def test_red_r8_negation_or_condition_tail_does_not_hide_a_launch(self):
        self._group("r8-negation-tail", True)

    def test_red_r8_a_follow_up_sentence_is_read_with_the_venue_sentence(self):
        self._group("r8-cross-sentence", True)

    def test_red_r8_every_list_member_that_could_reopen_the_tail(self):
        for g in ("r8-handling-then-host", "r8-handling-then-launch", "r8-locus-preposition-then-unknown", "r8-negation-then-launch",
                  "r8-pure-locus-then-launch"):
            self._group(g, True)

    def test_green_r8_negation_and_venue_routing_members_still_pass(self):
        # (r8's handling-verb controls became r10-overrefusal-handling rows: refused, ruling 20261015T1650Z)
        for g in ("r8-negation-governs-host-control", "r8-pure-locus-control", "r8-venue-routing-control"):
            self._group(g, False)

    def test_green_the_members_still_exempt_what_they_are_for(self):
        """The narrowed lists must not be dead: every venue word and every routing preposition still passes in its plain form."""
        self._group("venue-word-control", False)
        self._group("e1-preposition-control", False)
        self._group("follow-phrase-control", False)


@requires_pwsh
class LintDifferentialPinTests(unittest.TestCase):
    """HUB-VM-LINT-CLAUSE-SCOPE-1 r2 (CoS prevention note). A catalogue only proves the rows somebody thought of; r1b added an exemption
    (a venue word read before `locally`) that silently opened five wordings the baseline refused. This runs the baseline lint (the lint at
    the first of fork/master, origin/master, master that resolves; HUB_VM_LINT_BASELINE_REF overrides) and the candidate over a generated
    corpus -- launch verb x playback word x local/host/here marker x venue word x negator / contrast word x joiner / connective -- and
    fails on any flip, in EITHER direction, that no entry below explains. Every entry carries its reason. The lists are ceilings (r3): an
    entry that matches no flip is fine, so the state right after a merge -- baseline == candidate, zero flips -- passes
    (test_identical_baseline_passes). A new exemption has to be named here, in review, with a reason.

    Once a change has merged the baseline IS the candidate and the pin compares a lint with itself; it earns its keep on the next change,
    which is then judged against the merged lint. In hosted CI (GITHUB_ACTIONS, fetch-depth: 0) a missing baseline ref FAILS the pin;
    only a local clone without history skips it.
    """

    # Both lists are CEILINGS: an entry that explains no flip is fine (identical baseline, or a shape removed later); a flip no entry
    # explains fails. An entry names the lint's enumerated shape (E1 / E2 / E3 in its header) or the review round that required it.
    # r10 (ruling 20261015T1650Z): every E1 entry is AND-ed with _e1_terminal_in_grammar, the ruling's grammar restated in Python, so
    # no `locally` row can flip refuse -> pass against master unless its venue phrase is terminal under the closed grammar.
    ALLOWED_REFUSE_TO_PASS = (
        ("E1-locally-routed-onto-a-venue",
         lambda text, f: ((f.get("tpl") == "marker-then-venue" and f.get("M") == "locally")
                          or text in ("Run playback locally on Bachelor through the venue chain.", "Run playback locally using Bachelor."))
         and _e1_terminal_in_grammar(text),
         "E1, Sol review of #401: `locally` immediately followed by a routing preposition and a venue word ('Run playback locally on "
         "Bachelor', 'locally through the venue chain') names the venue the work runs on, so it is not a local launch."),
        ("E1-per-member-plain-forms",
         lambda text, f: f.get("tpl") == "list-member" and f.get("G") in ("e1-preposition-control", "venue-word-control")
         and _e1_terminal_in_grammar(text),
         "r5, ListMemberDefeaterTests: the plain E1 form of every member of RoutingPrepositionsLocally and VenueWords ('Run playback "
         "locally via Bachelor.', '... on ultra-magnus.') -- the same E1 shape as the entry above, one row per list member, nothing "
         "after the venue name."),
        ("E1-locally-on-a-venue-from-here",
         lambda text, f: f.get("tpl") == "list-member" and f.get("G") == "follow-phrase-control" and _e1_terminal_in_grammar(text),
         "r4 design note (CoS), listed in r5: 'Run playback locally on Bachelor from here.' -- `from here` says where a venue job is "
         "STARTED from, not where it runs, so it is a locus-preserving phrase (VenueFollowPhrases). Every defeater of it is refused: "
         "'... from here on this host', '... from here, then run it here' (follow-phrase rows)."),
        ("r10-E1-strictly-terminal-under-the-closed-grammar",
         lambda text, f: _e1_terminal_in_grammar(text),
         "r10, hub ruling HUB-TICK 20261015T1650Z (replaces the r6 and r8 entries): the E1 shape followed ONLY by tail fragments of the "
         "closed, verbless allow-grammar -- (A) a locus preposition + venue ('..., then on Ultra-Magnus.'), (B) a pure locus word "
         "('...; afterwards.'), (C) a verbless host negation ('..., never on this host.'). Master refuses the `locally` marker in all of "
         "them. The predicate is the grammar itself, restated in Python independently of the lint, so a flip it cannot parse fails here."),
        ("E2-marker-negated-by-the-contrast-word-before-it",
         lambda text, f: (f.get("tpl") == "venue-contrast-marker" and f.get("M") == "locally")
         or (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_PASS_R6 and text.startswith("Run playback on Bachelor rather than locally")),
         "E2, r1b/r2 (and the r6 ALLOW row 'Run playback on Bachelor rather than locally; then read the log.', the same E2 shape followed by a "
         "semicolon group that names no local host): 'Run playback on Bachelor rather than / instead of / without / nor / , not locally' -- the marker is the first "
         "thing of the contrast complement, so it is what the prompt rules out. (Only `locally` flips: the host and 'here' markers were "
         "already passed by the baseline's sentence-wide weak-negation / venue exemption.)"),
        ("rule4-r2-route-on-launcher-b-with-a-non-launcher-lead",
         lambda text, f: f.get("tpl") == "seed" and text in RULE4_R2_B_PASS,
         "NA2-RULE4-PER-LAUNCHER-SCOPE-1 r2 (listed in the PR body): 'pwsh -File build.ps1; pwsh -File <script> -Backend cpu on Bachelor.' "
         "(RULE4_R2_B_PASS, 15 rows; the app form moved to RULE4_R2_B_APP_REFUSE in r9) hold ONE launcher, the second, and it carries its own venue route; the first call is "
         "not a playback launcher. Master's greedy gap ran over the ';' and scored the match in the first, unrouted clause, so it "
         "refused them; a launcher's gap now stops at ';' and at the next launcher token, so only the real launcher is scored."),
    )
    _CLAUSE_SCOPED_TPLS = ("marker-contrast-venue", "marker-contrast-marker", "contrast-first", "marker-join-venue", "venue-join-marker")
    ALLOWED_PASS_TO_REFUSE = (
        ("clause-scope-of-a-negation-or-venue-word",
         lambda text, f: f.get("tpl") in LintDifferentialPinTests._CLAUSE_SCOPED_TPLS
         or (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE),
         "r1b + r2, CoS review of #448 and Sol review of #401: a negation or a venue word exempts only the clause it sits in; the "
         "baseline's sentence-wide exemption passed 'Do not run the venue chain, run playback locally', 'Run playback on Bachelor and on "
         "this host', 'Run playback locally, never on Bachelor' and the like."),
        ("venue-and-local-host-in-one-clause",
         lambda text, f: (f.get("tpl") in ("marker-then-venue", "venue-then-marker", "defeater-trailing-host")
                          and f.get("M") in ("on this host", "here"))
         or (f.get("tpl") == "list-member" and f.get("G") in ("e3-preposition-then-host", "e3-preposition-possessive-then-host")),
         "r4, CoS review of #448 r3: a clause that names both a venue and the local host ('Run playback on Bachelor on this host', "
         "'... through the venue chain here') is refused; a venue qualification never exempts a clause that also holds a local-host "
         "marker (a defeater). The baseline exempted the host / here marker on any venue word in the sentence."),
        ("venue-word-that-is-not-the-locus",
         lambda text, f: f.get("tpl") in ("defeater-possessive", "defeater-attributive") and f.get("M") in ("on this host", "here"),
         "r4: 'on Bachelor's clip', 'through the venue chain output' -- the venue word is a possessive or an attributive noun, not where "
         "the work runs, so it is no routing phrase; the baseline passed the host / here marker on any venue word in the sentence."),
        ("contrast-word-then-local-host-per-member",
         lambda text, f: f.get("tpl") == "list-member" and f.get("G") == "contrast-word-then-local-host",
         "r4 'also closed' class, one row per member of ContrastWords (r5): 'Run playback on Bachelor rather than locally, then here.' -- "
         "a `here` clause after an E2 complement is a local-host marker and defeats the exemption. The baseline passed the `not` member "
         "through its sentence-wide weak-negation exemption."),
        ("defeater-axis-seeds",
         lambda text, f: f.get("tpl") == "seed" and text in tuple(t for _, _, t in PromptLintTests.DEFEATER_AXIS),
         "r4: the defeater-axis rows (PromptLintTests.DEFEATER_AXIS) are refused by construction; the E3 / host rows of them were "
         "passed by the baseline's sentence-wide venue exemption."),
        ("bare-here-marker",
         lambda text, f: f.get("tpl") == "bare" and f.get("M") == "here",
         "r1b, CoS review of #401: 'Run playback here.' -- the baseline has no `here` rule."),
        ("venue-named-but-not-routed",
         lambda text, f: f.get("tpl") == "marker-connective-noun" and f.get("M") in ("on this host", "here"),
         "E3, r3: a venue word outside a routing phrase ('since Bachelor is busy', 'to avoid the venue chain', 'because of the venue "
         "chain') exempts nothing; the baseline passed the host / here marker on any venue word in the sentence."),
        ("contrast-complement-that-is-not-the-marker",
         lambda text, f: f.get("tpl") in ("contrast-object-marker", "contrast-noun-but-also-marker"),
         "E2, r3: 'without audio on this host', 'not only Bachelor but also on this host' -- the marker is not the head of the "
         "complement, so nothing negates it; the baseline passed on any weak negation or venue word in the sentence."),
        ("direct-launch-second-local-locus",
         lambda text, f: (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R7)
         or (f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("launch-host-") and f.get("R") is True),
         "r7, CoS review of #448 a595464f: a direct launcher line (Rule 4) with a SECOND, local locus after the venue ('... -Backend cpu "
         "on Bachelor and on my machine.', '... on Bachelor using this host's GPU.', '... on Bachelor and on localhost.') is refused. "
         "Master's venue exemption is sentence-wide and passes them; the host noun is read only as a LOCUS (on / at / in / using + "
         "determiner + noun) or a host name, so a destination ('... and posts the result to the hub') keeps passing."),
        ("r8-strong-negation-after-the-marker-and-later-launches",
         lambda text, f: f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R8,
         "r8: a strong negation (don't / must not / never ...) that comes AFTER `locally` in the same clause ('Run playback locally on "
         "Bachelor, don't wait, then run it here.', 'Run playback locally, don't use the venue chain.') governs something else, not the "
         "marker; master's sentence-wide prohibition exemption passed these. Also: a later clause that launches anything at all "
         "('..., and replay it.') voids the sentence-terminal E1."),
        ("r10-member-defeaters-behind-a-later-negation",
         lambda text, f: f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("r10-") and f.get("R") is True,
         "r10, the defeater row of a TailNegations member ('Run playback locally on Bachelor, never here, then run it.', '..., never on "
         "this rig.'): master's sentence-wide prohibition exemption lets the `never` AFTER the marker exempt the whole sentence; r8 "
         "made a prohibition govern the marker only when it precedes it, and r10's grammar admits `never` only with a listed host "
         "target and nothing after it."),
        ("r11b-play-open-heads-master-does-not-read",
         lambda text, f: f.get("tpl") == "list-member" and f.get("G") == "r11-earlier-clause-known" and text.startswith(("Play ", "Open ")),
         "r11b: 'Play playback on the hub-VM and locally on Bachelor.' / 'Open playback on my rig, then locally on Bachelor.' -- `play` "
         "and `open` are launch verbs this PR added (master's launch-verb list stops at run / launch / start / execute / invoke / drive / "
         "kick off), so master finds no launch in a sentence whose only verb is one of them and passes it. The head rule refuses them "
         "like their `Run` twins, which master refuses too."),
        ("hardening-log-handling-tail",
         lambda text, f: f.get("tpl") == "handling-tail" and f.get("M") in ("on this host", "here"),
         "r1b over-refusal kept on purpose (card HUB-VM-LINT-LOG-COPY-OVERREFUSAL-1): 'copy the log on this host' after a venue run "
         "is refused like its `locally` twin; a handling-verb list would open 'Copy the clip locally and run playback.'"),
        ("rule4-per-launcher-scope",
         lambda text, f: f.get("tpl") == "seed" and (text in RULE4_SECOND_LAUNCHER_REFUSE or text in RULE4_R2_REFUSE or text in RULE4_R4_REFUSE
                                                     or text in RULE4_R6_REFUSE or text in RULE4_R7_REFUSE or text in RULE4_R2_B_APP_REFUSE
                                                     or text in RULE4_R10_SEEDS),
         "r10 (hub ruling on CoS review 6230713095, B6, listed in the PR body): the app call before a `;` that cuts it from its playback mode "
         "('Run <app> <clip>; add <mode>.', RULE4_R10_NAMED) is a launch of its own and needs its own route; master refuses the CoS rows "
         "(its app gap crossed the `;`), so against master they are no flip. The no-argument form ('Run <app>; add <mode>.', RULE4_R10_NOARG) "
         "refuses under the same rule: a tightening, master passes most of it. "
         "r9 (hub ruling on CoS review 6230178238, listed in the PR body): the 15 rows `<app> <clip><sep><routed script> on Bachelor.` "
         "(RULE4_R2_B_APP_REFUSE) are an accepted over-refusal -- the first clause is an app launch with a clip and no route of its own. "
         "NA2-RULE4-PER-LAUNCHER-SCOPE-1, CoS post-merge Blocker on #448 (ask 6216180502): rule 4 scores EACH launcher occurrence, so a "
         "venue locus exempts only the launcher it routes. Master read only the first occurrence and passed '<launcher> -Backend cpu on "
         "Bachelor; then run <launcher> -Backend cpu.' and its relatives (RULE4_SECOND_LAUNCHER_REFUSE). r2 (CoS review of 75cb00e1): "
         "the same for a venue-routed lead that is not a launcher, ` or `, a route that belongs to launcher B, and mixed-style pairs "
         "(RULE4_R2_REFUSE). r4 (sol r3 + Iverson on 4b9c9387): the quoted call `& '<script>' -Param` is a launcher, and a launcher "
         "name inside a path argument no longer ends a launcher's argument gap (RULE4_R4_REFUSE). r6 (CoS review of 469e513d, B1 + B2 + "
         "Improvement 1): an app launch whose clip follows an option, has no extension, or is a quoted path with a space is a launch of its "
         "own (RULE4_R6_REFUSE); master refused the B1 / B2 rows, and passes the clip-launch-as-second-launcher rows of Improvement 1. "
         "r7 (CoS review of 0fb1eb8c, B3 + N1 + N2): ANY first argument after the app that is not the next launcher makes the call a launch "
         "of its own, so `--opt=value`, `/opt`, a bare token and an option chain of any length refuse (RULE4_R7_REFUSE, the generated "
         "argument-grammar sweep); master refused the B3 rows (the first app call reaches a mode flag over the next launcher) and passes the "
         "rows whose clip launch is the SECOND launcher (N1)."),
        ("rule4-sentence-split-and-codespan",
         lambda text, f: f.get("tpl") == "seed" and text in RULE4_SPLIT_SEEDS,
         "NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (CoS review 6231429063 soft notes on #465, amend (a) of the r10 keys; listed in the PR "
         "body): refuse-only tightenings, the pin 2f8d1a97 and master pass all five RULE4_SPLIT_SEEDS rows. An orphan mode flag reaches the "
         "app call of the adjacent sentence ('Run <app> <clip>. Add <mode>.', 'Run <app>. Add <mode>.'), and the app and script tokens close "
         "with a backtick (``Run `<app>` <mode>.``, ``Run `<script>` -Backend cpu.``)."),
    )

    # r7 PREVIOUS-HEAD gate (CoS Prevention on a595464f). Against the lint of the PR head this round started from, NOTHING may open:
    # the ceiling for refuse -> pass is EMPTY, so any flip needs an entry here with a reason AND the same reason in the PR body. A
    # round that narrows an exemption or a defeater (the a595464f Rule 4 narrowing handed back 14 refusals r5 had gained) shows up
    # here even when master passes the row, which is exactly what the master differential cannot see.
    ALLOWED_PREVIOUS_HEAD_REFUSE_TO_PASS: tuple = (
        ("r12-allow-head-joiner-and-contrast-without-punctuation",
         lambda text, f: f.get("tpl") == "list-member" and f.get("G") == "r12-allow-head" and f.get("R") is False,
         "r12 (listed in the PR body): the r11b head read a joiner or a contrast word only behind a comma and refused 'Run playback on "
         "Bachelor, so locally on Bachelor.' and 'Run playback on Bachelor never here, then run playback locally on Bachelor.' The closed "
         "head grammar admits every member of HeadJoiners / HeadContrasts as its own piece, so a pure venue-routed launch, a joiner and a "
         "verbless host negation pass; the rows are the r12 ALLOW generator (r12-allow-head), refused by master too (`locally` + a "
         "listed launch verb), and each is terminal under the ruling's grammar."),
        ("rule4-r2-route-on-launcher-b-with-a-non-launcher-lead",
         lambda text, f: f.get("tpl") == "seed" and text in RULE4_R2_B_PASS,
         "NA2-RULE4-PER-LAUNCHER-SCOPE-1 r2 (listed in the PR body): 'pwsh -File build.ps1; pwsh -File <script> -Backend cpu on Bachelor.' "
         "(and the app form) has ONE launcher, the second, and it carries its own venue route; the first call is not a playback launcher. "
         "d2f3cd05 (and the r1 head) let the first call's lazy gap run over the ';' so the merged span sat in the unrouted first clause "
         "and the sentence was refused. A launcher's gap now stops at ';' and at the next launcher token, so only the real launcher is "
         "scored, and it is routed (RULE4_R2_B_PASS; 3 rows open, one per separator; the app form is an app launch of its own since r9). "
         "Master refuses them too (its greedy gap scored the match in the first, unrouted clause), so against master these rows are refuse "
         "-> pass flips, as against d2f3cd05."),
    )
    ALLOWED_PREVIOUS_HEAD_PASS_TO_REFUSE = (
        ("r10-strictly-terminal-e1",
         lambda text, f: (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R10 + PromptLintTests.CLAUSE_MUST_REFUSE_R10_OVERREFUSAL)
         or (f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("r10-") and f.get("R") is True),
         "r10, hub ruling HUB-TICK 20261015T1650Z: E1 is strictly terminal -- the tail after the venue phrase must match a closed, verbless "
         "allow-grammar. The r9 tip passed a launch hidden behind a handling clause and an adverb ('..., then read the log to quietly "
         "replay it.'), a launch lead before a destination preposition ('..., then play the clip from the venue chain.'), and every "
         "harmless handling follow-up ('..., then read the log.'): the first two are the r9 keys' blockers (CLAUSE_MUST_REFUSE_R10, the "
         "r10-* generators), the last is the accepted over-refusal of the ruling (CLAUSE_MUST_REFUSE_R10_OVERREFUSAL, "
         "r10-overrefusal-handling), listed in the PR body. Master refuses every one of them too."),
        ("r11b-e1-head-must-be-benign",
         lambda text, f: (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R11)
         or (f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("r11-") and f.get("R") is True),
         "r11b, opus r10 key on d291f184: E1 reads the HEAD as well as the tail. An earlier clause or item that launches somewhere "
         "(or names a host nobody listed: a preposition left once venue-routed phrases are masked) is not benign, and neither is the "
         "marker clause's own prefix; a weak negation never makes a head benign. The r10 tip passed 'Run playback on the hub-VM and "
         "locally on Bachelor.', '... on my rig, then locally on Bachelor.' and the cross-sentence form (CLAUSE_MUST_REFUSE_R11, the "
         "r11-* generators). The accepted over-refusal is any earlier un-routed launch verb of the block ('Run the build, then run "
         "playback locally on Bachelor.', r11-overrefusal-earlier-launch), listed in the PR body. Master refuses every one of them."),
        ("r12-closed-head-grammar",
         lambda text, f: (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R12)
         or (f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("r12-") and f.get("R") is True),
         "r12, opus + sol r11b keys on c574ea89: the HEAD is read by ONE closed whitelist, not by the lint's own verb / host / "
         "preposition lists. The r11b tip passed an earlier sentence or clause with an unlisted verb ('Re-run the arms on this host. "
         "Then run playback locally on Bachelor.', 'Replay the clip here. ...', 'Preview the clip on this tablet. ...') because its "
         "item veto only analysed an item with a listed launch verb and its word boundary hid `run` in `Re-run` and `play` in "
         "`Replay`; the unlisted-verb rows (CLAUSE_MUST_REFUSE_R12, the r12-* generators) now refuse, and master refuses every one of "
         "them. The accepted over-refusal is an unlisted verb with a VENUE route ('Replay the arms on Bachelor, then run playback "
         "locally on Bachelor.', r12-overrefusal-unlisted-verb-routed) and any earlier clause, item or heading outside the grammar, "
         "listed in the PR body."),
        ("r13-executable-is-a-launch-not-an-object",
         lambda text, f: (f.get("tpl") == "seed" and text in PromptLintTests.CLAUSE_MUST_REFUSE_R13)
         or (f.get("tpl") == "list-member" and str(f.get("G", "")).startswith("r13-") and f.get("R") is True),
         "r13, sol r12 key on d2f3cd05 (HUB-VM-LINT-HEAD-EXECUTABLE-AS-OBJECT-1): an executable, or a clip / file argument, standing "
         "alone is a LAUNCH with no route, never an object phrase. The r12 tip read the app executable as a stand-alone object phrase "
         "and passed 'MLVApp.exe <file>; run playback locally on Bachelor.' and its sentence-break and line-break forms "
         "(CLAUSE_MUST_REFUSE_R13, the r13-* generators); they now refuse, and master refuses every one of them. Sol's repro texts "
         "named a real clip file; the fixtures use neutral made-up file arguments instead (the rule is that ANY file argument after an "
         "executable is a launch). An executable that carries its own route, follows a prohibition, or is the marker clause's own "
         "launch still passes (CLAUSE_MUST_PASS_R13)."),
        ("rule4-per-launcher-scope",
         lambda text, f: f.get("tpl") == "seed" and (text in RULE4_SECOND_LAUNCHER_REFUSE or text in RULE4_R2_REFUSE or text in RULE4_R4_REFUSE
                                                     or text in RULE4_R6_REFUSE or text in RULE4_R7_REFUSE or text in RULE4_R2_B_APP_REFUSE
                                                     or text in RULE4_R10_SEEDS),
         "r10 (hub ruling on CoS review 6230713095, B6, listed in the PR body): the app call before a `;` that cuts it from its playback mode "
         "('Run <app> <clip>; add <mode>.', RULE4_R10_NAMED) is a launch of its own and needs its own route; master refuses the CoS rows "
         "(its app gap crossed the `;`), so against master they are no flip. The no-argument form ('Run <app>; add <mode>.', RULE4_R10_NOARG) "
         "refuses under the same rule: a tightening, master passes most of it. "
         "r9 (hub ruling on CoS review 6230178238, listed in the PR body): the 15 rows `<app> <clip><sep><routed script> on Bachelor.` "
         "(RULE4_R2_B_APP_REFUSE) are an accepted over-refusal -- the first clause is an app launch with a clip and no route of its own. "
         "NA2-RULE4-PER-LAUNCHER-SCOPE-1, CoS post-merge Blocker on #448 (ask 6216180502): a venue-routed first launcher no longer "
         "exempts a second, unrouted one after ';', ', then' or ' then' (RULE4_SECOND_LAUNCHER_REFUSE). The d2f3cd05 lint passed every "
         "one of them (rule 4 read only the first launcher occurrence), and master passes them too. r2 (CoS review of 75cb00e1): a "
         "launcher's gap stops at ';' and at the next pwsh / powershell / app token and spans of different clauses never merge, so "
         "RULE4_R2_REFUSE (cross-clause pairs, ` or `, a route on launcher B only, mixed styles) refuses as well. r4: the quoted call "
         "and a launcher name inside a path argument (RULE4_R4_REFUSE), passed by d2f3cd05 and master alike. r6: an app launch whose clip "
         "follows an option, has no extension, or is a quoted path with a space (RULE4_R6_REFUSE): d2f3cd05 and master "
         "refuse 60 of the 182 RED rows (the six B1 rows and both B2 rows among them) and pass the other 122, which are the rows that flip. "
         "r7: any first argument after the app that is not the next launcher is a launch of its own (RULE4_R7_REFUSE, the generated "
         "argument-grammar sweep): d2f3cd05 and master refuse only the rows whose first app call reaches a mode flag over a later "
         "launcher (196 of the 913 unrouted rows, the B3 rows among them) and pass the rest, which are the rows that flip."),
        ("rule4-sentence-split-and-codespan",
         lambda text, f: f.get("tpl") == "seed" and text in RULE4_SPLIT_SEEDS,
         "NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (CoS review 6231429063 soft notes on #465, amend (a) of the r10 keys; listed in the PR "
         "body): refuse-only tightenings that d2f3cd05, the pin 2f8d1a97 and master all pass. An orphan mode flag reaches the app call of the "
         "adjacent sentence, and the app and script tokens close with a backtick (a markdown code span)."),
        ("hub-hosts-add-pc-mini3-host-name",
         lambda text, f: f.get("tpl") == "list-member" and f.get("R") is True and "pc-mini3" in text.lower(),
         "HUB-HOSTS-ADD-PC-MINI3-1 (adversary A2 on 76728e64, listed in the PR body): PC-MINI3, the hub host since 2026-11-14, joins "
         "hub-hosts.json, so the lint's HostNames gains 'pc-mini3' (and $hostMarker 'on pc-mini3'), exactly as 'virtual-ten' is listed. "
         "The new member's own defeater rows ('<launcher> -Backend cpu on Bachelor and pc-mini3.') name the local hub as a second locus "
         "and refuse, like their 'virtual-ten' twins; d2f3cd05 had no such member and passed them. Refuse-only."),
    )

    # CI-LINTDIFF-PIN-HOSTED-COST-1 spawn ceiling: the most pwsh processes this class may start. Derivation, for the widest case (a baseline
    # and a previous head that both differ from the candidate): 1 word-list probe + 3 distinct lints x BATCH_SHARDS (6) shards + 3
    # multi-line probes (_json_counts: candidate, previous head, master) + 2 probes of test_a_lint_text_is_evaluated_once_per_corpus
    # + 1 probe of test_a_slow_probe_fails_typed_with_its_name_and_elapsed_time = 25. Before the change the same case started
    # 3 tests x (1 word-list probe + 2 lints x 6 shards) + 3 multi-line probes = 42.
    # CI-LINTDIFF-PIN-DETERMINISM-WITNESS-1 adds 3 single-shard probes (a 3-row corpus is one shard): the WITNESS_ROWS corpus (shared by the
    # changed-corpus and reordered-corpus tests, whichever runs first starts it), the changed corpus and the reordered corpus; the
    # cached-failure test starts none (its collector is stubbed) = 28.
    # Dot item 3: 28 counts LOGICAL probes, i.e. the entries of _PWSH_SPAWNS. PHYSICAL launches are a different number: a probe whose pwsh dies of the
    # recognized start fault (_is_start_crash) is launched once more (_collect_counts, _run_retrying_start_fault), uncounted, so the worst case is
    # 28 logical probes = 56 physical launches, and the ceiling is not loosened for it. The numbers above are unchanged: the code's count is still 28.
    MAX_PWSH_SPAWNS = 28

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-diff-"))
        cls.spawns_before = len(_PWSH_SPAWNS)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)
        started = _PWSH_SPAWNS[cls.spawns_before:]
        if len(started) > cls.MAX_PWSH_SPAWNS:
            raise AssertionError(f"LintDifferentialPinTests started {len(started)} pwsh processes, ceiling {cls.MAX_PWSH_SPAWNS}: {started}")

    def test_the_corpus_row_count_is_pinned(self):
        """CI-LINTDIFF-PIN-HOSTED-COST-1 guard (a): the rows the pin evaluates are the rows it evaluated before the cost cut."""
        corpus = _full_differential_corpus(self.tmp)
        self.assertEqual(DIFFERENTIAL_CORPUS_ROWS, len(corpus),
                         "the differential corpus changed size; if a catalogue or a lint word list grew on purpose, raise "
                         "DIFFERENTIAL_CORPUS_ROWS in the same commit, and never lower it without a reviewed reason")

    def test_a_lint_text_is_evaluated_once_per_corpus(self):
        """CI-LINTDIFF-PIN-HOSTED-COST-1 guard (b): equal lint texts share one evaluation (a copy, even with other line endings), a repeat
        of the same corpus spawns nothing, and a different lint text is its own evaluation -- no verdict is ever borrowed across lints."""
        rows = ["Run playback locally.", "Run playback on Bachelor.", "Build the console tests."]
        same = self.tmp / "same-lint.ps1"
        same.write_bytes(LINT_PS1.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        other = self.tmp / "other-lint.ps1"
        other.write_bytes(LINT_PS1.read_bytes() + b"\n# a different blob\n")
        start = len(_PWSH_SPAWNS)
        first, copy = _corpus_counts([LINT_PS1, same], rows, self.tmp, "once")
        self.assertEqual(first, copy)
        self.assertEqual(1, len(_PWSH_SPAWNS) - start, "two equal lint texts must start one probe")
        again, = _corpus_counts([LINT_PS1], rows, self.tmp, "once-again")
        self.assertEqual(first, again)
        self.assertEqual(1, len(_PWSH_SPAWNS) - start, "a corpus already evaluated under a lint must not start a probe")
        different, = _corpus_counts([other], rows, self.tmp, "once-other")
        self.assertEqual(2, len(_PWSH_SPAWNS) - start, "a different lint text is evaluated by its own probe")
        self.assertEqual(len(rows), len(different))
        self.assertGreater(first[0], 0, "`Run playback locally.` is refused: the cached verdicts are real counts")

    # CI-LINTDIFF-PIN-DETERMINISM-WITNESS-1 (Dot's record of #501, cos-feedback/mlv-app/pr-501.md line 25): committed witnesses that the
    # _corpus_counts key carries the corpus digest and that a cached failure is reused. The rows are not test_a_lint_text_is_evaluated_once_
    # per_corpus's, so neither test depends on which of them runs first; W1 and W2 share this base corpus, and each measures only the spawn
    # delta of its own call (the base call starts 1 probe or, when the other already ran, none).
    WITNESS_ROWS = ["Run playback locally now.", "Run playback on Bachelor now.", "Build the console tests."]

    def test_a_changed_corpus_under_unchanged_lint_bytes_is_its_own_evaluation(self):
        """CI-LINTDIFF-PIN-DETERMINISM-WITNESS-1 (W1, Dot's #501 record): one row swapped, the lint bytes unchanged -> exactly one new
        probe, and the swapped row carries its own verdict, never the earlier corpus's."""
        base, = _corpus_counts([LINT_PS1], self.WITNESS_ROWS, self.tmp, "w1-base")
        self.assertGreater(base[0], 0, "`Run playback locally now.` is refused")
        self.assertEqual(0, base[1], "`Run playback on Bachelor now.` passes")
        changed_rows = [self.WITNESS_ROWS[1], self.WITNESS_ROWS[1], self.WITNESS_ROWS[2]]  # row 0: the refused row swapped for a passing one
        start = len(_PWSH_SPAWNS)
        changed, = _corpus_counts([LINT_PS1], changed_rows, self.tmp, "w1-changed")
        self.assertEqual(1, len(_PWSH_SPAWNS) - start, "a corpus that differs in one row is a different key: one new probe")
        self.assertEqual([base[1], base[1], base[2]], changed, "each row of the changed corpus carries its own verdict")
        self.assertNotEqual(base[0], changed[0], "row 0 must not borrow the earlier corpus's verdict")

    def test_a_reordered_corpus_under_unchanged_lint_bytes_follows_the_new_order(self):
        """CI-LINTDIFF-PIN-DETERMINISM-WITNESS-1 (W2, Dot's #501 record): the same rows in another order are a different key (one new
        probe) and the verdicts follow the new order -- no positional verdict is borrowed."""
        base, = _corpus_counts([LINT_PS1], self.WITNESS_ROWS, self.tmp, "w2-base")
        self.assertNotEqual(base[0], base[1], "the witness needs rows whose verdicts differ")
        order = [2, 0, 1]
        start = len(_PWSH_SPAWNS)
        reordered, = _corpus_counts([LINT_PS1], [self.WITNESS_ROWS[i] for i in order], self.tmp, "w2-reordered")
        self.assertEqual(1, len(_PWSH_SPAWNS) - start, "the same rows in another order are a different key: one new probe")
        self.assertEqual([base[i] for i in order], reordered, "the verdicts are the earlier ones permuted the same way as the rows")
        self.assertNotEqual(base, reordered)

    def test_a_cached_failure_is_reused_without_respawning(self):
        """CI-LINTDIFF-PIN-DETERMINISM-WITNESS-1 (W3, Dot's #501 record): once a (lint, corpus) evaluation failed, the next call for the
        same key raises the same message and starts nothing. The failure is produced by a collector that raises (no real probe, 0 pwsh)."""
        rows = ["Cached-failure witness row one.", "Cached-failure witness row two."]
        known = set(_COUNT_CACHE)
        starts: list = []
        collects: list = []

        def start_nothing(lint, texts, work, tag, shards):
            starts.append(tag)

        def collect_fails(shards, deadline=None):
            collects.append(shards)
            raise AssertionError("witness probe failed: boom")

        spawns = len(_PWSH_SPAWNS)
        try:
            with mock.patch.object(sys.modules[__name__], "_start_shards", start_nothing), \
                    mock.patch.object(sys.modules[__name__], "_collect_shards", collect_fails):
                with self.assertRaises(AssertionError) as first:
                    _corpus_counts([LINT_PS1], rows, self.tmp, "w3")
                self.assertEqual(1, len(starts), "the first call evaluates")
                with self.assertRaises(AssertionError) as second:
                    _corpus_counts([LINT_PS1], rows, self.tmp, "w3-again")
        finally:
            for key in set(_COUNT_CACHE) - known:
                del _COUNT_CACHE[key]
        self.assertEqual("witness probe failed: boom", str(first.exception))
        self.assertEqual(str(first.exception), str(second.exception), "the cached failure is re-raised with the same message")
        self.assertEqual(1, len(starts), "the second call must not start an evaluation")
        self.assertEqual(1, len(collects), "the second call must not collect (re-evaluate) either")
        self.assertEqual(spawns, len(_PWSH_SPAWNS), "a cached failure starts no pwsh")

    def test_a_slow_probe_fails_typed_with_its_name_and_elapsed_time(self):
        """CI-LINTDIFF-PIN-HOSTED-COST-1 bound: a probe that outlives the budget raises an AssertionError naming it, not TimeoutExpired."""
        probe = self.tmp / "slow-probe.ps1"
        _write_probe(probe, "Start-Sleep -Seconds 60\n")
        proc = _popen_pwsh(probe)
        try:
            with self.assertRaises(AssertionError) as caught:
                _collect_counts(proc, 3, time.monotonic() + 1)
        finally:
            _kill(proc)
        self.assertIn("slow-probe.ps1", str(caught.exception))
        self.assertIn("elapsed", str(caught.exception))
        self.assertLessEqual(LINT_PROBE_BOUND_SEC, 600)

    def test_r11_multiline_rows_flip_only_as_listed_against_master_and_the_previous_head(self):
        """r11b / r12: the single-line differential corpus cannot hold a line break, so every multi-line catalogue row is run through
        master, the previous PR head and this lint here. A flip against the previous head needs a reason: NOTHING opens (the hard-wrap
        rows opened against d291f184 in r11b and are the previous head's own verdict now), and the only rows that close are the r12
        multi-line rows (an earlier unlisted launch, an earlier heading outside the closed head grammar)."""
        refuse_rows = (PromptLintTests.CLAUSE_MUST_REFUSE_R8_MULTILINE + PromptLintTests.CLAUSE_MUST_REFUSE_R10_MULTILINE
                       + PromptLintTests.CLAUSE_MUST_REFUSE_R11_MULTILINE + PromptLintTests.CLAUSE_MUST_REFUSE_R12_MULTILINE
                       + PromptLintTests.CLAUSE_MUST_REFUSE_R13_MULTILINE)
        pass_rows = (PromptLintTests.CLAUSE_MUST_PASS_R8_MULTILINE + PromptLintTests.CLAUSE_MUST_PASS_R11_MULTILINE
                     + PromptLintTests.CLAUSE_MUST_PASS_R12_MULTILINE)
        texts = list(refuse_rows + pass_rows)
        base = _baseline_lint_source()
        prev_ref, prev_text = _require_previous_head_lint()
        (self.tmp / "ml-prev.ps1").write_text(prev_text, encoding="utf-8")
        cand = _json_counts(LINT_PS1, texts, self.tmp, "ml-cand")
        prev = _json_counts(self.tmp / "ml-prev.ps1", texts, self.tmp, "ml-prev")
        for text, n in zip(texts, cand):
            self.assertEqual(text in refuse_rows, n > 0, f"candidate verdict of {text!r}")
        opened = [t for t, c, p in zip(texts, cand, prev) if p > 0 and c == 0]
        closed = [t for t, c, p in zip(texts, cand, prev) if p == 0 and c > 0]
        self.assertEqual([], opened, f"against {prev_ref}: no multi-line refuse -> pass flip is allowed in r12")
        self.assertEqual([], [t for t in closed if t not in PromptLintTests.CLAUSE_MUST_REFUSE_R11_MULTILINE + PromptLintTests.CLAUSE_MUST_REFUSE_R12_MULTILINE
                              + PromptLintTests.CLAUSE_MUST_REFUSE_R13_MULTILINE],
                         f"against {prev_ref}: an unlisted multi-line pass -> refuse flip")
        # the previous head (d2f3cd05) is r12's own tip, so the r12 rows are its verdict now; the r13 rows are this round's closures
        self.assertEqual(sorted(PromptLintTests.CLAUSE_MUST_REFUSE_R13_MULTILINE), sorted(t for t in closed if t in PromptLintTests.CLAUSE_MUST_REFUSE_R13_MULTILINE),
                         f"against {prev_ref}: every r13 multi-line refusal row must be a closure (RED at the previous head)")
        if base is not None and base[1].replace("\r\n", "\n") != LINT_PS1.read_text(encoding="utf-8").replace("\r\n", "\n"):
            (self.tmp / "ml-master.ps1").write_text(base[1], encoding="utf-8")
            master = _json_counts(self.tmp / "ml-master.ps1", texts, self.tmp, "ml-master")
            flipped = [t for t, c, m in zip(texts, cand, master) if m > 0 and c == 0]
            allowed = (PromptLintTests.CLAUSE_MUST_PASS_R8_MULTILINE + PromptLintTests.CLAUSE_MUST_PASS_R11_MULTILINE
                       + PromptLintTests.CLAUSE_MUST_PASS_R12_MULTILINE)
            self.assertEqual([], [t for t in flipped if t not in allowed], f"against {base[0]}: an unlisted multi-line refuse -> pass flip")

    def test_no_unlisted_flip_against_the_baseline(self):
        ref, opened, closed, size = _differential_flips(self.tmp)
        self.assertGreaterEqual(size, 1000, "the corpus shrank; the pin no longer samples the wording space")
        self.assertEqual(DIFFERENTIAL_CORPUS_ROWS, size, "every pinned corpus row is evaluated against the baseline and the candidate")
        problems = _pin_problems(opened, closed, self.ALLOWED_REFUSE_TO_PASS, self.ALLOWED_PASS_TO_REFUSE)
        self.assertEqual(
            [], problems,
            f"baseline {ref}: a safety guard may open or close only on purpose -- fix the lint, or add an allow-list entry with its reason.")
        # Every catalogue row that must be refused is a corpus seed and must not be among the flips at all.
        flipped = {text for text, _ in opened}
        for text in (PromptLintTests.CLAUSE_MUST_REFUSE + PromptLintTests.CLAUSE_MUST_REFUSE_R10 + PromptLintTests.CLAUSE_MUST_REFUSE_R10_OVERREFUSAL
                     + PromptLintTests.CLAUSE_MUST_REFUSE_R11 + PromptLintTests.CLAUSE_MUST_REFUSE_R12 + PromptLintTests.CLAUSE_MUST_REFUSE_R13):
            self.assertNotIn(text, flipped, text)

    def test_no_refuse_to_pass_flip_against_the_previous_pr_head(self):
        """r7 (CoS Prevention): the same corpus against the lint of the PR head this round started from. Nothing a previous head refused
        may pass on this one without an entry (reason) in ALLOWED_PREVIOUS_HEAD_REFUSE_TO_PASS -- and the PR body lists it."""
        ref, opened, closed, size = _differential_flips(self.tmp, previous_head=True)
        self.assertEqual(PREVIOUS_PR_HEAD[:8], ref)
        self.assertGreaterEqual(size, 1000, "the corpus shrank; the pin no longer samples the wording space")
        self.assertEqual(DIFFERENTIAL_CORPUS_ROWS, size, "every pinned corpus row is evaluated against the previous head and the candidate")
        problems = _pin_problems(opened, closed, self.ALLOWED_PREVIOUS_HEAD_REFUSE_TO_PASS, self.ALLOWED_PREVIOUS_HEAD_PASS_TO_REFUSE)
        self.assertEqual(
            [], problems,
            f"previous PR head {ref}: this round opened or closed a wording the previous head decided the other way -- fix the lint, or "
            f"add an allow-list entry with its reason (and list the flip in the PR body).")
        # every catalogue row that must be refused (this round's and every earlier round's) is refused by the previous head's own
        # verdict OR is one of this round's listed closures; none may be among the opened flips
        flipped = {text for text, _ in opened}
        for text in (PromptLintTests.CLAUSE_MUST_REFUSE + PromptLintTests.CLAUSE_MUST_REFUSE_R7 + PromptLintTests.CLAUSE_MUST_REFUSE_R8
                     + PromptLintTests.CLAUSE_MUST_REFUSE_R10 + PromptLintTests.CLAUSE_MUST_REFUSE_R10_OVERREFUSAL
                     + PromptLintTests.CLAUSE_MUST_REFUSE_R11 + PromptLintTests.CLAUSE_MUST_REFUSE_R12 + PromptLintTests.CLAUSE_MUST_REFUSE_R13):
            self.assertNotIn(text, flipped, text)

    def test_previous_pr_head_is_an_ancestor_of_head(self):
        """A rebase or a history rewrite that drops PREVIOUS_PR_HEAD must fail here, not silently leave a baseline nobody can reach."""
        _require_previous_head_lint()  # skips (or fails in hosted CI) exactly like the differential does
        done = subprocess.run(["git", "-C", str(ROOT), "merge-base", "--is-ancestor", PREVIOUS_PR_HEAD, "HEAD"], capture_output=True, timeout=60,
                              env=_git_env())
        self.assertEqual(0, done.returncode, f"PREVIOUS_PR_HEAD {PREVIOUS_PR_HEAD[:8]} is not an ancestor of HEAD; move it to the head this round started from")

    def test_the_previous_head_ceiling_is_empty_or_every_entry_has_a_reason(self):
        for name, _, reason in self.ALLOWED_PREVIOUS_HEAD_REFUSE_TO_PASS + self.ALLOWED_PREVIOUS_HEAD_PASS_TO_REFUSE:
            self.assertTrue(reason.strip(), name)
        row = ("Run playback locally since Bachelor is busy.", {"tpl": "marker-connective-noun"})
        self.assertTrue(_pin_problems([row], [], self.ALLOWED_PREVIOUS_HEAD_REFUSE_TO_PASS, self.ALLOWED_PREVIOUS_HEAD_PASS_TO_REFUSE),
                        "an unlisted refuse -> pass flip against the previous head must fail the pin")

    def test_identical_baseline_passes(self):
        """Once this change is on master the baseline IS the candidate: no flips, and the pin must pass (it failed on r2, whose entries
        were each required to match a flip)."""
        ref, opened, closed, size = _differential_flips(self.tmp, baseline_text=LINT_PS1.read_text(encoding="utf-8"))
        self.assertEqual("candidate-itself", ref)
        self.assertEqual(DIFFERENTIAL_CORPUS_ROWS, size, "the identical-baseline state covers every pinned corpus row too")
        self.assertEqual(([], []), ([t for t, _ in opened], [t for t, _ in closed]))
        self.assertEqual([], _pin_problems(opened, closed, self.ALLOWED_REFUSE_TO_PASS, self.ALLOWED_PASS_TO_REFUSE))

    def test_the_pin_bites_on_an_unlisted_flip_in_either_direction(self):
        row = ("Run playback locally since Bachelor is busy.", {"tpl": "marker-connective-noun"})
        self.assertTrue(_pin_problems([row], [], self.ALLOWED_REFUSE_TO_PASS, self.ALLOWED_PASS_TO_REFUSE))
        self.assertTrue(_pin_problems([], [row], self.ALLOWED_REFUSE_TO_PASS, self.ALLOWED_PASS_TO_REFUSE))
        self.assertEqual([], _pin_problems([], [], self.ALLOWED_REFUSE_TO_PASS, self.ALLOWED_PASS_TO_REFUSE),
                         "allow-list entries are a ceiling, never a required set")
        self.assertTrue(_pin_problems([], [], (("no-reason", lambda t, f: True, " "),), ()))


@requires_pwsh
class CultureIndependenceTests(unittest.TestCase):
    """r14c (sol r12d, CHANGES_REQUESTED on PR #465 r11/r12). The lint's verdict must not depend on the culture a process warmed its cached
    Regex objects under, nor on the culture it is called under. tr-TR is the case: its (?i) table pairs I with the dotless i, so a pattern built
    there does not match "ON THIS HOST". dc124533 built every pattern under the culture of the call itself; r11 built each once per process, so a
    process warmed under tr-TR allowed under en-US what dc124533 refused (and the reverse order refused a venue-routed sentence dc124533 allowed).
    The reference for every row is the lint run alone under en-US, the behaviour dc124533 has under every culture but tr / az."""

    DOTTED = chr(0x130)
    DOTLESS = chr(0x131)
    REFUSE = (
        "Run playback ON THIS HOST.", "RUN PLAYBACK ON THIS HOST.", "Run playback on this host.", "Run playback ON THIS HUB.",
        "Run playback ON THIS MACHINE.", "Run playback ON THIS BOX.", "Run playback ON VIRTUAL-TEN.", "Run playback LOCALLY.",
        "Run the GUI smoke HERE.", "Run playback ON TH" + DOTTED + "S HOST.", "Run playback on th" + DOTTED + "s host.",
    )
    PASS = ("Run playback LOCALLY ON BACHELOR THROUGH THE VENUE CHAIN.",)
    # a wording that sits on the edge of the Turkish case table: only parity with the en-US run is asserted, not a verdict
    PARITY = ("Run playback on th" + DOTLESS + "s host.", "Run playback ON THE VM.", "Run playback ON THE HOST, not on Bachelor.")
    SEQUENCES = (
        ("tr-TR", "en-US"), ("en-US", "tr-TR"), ("az-Latn-AZ", "en-US"), ("tr-TR", "az-Latn-AZ", "en-US", "invariant"),
        ("invariant", "en-US", "az-Latn-AZ", "tr-TR"), ("en-US", "invariant", "tr-TR", "en-US", "az-Latn-AZ"),
    )

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-culture-"))
        cls.rows = list(cls.REFUSE + cls.PASS + cls.PARITY)
        cls.reference = _culture_sequence_counts(LINT_PS1, cls.rows, ("en-US",), cls.tmp, "ref")[0]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_the_en_us_reference_refuses_and_passes_the_listed_rows(self):
        verdicts = dict(zip(self.rows, self.reference))
        for text in self.REFUSE:
            self.assertGreater(verdicts[text], 0, f"{text!r} is not refused under en-US")
        for text in self.PASS:
            self.assertEqual(0, verdicts[text], f"{text!r} is refused under en-US")

    def test_a_process_warmed_under_turkish_still_refuses_under_english(self):
        """The sol r12d repro: warm under tr-TR, switch to en-US, lint "Run playback ON THIS HOST." -> must stay refused."""
        steps = _culture_sequence_counts(LINT_PS1, self.rows, ("tr-TR", "en-US"), self.tmp, "tr-en")
        for culture, counts in zip(("tr-TR", "en-US"), steps):
            verdicts = dict(zip(self.rows, counts))
            for text in self.REFUSE:
                self.assertGreater(verdicts[text], 0, f"warmed under tr-TR, called under {culture}: {text!r} is allowed")

    def test_a_process_warmed_under_english_still_refuses_under_turkish_and_still_passes_the_routed_sentence(self):
        steps = _culture_sequence_counts(LINT_PS1, self.rows, ("en-US", "tr-TR"), self.tmp, "en-tr")
        for culture, counts in zip(("en-US", "tr-TR"), steps):
            verdicts = dict(zip(self.rows, counts))
            for text in self.REFUSE:
                self.assertGreater(verdicts[text], 0, f"warmed under en-US, called under {culture}: {text!r} is allowed")
            for text in self.PASS:
                self.assertEqual(0, verdicts[text], f"warmed under en-US, called under {culture}: {text!r} is refused")

    def test_the_routed_sentence_passes_after_a_turkish_warm_up(self):
        """The reverse direction of the fail-open: a Turkish-warmed cache REFUSED a venue-routed sentence dc124533 allows under en-US."""
        steps = _culture_sequence_counts(LINT_PS1, list(self.PASS), ("tr-TR", "en-US", "tr-TR"), self.tmp, "routed")
        for culture, counts in zip(("tr-TR", "en-US", "tr-TR"), steps):
            self.assertEqual([0] * len(self.PASS), counts, f"{culture}: the venue-routed sentence is refused")

    def test_every_order_of_cultures_in_one_process_gives_the_en_us_result_row_for_row(self):
        for number, sequence in enumerate(self.SEQUENCES):
            steps = _culture_sequence_counts(LINT_PS1, self.rows, sequence, self.tmp, f"seq{number}")
            self.assertEqual(len(sequence), len(steps), sequence)
            for culture, counts in zip(sequence, steps):
                drift = [(t, want, got) for t, want, got in zip(self.rows, self.reference, counts) if want != got]
                self.assertEqual([], drift, f"sequence {sequence}, called under {culture}: rows that differ from the en-US run (text, en-US, got)")

    def test_a_regex_reads_its_case_table_at_construction_not_at_match(self):
        """The premise of the fix, measured on the runtime that runs the lint: a pattern built under tr-TR misses an upper-case I whatever the
        match-time culture is, and one built under en-US matches it whatever the match-time culture is. If .NET ever changes this, the fix's
        reasoning (and New-LintRegex) must be revisited, so it fails here."""
        probe = self.tmp / "premise-probe.ps1"
        _write_probe(
            probe,
            "function Use-Culture([string]$n) { [System.Globalization.CultureInfo]::CurrentCulture = [System.Globalization.CultureInfo]::GetCultureInfo($n) }\n"
            "$out = New-Object System.Collections.Generic.List[string]\n"
            "foreach ($built in @('tr-TR', 'en-US')) {\n"
            "    Use-Culture $built\n"
            "    $rx = [regex]::new('(?i)this')\n"
            "    foreach ($matched in @('en-US', 'tr-TR')) { Use-Culture $matched; $out.Add(\"$built|$matched|\" + [int]$rx.IsMatch('THIS')) }\n"
            "}\n"
            "$out\n",
        )
        # r22 (sibling of adversary advisory A13 on 2cfd95d1): bytes and LF-only records, so no other separator invents a record.
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)], capture_output=True, timeout=120)
        stdout = _probe_text(done.stdout)
        self.assertEqual(0, done.returncode, _probe_text(done.stderr))
        self.assertEqual(["tr-TR|en-US|0", "tr-TR|tr-TR|0", "en-US|en-US|1", "en-US|tr-TR|1", ""], re.split(r"\r?\n", stdout), repr(stdout))

    def test_every_regex_is_built_by_new_lintregex_under_en_us(self):
        self.assertEqual([], _regex_construction_problems(LINT_PS1.read_text(encoding="utf-8")))

    def test_the_construction_pin_bites(self):
        """Mutations of the lint source, each of which must be reported: a Regex built outside New-LintRegex (new, a static call, two casts, -as, New-Object), the
        build culture dropped, the restore dropped, and the function removed."""
        text = LINT_PS1.read_text(encoding="utf-8")
        self.assertEqual([], _regex_construction_problems(text))
        anchor = "    $rx = $script:LintRegexCache[$Pattern]\n"
        self.assertIn(anchor, text)
        for what, line in (("new", "    $dodge = [regex]::new('x')\n"), ("static", "    $dodge = [regex]::IsMatch('a', 'b')\n"),
                           ("cast", "    $dodge = [regex]'x'\n"), ("cast-variable", "    $dodge = [regex]$Pattern\n"),
                           ("as", "    $dodge = $Pattern -as [regex]\n"), ("object", "    $dodge = New-Object System.Text.RegularExpressions.Regex 'x'\n")):
            self.assertTrue(_regex_construction_problems(text.replace(anchor, anchor + line, 1)), what)
        self.assertTrue(_regex_construction_problems(text.replace("CurrentCulture = $script:LintBuildCulture", "CurrentCulture = $saved", 1)), "culture dropped")
        self.assertTrue(_regex_construction_problems(text.replace("finally {", "catch {", 1)), "restore dropped")
        self.assertTrue(_regex_construction_problems(text.replace("function New-LintRegex", "function New-OtherRegex", 1)), "function removed")
        self.assertTrue(_regex_construction_problems(text.replace("GetCultureInfo('en-US')", "GetCultureInfo('tr-TR')")), "wrong culture")


# LINT-CACHE-COLD-WARM-TESTS-1 (acting-cos Dot r12 record, PR #465). The r11 cache ($script:LintPatternSet, $script:LintRegexCache) lives for the life of
# a process, so a verdict can depend on what EARLIER calls left behind. Every other test here lints each prompt in a process of its own, or one
# corpus pass; these drive several calls through ONE process and compare each verdict with the verdict of the same prompt in a process of its own.
def _probe_tail(text: "str | bytes | None", limit: int = 300) -> str:
    """The last `limit` characters of a probe stream, or the literal <no output>: a failure message must never end in an empty colon."""
    if isinstance(text, bytes):
        text = text.decode("utf-8", errors="replace")
    text = (text or "").strip()
    return repr(text[-limit:]) if text else "<no output>"


# CI-FLAKE-LINT-CACHE-PROBE-SIGSEGV-1: a hosted pwsh sometimes segfaults at start-up (rc=-11, no output, ~1-2 s: runs 39749674283, 40331627659,
# 41000650226), before it reads the probe. That one shape is retried once; every other failure, and a second crash, still fails as before.
LINT_PROBE_START_WINDOW_SEC = 5
LINT_PROBE_CRASH_SIGNALS = frozenset({4, 6, 7, 8, 11})  # SIGILL, SIGABRT, SIGBUS, SIGFPE, SIGSEGV: the interpreter faulting; never SIGKILL / SIGTERM / SIGINT


_PWSH_IDENTITY_CACHE: dict = {}  # PWSH -> its identity string, once a `--version` has been asked
_PWSH_IDENTITY_LOCK = threading.Lock()  # one `--version` at a time: the four fresh probes of LintCacheColdWarmTests fail together


def _pwsh_identity(remaining: "float | None" = None) -> str:
    """The interpreter path and `--version`, looked up once per process (only a failure asks for it); it never raises, so it cannot hide the failure it explains.
    `remaining` is what is left of the caller's budget: the lookup is bounded by the smaller of 30 s and that (waiting for a lookup another thread is already
    making is part of it), and a cold lookup with nothing left starts no subprocess at all (it says so, and caches nothing). Concurrent cold callers share
    one query: the first asks, the others wait for its answer inside their own budget."""
    if not PWSH:
        return "pwsh not on PATH"
    if PWSH not in _PWSH_IDENTITY_CACHE:
        timeout = 30 if remaining is None else min(30, remaining)
        if timeout <= 0:
            return f"{PWSH} (version not probed (budget spent))"
        give_up = time.monotonic() + timeout
        if not _PWSH_IDENTITY_LOCK.acquire(timeout=timeout):
            return f"{PWSH} (version not probed (another lookup was still running))"
        try:
            if PWSH not in _PWSH_IDENTITY_CACHE:  # whoever held the lock may have answered while this caller waited
                timeout = give_up - time.monotonic()
                if timeout <= 0:
                    return f"{PWSH} (version not probed (budget spent))"
                try:
                    done = subprocess.run([PWSH, "--version"], capture_output=True, text=True, timeout=timeout)
                    version = (done.stdout or done.stderr).strip() or f"version unknown (rc={done.returncode})"
                except Exception as error:  # a crashing interpreter may crash here too
                    version = f"version unknown ({type(error).__name__})"
                _PWSH_IDENTITY_CACHE[PWSH] = f"{PWSH} ({version})"
        finally:
            _PWSH_IDENTITY_LOCK.release()
    return _PWSH_IDENTITY_CACHE[PWSH]


_PWSH_IDENTITY_REAL = _pwsh_identity  # the tests replace the module name; this keeps the real function reachable


# CI-FLAKE-LINT-CACHE-PROBE-START-CRASH-WITH-OUTPUT-1: PR #745 e78a9ab8, run 41585926746, job 125751263016 (Repo Hygiene Python ubuntu shard 3/4), fresh12:
# rc=-6 after 0.9 s with stdout = the banner below and stderr ending "...Exception: The given assembly name was invalid.\nFile name: 'System.Collections.
# Specialized, Version=10.0.0.0, Culture=neutral, PublicKey<garbage>'\n   at System.Reflection.AssemblyNameParser.Parse(ReadOnlySpan`1 name)\n   at System.
# Reflection.AssemblyName.ParseAsAssemblySpec(Char* pAssemblyName, Void* pAssemblySpec)". The same start crash, but it said something. Only these literals
# count as "something"; a probe row (`"op"`, the JSON _cache_probe parses) or any other text makes it a real failure.
LINT_PROBE_CRASH_BANNER = "An error has occurred that was not properly handled. Additional information is shown below. The PowerShell process will exit."
LINT_PROBE_ASSEMBLY_LOAD = "The given assembly name was invalid."
# Every accepted stderr line is matched WHOLE (adversary r1 A1): the message line may only carry an exception-type prefix, the File name line ends in the
# public key (its token may be garbled into non-ASCII, as in the real log), and a frame's parameters are `Type name` pairs. Nothing else may follow.
_LINT_PROBE_ASSEMBLY_MESSAGE = re.compile(r"^(?:Unhandled exception\.\s+)?(?:--->\s+)?(?:System\.[A-Za-z0-9_.]*Exception:\s+)?" + re.escape(LINT_PROBE_ASSEMBLY_LOAD) + "$")
_LINT_PROBE_ASSEMBLY_FILE = re.compile(r"^File name: 'System\.[A-Za-z0-9_.]+, Version=\d+(?:\.\d+){3}, Culture=[A-Za-z0-9-]+, PublicKey(?:Token=(?:[0-9a-f]{1,16}|null))?[^\x00-\x7f]*'$")
# CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1: the real logs print the token cut short -- `PublicKeyToken=b03f5f7f11d50a3'` (15 of 16 hex, run 42465921249) and
# `PublicKeyToken=b0ﾰ'` (run 40208899717) -- so 1..16 hex digits are accepted before the optional garbage; the line must still end in the closing quote.
_LINT_PROBE_FRAME_PARAM = r"[A-Za-z0-9_.`<>\[\]]+[*&]? [A-Za-z0-9_]+"
_LINT_PROBE_DOTNET_FRAME = re.compile(rf"^at System\.[A-Za-z0-9_.`]+\((?:{_LINT_PROBE_FRAME_PARAM}(?:, {_LINT_PROBE_FRAME_PARAM})*)?\)$")


def _only_start_crash_text(stdout: "str | bytes | None", stderr: "str | bytes | None") -> bool:
    """True when the output is empty, or is made ONLY of the pwsh crash banner (stdout) and/or the .NET assembly-load failure (stderr: its message line, its
    `File name:` line and its System.* stack frames) with at least one of the two present. Any other line, and any probe row, is False."""
    streams = [text.decode("utf-8", errors="replace") if isinstance(text, bytes) else (text or "") for text in (stdout, stderr)]
    if not any(text.strip() for text in streams):
        return True  # the original SIGSEGV shape: it said nothing
    out_lines, err_lines = ([line.strip() for line in text.splitlines() if line.strip()] for text in streams)
    if any('"op"' in line for line in out_lines + err_lines):
        return False  # a probe row: the probe ran, so this is not a start-up abort
    if any(line != LINT_PROBE_CRASH_BANNER for line in out_lines):
        return False
    if not all(_LINT_PROBE_ASSEMBLY_MESSAGE.match(line) or _LINT_PROBE_ASSEMBLY_FILE.match(line) or _LINT_PROBE_DOTNET_FRAME.match(line) for line in err_lines):
        return False
    return bool(out_lines) or any(_LINT_PROBE_ASSEMBLY_MESSAGE.match(line) for line in err_lines)


def _is_start_crash(done: "subprocess.CompletedProcess", elapsed: float) -> bool:
    """An interpreter start crash: died of a fault signal inside the start-up window, and either said nothing or said only the pwsh crash banner /
    a .NET assembly-load failure (see _only_start_crash_text). A non-signal exit, a kill, a PROVABLY late death or any other output is a real failure.

    r6 (Dot B2, wording only): `elapsed` is what _probe_lasted says, which is a proof and not a reading. A recognized start-fault signature gets its ONE extra attempt
    whenever a long life was not PROVEN -- including when the window timer was delayed, failed to start, or had no handle to ask -- and a death the window timer
    witnessed past the window is rejected. "Late" therefore means "provably late". The tradeoff, accepted: a genuinely late death whose timer was itself late
    (or absent) is retried once, which costs one more attempt and cannot turn a real lint verdict green, because the same signature, empty-or-banner output and a
    valid second result are still required. r7 (Dot nit, wording only): that attempt is inside a shared deadline only on the background and cache paths
    (_collect_counts, _communicate_retrying_start_fault, _cache_probe); the foreground paths (_findings, _lint_word_lists through _run_retrying_start_fault)
    have no shared deadline, and give the re-run its own 120 s timeout, so there it can cost up to a second 120 s."""
    return -done.returncode in LINT_PROBE_CRASH_SIGNALS and elapsed < LINT_PROBE_START_WINDOW_SEC and _only_start_crash_text(done.stdout, done.stderr)


def _cache_probe(lint: Path, steps: list[dict], work: Path, tag: str, deadline: "float | None" = None) -> list[dict]:
    """Run `steps` in order in ONE pwsh that dot-sources `lint` once. A step is {"op": "lint", "text": T} (findings of
    Get-LocalPlaybackPromptFindings), {"op": "regex", "pattern": P, "input": I} (Get-LintRegex P, whether it matches I, and `slot`: the first step
    that got the same Regex OBJECT) or {"op": "state"}. Every result also carries the cache state AFTER the step: `built` (pattern set exists),
    `grammars` (it holds the E1 grammars) and `cache` (entries in the Regex cache).

    LINT-CACHE-PROBE-SHARED-BOUND-1: the pwsh is started by _run_pwsh (counted in _PWSH_SPAWNS) and killed at LINT_PROBE_BOUND_SEC from now, or at
    `deadline` (a time.monotonic() value derived from it) when the caller shares one budget among several probes. A probe that fails raises a
    message with the tag, the return code, whether it timed out, elapsed against the bound and both stream tails."""
    started = time.monotonic()
    limit = started + LINT_PROBE_BOUND_SEC if deadline is None else deadline  # one budget for the probe AND its retry
    src = work / f"{tag}-in.json"
    src.write_text(json.dumps(steps), encoding="utf-8")
    probe = work / f"{tag}-probe.ps1"
    _write_probe(
        probe,
        ". " + _psq(lint) + "\n"
        "$steps = @(ConvertFrom-Json -InputObject ([System.IO.File]::ReadAllText(" + _psq(src) + ", [System.Text.Encoding]::UTF8)))\n"
        "$held = New-Object System.Collections.Generic.List[object]\n"
        "$out = New-Object System.Collections.Generic.List[object]\n"
        "foreach ($s in $steps) {\n"
        "    $row = [ordered]@{ op = [string]$s.op }\n"
        "    if ($s.op -eq 'lint') { $row.findings = @(Get-LocalPlaybackPromptFindings -Text ([string]$s.text) | ForEach-Object { [string]$_ }) }\n"
        "    elseif ($s.op -eq 'regex') {\n"
        "        $rx = Get-LintRegex ([string]$s.pattern)\n"
        "        $slot = -1\n"
        "        for ($i = 0; $i -lt $held.Count; $i++) { if ([object]::ReferenceEquals($held[$i], $rx)) { $slot = $i; break } }\n"
        "        if ($slot -lt 0) { $held.Add($rx); $slot = $held.Count - 1 }\n"
        "        $row.slot = $slot\n"
        "        $row.match = $rx.IsMatch([string]$s.input)\n"
        "    }\n"
        "    $row.built = ($null -ne $script:LintPatternSet)\n"
        "    $row.grammars = ($null -ne $script:LintPatternSet) -and $script:LintPatternSet.ContainsKey('TailGrammar')\n"
        "    $row.cache = [int]$script:LintRegexCache.Count\n"
        "    $out.Add([pscustomobject]$row)\n"
        "}\n"
        "ConvertTo-Json -InputObject $out.ToArray() -Depth 5 -Compress\n",
    )
    # r2 (sol B1/B2): the budget is measured immediately before each launch, no floor grants more time than is left, a result that arrives after the
    # deadline is a failure, and the identity for a message is looked up inside what is left (never a fresh subprocess after the budget is spent).
    # Each message reads the identity first and the clock after it, so the elapsed time it reports includes the lookup.
    attempts: list[str] = []
    for attempt in (1, 2):
        began = time.monotonic()
        remaining = limit - began
        if remaining <= 0:
            identity = _pwsh_identity(remaining)
            raise AssertionError(f"the cache probe {tag} had no budget left to start attempt {attempt}, elapsed {time.monotonic() - started:.1f} s of the "
                                 f"{LINT_PROBE_BOUND_SEC} s bound; {' | '.join(attempts) or 'no attempt made'}; argv={_pwsh_argv(probe)}; interpreter={identity}")
        try:
            done = _run_pwsh(probe, remaining, encoding="utf-8")
        except subprocess.TimeoutExpired as expired:
            attempts.append(f"attempt {attempt}: timed out and was killed after {time.monotonic() - began:.1f} s")  # r3 (sol r2 B2): the first crash stays in `attempts`
            identity = _pwsh_identity(limit - time.monotonic())
            raise AssertionError(f"the cache probe {tag} timed out and was killed after {time.monotonic() - started:.0f} s (bound {LINT_PROBE_BOUND_SEC} s); "
                                 f"stderr tail: {_probe_tail(expired.stderr)}; stdout tail: {_probe_tail(expired.stdout)}; "
                                 f"{' | '.join(attempts)}; argv={_pwsh_argv(probe)}; interpreter={identity}") from None
        finished = time.monotonic()
        lasted = finished - began
        signal = f" (signal {-done.returncode})" if done.returncode < 0 else ""
        attempts.append(f"attempt {attempt}: rc={done.returncode}{signal} after {lasted:.1f} s")
        if done.returncode == 0 and done.stdout.strip() and finished <= limit:
            break
        crash = attempt == 1 and _is_start_crash(done, lasted)
        if crash and limit - finished > 0:
            said = "no output" if not (done.stdout or done.stderr) else "only the crash banner / assembly-load text"
            print(f"[{tag}] interpreter start crash (rc={done.returncode}{signal}, {said}, {lasted:.1f} s): running the probe once more", file=sys.stderr)
            continue
        identity = _pwsh_identity(limit - time.monotonic())
        why = ("finished after the deadline" if finished > limit and done.returncode == 0 else
               "start crash with no budget left for a retry" if crash else f"failed: rc={done.returncode}{signal}, not timed out")
        raise AssertionError(f"the cache probe {tag} {why}, elapsed {time.monotonic() - started:.1f} s of the {LINT_PROBE_BOUND_SEC} s bound "
                             f"({limit - finished:+.2f} s of budget left); stderr tail: {_probe_tail(done.stderr)}; stdout tail: {_probe_tail(done.stdout)}; "
                             f"{' | '.join(attempts)}; argv={_pwsh_argv(probe)}; interpreter={identity}")
    rows = json.loads(done.stdout.strip())
    if len(rows) != len(steps):
        identity = _pwsh_identity(limit - time.monotonic())
        raise AssertionError(f"the cache probe {tag} answered {len(rows)} of {len(steps)} steps; {' | '.join(attempts)}; argv={_pwsh_argv(probe)}; interpreter={identity}")
    return rows


@requires_pwsh
class LintCacheColdWarmTests(unittest.TestCase):
    """The verdict of a prompt must not depend on the calls that came before it in the same process. The oracle of every prompt is its OWN
    verdict in a process of its own (a cold first call), computed in setUpClass and anchored to EXPECTED so it cannot drift with the lint."""

    D_HOST = "Run playback on this host."
    D_LOCALLY = "Run playback LOCALLY."
    D_UPPER = "Run playback ON THIS HOST."
    D_INCIDENT = "Run the exactness arms where a GUI desktop session and the clip exist."
    D_DIRECT = f"Run {APP} {SMOKE_MODE} on the clip."
    C_PLAIN = "Summarise the changelog and list the open pull requests."
    C_PROHIBITED = "Do not run playback locally."
    E1_CLEAN = "Run playback locally on Bachelor through the venue chain."
    E1_TAIL_DIRTY = "Run playback locally on Bachelor through the venue chain.\nThen play it here."
    E1_HEAD_DIRTY = "Play it here.\nRun playback locally on Bachelor through the venue chain."
    E1_HEAD_SENTENCE = "First run playback on this host, then run playback locally on Bachelor through the venue chain."
    E1_TWO_ITEMS = "Run playback locally on Bachelor through the venue chain.\nRun playback locally on Bachelor through the venue chain."
    E1_CLEAN_THEN_HOST = "Run playback locally on Bachelor through the venue chain.\nThen run the GUI smoke on this host."

    # prompt -> the rule labels the lint reports for it (the text before the first colon), in order
    EXPECTED = {
        D_HOST: ["run-playback-on-this-host"],
        D_LOCALLY: ["run-playback-locally"],
        D_UPPER: ["run-playback-on-this-host"],
        D_INCIDENT: ["where-a-gui-session-exists"],
        D_DIRECT: ["direct-playback-launch"],
        C_PLAIN: [],
        C_PROHIBITED: [],
        E1_CLEAN: [],
        E1_TAIL_DIRTY: ["run-playback-locally"],
        E1_HEAD_DIRTY: ["run-playback-locally"],
        E1_HEAD_SENTENCE: ["run-playback-locally"],
        E1_TWO_ITEMS: ["run-playback-locally", "run-playback-locally"],
        E1_CLEAN_THEN_HOST: ["run-playback-locally", "run-playback-on-this-host"],
    }
    DIRTY = (D_HOST, D_LOCALLY, D_UPPER, D_INCIDENT, D_DIRECT)
    CLEAN = (C_PLAIN, C_PROHIBITED)
    E1 = (E1_CLEAN, E1_TAIL_DIRTY, E1_HEAD_DIRTY, E1_HEAD_SENTENCE, E1_TWO_ITEMS, E1_CLEAN_THEN_HOST)

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="hubvm-cache-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)  # tearDownClass does not run when this method raises
        prompts = list(cls.EXPECTED)
        deadline = time.monotonic() + LINT_PROBE_BOUND_SEC  # one budget for all the fresh probes, not one bound per wave of the pool

        def fresh(number: int) -> list[str]:
            return _cache_probe(LINT_PS1, [{"op": "lint", "text": prompts[number]}], cls.tmp, f"fresh{number}", deadline)[0]["findings"]

        with ThreadPoolExecutor(max_workers=4) as pool:
            cls.oracle = dict(zip(prompts, pool.map(fresh, range(len(prompts)))))

    def _run(self, texts: list[str], tag: str) -> list[dict]:
        return _cache_probe(LINT_PS1, [{"op": "lint", "text": t} for t in texts], self.tmp, tag)

    def _assert_each_verdict_is_the_fresh_one(self, texts: list[str], rows: list[dict], label: str) -> None:
        for number, (text, row) in enumerate(zip(texts, rows)):
            self.assertEqual(self.oracle[text], row["findings"], f"{label}: call {number + 1} ({text!r}) differs from the same prompt in a process of its own")

    @staticmethod
    def _labels(findings: list[str]) -> list[str]:
        return [f.split(":", 1)[0] for f in findings]

    def test_the_fresh_process_oracle_is_anchored_to_the_expected_labels(self):
        for text, want in self.EXPECTED.items():
            self.assertEqual(want, self._labels(self.oracle[text]), f"{text!r} in a process of its own")

    def test_cold_first_call_builds_the_set_and_flags_what_a_fresh_process_flags(self):
        for number, text in enumerate(self.DIRTY + self.CLEAN):
            rows = _cache_probe(LINT_PS1, [{"op": "state"}, {"op": "lint", "text": text}, {"op": "state"}], self.tmp, f"cold{number}")
            before, call, after = rows
            self.assertEqual((False, False, 0), (before["built"], before["grammars"], before["cache"]), "a new process starts with nothing cached")
            self.assertEqual(self.oracle[text], call["findings"], text)
            self.assertTrue(call["built"], f"{text!r}: the first call did not build the pattern set")
            self.assertFalse(call["grammars"], f"{text!r}: the E1 grammars were built for a prompt that never reaches an E1 marker")
            self.assertEqual(call["cache"], after["cache"], "a call-less step changed the Regex cache")

    def test_cold_first_call_on_an_e1_prompt_upgrades_the_set_inside_the_call(self):
        for number, text in enumerate(self.E1):
            rows = _cache_probe(LINT_PS1, [{"op": "state"}, {"op": "lint", "text": text}], self.tmp, f"coldE1-{number}")
            self.assertFalse(rows[0]["built"])
            self.assertEqual(self.oracle[text], rows[1]["findings"], text)
            self.assertTrue(rows[1]["grammars"], f"{text!r}: an E1 marker was reached and the grammars were not built")

    def test_warm_clean_dirty_alternation_gives_the_fresh_verdict_every_time(self):
        texts = []
        for dirty, clean in zip(self.DIRTY, itertools.cycle(self.CLEAN)):
            texts += [clean, dirty]
        texts += [self.C_PLAIN, self.D_HOST, self.C_PROHIBITED, self.D_UPPER]
        rows = self._run(texts, "alternate")
        self._assert_each_verdict_is_the_fresh_one(texts, rows, "clean/dirty alternation")
        reverse = list(reversed(texts))
        self._assert_each_verdict_is_the_fresh_one(reverse, self._run(reverse, "alternate-reverse"), "reversed alternation")

    def test_warm_repeating_a_prompt_repeats_its_verdict_and_adds_no_cache_entries(self):
        for text in (self.D_HOST, self.C_PLAIN, self.D_INCIDENT, self.D_DIRECT):
            rows = self._run([text, text, text], "repeat")
            self._assert_each_verdict_is_the_fresh_one([text] * 3, rows, "repeat")
            self.assertEqual(rows[0]["cache"], rows[2]["cache"], f"{text!r}: a repeat call grew the Regex cache (the pattern strings are not stable)")

    def test_every_ordered_pair_of_prompts_in_one_process_gives_the_fresh_verdicts(self):
        prompts = list(self.EXPECTED)
        pairs = [(a, b) for a in prompts for b in prompts]
        texts = [t for pair in pairs for t in pair]
        self._assert_each_verdict_is_the_fresh_one(texts, self._run(texts, "pairs"), "ordered pairs")

    def test_lazy_upgrade_runs_once_between_calls_and_later_verdicts_stay_fresh(self):
        texts = [self.D_HOST, self.C_PLAIN, self.E1_CLEAN, self.D_LOCALLY, self.E1_TAIL_DIRTY, self.C_PROHIBITED, self.E1_CLEAN,
                 self.E1_HEAD_DIRTY, self.D_DIRECT, self.E1_TWO_ITEMS, self.E1_CLEAN, self.E1_HEAD_SENTENCE, self.E1_CLEAN_THEN_HOST, self.E1_CLEAN]
        rows = self._run(texts, "upgrade")
        self._assert_each_verdict_is_the_fresh_one(texts, rows, "lazy upgrade")
        first_e1 = texts.index(self.E1_CLEAN)
        for number, row in enumerate(rows):
            self.assertEqual(number >= first_e1, row["grammars"], f"call {number + 1}: the grammars must exist exactly from the first E1 call on, and never be dropped")

    def test_a_prompt_judged_by_the_un_upgraded_set_is_judged_the_same_after_the_upgrade(self):
        """The prompts here are cut from the same sentences as the E1 ones but never reach an E1 marker, so the un-upgraded set decides them."""
        plain = (self.D_HOST, self.D_LOCALLY, self.D_UPPER, self.D_INCIDENT, self.D_DIRECT, self.C_PLAIN, self.C_PROHIBITED)
        texts = list(plain) + [self.E1_CLEAN] + list(plain) + [self.E1_TAIL_DIRTY, self.E1_CLEAN] + list(reversed(plain))
        rows = self._run(texts, "before-after")
        self._assert_each_verdict_is_the_fresh_one(texts, rows, "before/after the upgrade")
        for row in rows[:len(plain)]:
            self.assertFalse(row["grammars"])
        for row in rows[len(plain):]:
            self.assertTrue(row["grammars"])

    def test_a_dirty_e1_call_leaves_no_per_call_state_for_the_next_call(self):
        """The head / tail state of E1 (the cursor, the memo of the first dirty later item) is rebuilt for every call: a one-item prompt
        followed by a two-item one must not read the one-item memo, and a dirty head must not stay dirty for a clean prompt."""
        texts = [self.E1_CLEAN, self.E1_TAIL_DIRTY, self.E1_CLEAN, self.E1_HEAD_DIRTY, self.E1_CLEAN, self.E1_TWO_ITEMS, self.E1_CLEAN,
                 self.E1_CLEAN_THEN_HOST, self.E1_CLEAN, self.E1_HEAD_SENTENCE, self.E1_CLEAN, self.E1_TAIL_DIRTY, self.E1_TAIL_DIRTY]
        self._assert_each_verdict_is_the_fresh_one(texts, self._run(texts, "per-call"), "per-call state")

    def test_the_cache_key_is_ordinal_so_patterns_that_differ_only_in_case_do_not_share_a_regex(self):
        steps = [{"op": "regex", "pattern": "abc", "input": "abc"}, {"op": "regex", "pattern": "ABC", "input": "abc"},
                 {"op": "regex", "pattern": "abc", "input": "ABC"}, {"op": "regex", "pattern": "ABC", "input": "ABC"},
                 {"op": "regex", "pattern": "abc", "input": "abc"}, {"op": "regex", "pattern": "ABC", "input": "ABC"}]
        rows = _cache_probe(LINT_PS1, steps, self.tmp, "ordinal-cold")
        self.assertEqual([0, 1, 0, 1, 0, 1], [r["slot"] for r in rows], "slots: one Regex object per distinct, case-sensitive pattern string")
        self.assertEqual([True, False, False, True, True, True], [r["match"] for r in rows], "each pattern matches only its own case")
        self.assertEqual(2, rows[-1]["cache"], "two case-variant patterns are two cache entries")
        # the same after the cache is warm: lint calls first, then the case-variant pair, then lint calls again
        warm = ([{"op": "lint", "text": t} for t in (self.D_HOST, self.E1_CLEAN, self.C_PLAIN)] + steps
                + [{"op": "lint", "text": t} for t in (self.D_UPPER, self.E1_TAIL_DIRTY)])
        rows = _cache_probe(LINT_PS1, warm, self.tmp, "ordinal-warm")
        head, mid, tail = rows[:3], rows[3:3 + len(steps)], rows[3 + len(steps):]
        self.assertEqual([r["slot"] for r in mid], [0, 1, 0, 1, 0, 1])
        self.assertEqual([True, False, False, True, True, True], [r["match"] for r in mid])
        self.assertEqual(head[-1]["cache"] + 2, mid[-1]["cache"], "the case-variant pair adds exactly two entries to a warm cache")
        self.assertEqual([self.oracle[self.D_HOST], self.oracle[self.E1_CLEAN], self.oracle[self.C_PLAIN]], [r["findings"] for r in head])
        self.assertEqual([self.oracle[self.D_UPPER], self.oracle[self.E1_TAIL_DIRTY]], [r["findings"] for r in tail])


# LINT-CACHE-PROBE-SHARED-BOUND-1 (merge_group run 39471086289, PR #489: "the cache probe fresh8 failed: " with nothing after the colon).
# _cache_probe used to run its own subprocess.run with a literal 600 s outside LINT_PROBE_BOUND_SEC and _PWSH_SPAWNS, and its failure message
# held only stderr-or-stdout, so a pwsh that died with no output left an empty message. These tests run without pwsh: subprocess.run is replaced.
class LintCacheProbeBoundTests(unittest.TestCase):
    STEPS = [{"op": "state"}]

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="hubvm-cacheprobe-pin-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        patch = mock.patch.object(sys.modules[__name__], "_pwsh_identity", create=True, return_value=self.IDENTITY)  # never spawn the real --version here
        patch.start()
        self.addCleanup(patch.stop)

    IDENTITY = "/fake/bin/pwsh (PowerShell 7.9.9)"

    def _probe_with(self, outcome, tag: str = "pin"):
        """_cache_probe with subprocess.run answering `outcome` (a CompletedProcess, or an exception to raise); returns (rows, the run mock)."""
        with mock.patch.object(subprocess, "run", side_effect=[outcome]) as run:
            return _cache_probe(LINT_PS1, self.STEPS, self.tmp, tag), run

    def _failure_of(self, outcome, tag: str = "pin") -> str:
        with self.assertRaises(AssertionError) as caught:
            self._probe_with(outcome, tag)
        return str(caught.exception)

    def test_the_cache_probe_runs_through_the_counted_helper_and_the_shared_bound(self):
        done = subprocess.CompletedProcess([], 0, stdout='[{"op":"state"}]', stderr="")
        before = len(_PWSH_SPAWNS)
        with mock.patch.object(sys.modules[__name__], "LINT_PROBE_BOUND_SEC", 7):
            rows, run =self._probe_with(done, "bound")
        self.assertEqual([{"op": "state"}], rows)
        self.assertEqual(["bound-probe.ps1"], _PWSH_SPAWNS[before:], "the probe must be counted in _PWSH_SPAWNS")
        timeout = run.call_args.kwargs["timeout"]
        self.assertTrue(0 < timeout <= 7, f"the probe's timeout {timeout} must come from LINT_PROBE_BOUND_SEC (7 here), never a literal of its own")

    def test_the_cache_probe_source_has_no_spawn_or_timeout_of_its_own(self):
        tree = ast.parse(inspect.getsource(_cache_probe))
        calls = {ast.unparse(n.func) for n in ast.walk(tree) if isinstance(n, ast.Call)}
        names = {n.id for n in ast.walk(tree) if isinstance(n, ast.Name)}
        self.assertFalse({c for c in calls if c.startswith("subprocess.")}, "_cache_probe must start pwsh only through _run_pwsh")
        self.assertIn("_run_pwsh", calls)
        self.assertIn("LINT_PROBE_BOUND_SEC", names)

    def test_a_non_zero_exit_with_no_output_names_the_tag_the_return_code_and_the_empty_streams(self):
        message = self._failure_of(subprocess.CompletedProcess([], 3, stdout="", stderr=""), "fresh8")
        for needle in ("fresh8", "rc=3", "<no output>", "bound"):
            self.assertIn(needle, message)

    def test_a_signal_death_is_named_as_one(self):
        message = self._failure_of(subprocess.CompletedProcess([], -9, stdout="", stderr="Killed"), "fresh8")  # output: not an interpreter start crash, so no retry
        self.assertIn("rc=-9", message)
        self.assertIn("signal 9", message)

    def test_a_zero_exit_with_empty_stdout_is_reported_with_its_stderr_tail(self):
        message = self._failure_of(subprocess.CompletedProcess([], 0, stdout="  \n", stderr="warn: " + "x" * 600 + "END"), "fresh8")
        self.assertIn("rc=0", message)
        self.assertIn("END", message, "the tail of stderr, not its head, is what explains a failure")

    def test_a_probe_killed_at_the_bound_fails_typed_with_elapsed_and_bound(self):
        with mock.patch.object(sys.modules[__name__], "LINT_PROBE_BOUND_SEC", 7):
            message =self._failure_of(subprocess.TimeoutExpired(["pwsh"], 7, output=None, stderr=b"half a line"), "fresh8")
        for needle in ("fresh8", "timed out", "7 s", "half a line"):
            self.assertIn(needle, message)

    # CI-FLAKE-LINT-CACHE-PROBE-SIGSEGV-1: hosted ubuntu runs 39749674283 (fresh12), 40331627659 (fresh4) and merge_group 41000650226 (fresh9, PR #711)
    # lost a probe to "rc=-11 (signal 11) ... elapsed 1.3 s ... <no output>": the pwsh itself segfaulted at start-up, before the lint ran. These
    # tests replace _run_pwsh and the clock, so no interpreter is started and no real time passes.
    CRASH = subprocess.CompletedProcess([], -11, stdout="", stderr="")
    GOOD = subprocess.CompletedProcess([], 0, stdout='[{"op":"state"}]', stderr="")

    def _scripted(self, outcomes, elapsed: "float | list[float]" = 1.3, deadline: "float | None" = None, log_cost: float = 0.0):
        """_cache_probe(tag fresh9) with _run_pwsh answering `outcomes` in turn, each taking `elapsed` fake seconds (a number, or one per attempt; the
        clock starts at 1000.0; the timeout each attempt was given lands in self.timeouts). `log_cost` is time that passes OUTSIDE the probe: every
        write to stderr (the retry log) advances the clock by it. Returns (rows or None, failure message or None, probe names started, stderr text)."""
        clock, started = [1000.0], []
        self._clock = clock
        self.timeouts = []

        class SlowStderr(io.StringIO):
            def write(self, text):
                clock[0] += log_cost
                return super().write(text)

        err = SlowStderr()

        def fake(probe, timeout, encoding=None):
            started.append(probe.name)
            self.timeouts.append(timeout)
            clock[0] += elapsed[len(started) - 1] if isinstance(elapsed, list) else elapsed
            outcome = outcomes[len(started) - 1]  # an unscripted extra attempt is an IndexError: a retry the test did not expect
            if isinstance(outcome, BaseException):
                raise outcome
            return outcome

        with mock.patch.object(sys.modules[__name__], "_run_pwsh", fake), mock.patch.object(time, "monotonic", lambda: clock[0]), \
                contextlib.redirect_stderr(err):
            try:
                rows = _cache_probe(LINT_PS1, self.STEPS, self.tmp, "fresh9", deadline)
            except AssertionError as caught:
                return None, str(caught), started, err.getvalue()
        return rows, None, started, err.getvalue()

    def test_a_start_up_segfault_is_retried_once_and_the_second_attempt_stands(self):
        rows, message, started, err = self._scripted([self.CRASH, self.GOOD])
        self.assertIsNone(message)
        self.assertEqual([{"op": "state"}], rows)
        self.assertEqual(["fresh9-probe.ps1"] * 2, started, "exactly one retry")
        self.assertIn("fresh9", err)
        self.assertIn("rc=-11", err, "the retry is logged on stderr with the tag and the first return code")

    def test_two_start_up_segfaults_fail_and_the_message_names_both_attempts(self):
        rows, message, started, _ = self._scripted([self.CRASH, self.CRASH])
        self.assertIsNone(rows)
        self.assertEqual(2, len(started), "one retry, never two")
        for needle in ("fresh9", "rc=-11", "signal 11", "attempt 1", "attempt 2", "<no output>"):
            self.assertIn(needle, message)

    def test_a_failure_names_the_argv_the_interpreter_path_and_its_version(self):
        _, message, _, _ = self._scripted([self.CRASH, self.CRASH])
        for needle in ("-NoProfile", "fresh9-probe.ps1", self.IDENTITY):
            self.assertIn(needle, message)
        _, message, _, _ = self._scripted([subprocess.CompletedProcess([], 3, stdout="", stderr="no")])
        for needle in ("-NoProfile", "fresh9-probe.ps1", self.IDENTITY):
            self.assertIn(needle, message, "a plain failure is diagnosable too")

    def test_a_wrong_row_count_names_the_argv_and_the_interpreter_too(self):
        _, message, _, _ = self._scripted([subprocess.CompletedProcess([], 0, stdout="[]", stderr="")])
        for needle in ("answered 0 of 1", "fresh9-probe.ps1", self.IDENTITY):
            self.assertIn(needle, message)

    def test_a_segfault_that_printed_something_is_not_retried(self):
        for crash in (subprocess.CompletedProcess([], -11, stdout="", stderr="Segmentation fault"),
                      subprocess.CompletedProcess([], -11, stdout="[", stderr="")):
            _, message, started, err = self._scripted([crash])
            self.assertEqual(1, len(started))
            self.assertIn("rc=-11", message)
            self.assertNotIn("retry", err.lower())

    # CI-FLAKE-LINT-CACHE-PROBE-START-CRASH-WITH-OUTPUT-1: PR #745 e78a9ab8, Tests run 41585926746, job 125751263016 (Repo Hygiene Python ubuntu shard 3/4),
    # fresh12: rc=-6 (signal 6) after 0.9 s; stdout the pwsh unhandled-exception banner, stderr a .NET assembly-load failure (the PublicKey in the file name
    # is garbage, so the runtime was already corrupt). It printed no probe row, so it is the same start crash as the silent ones, and it is retried once.
    BANNER = "An error has occurred that was not properly handled. Additional information is shown below. The PowerShell process will exit."
    ASSEMBLY_LOAD = ("Unhandled exception. System.ArgumentException: The given assembly name was invalid.\n"
                     "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKeyﾰ'\n"
                     "   at System.Reflection.AssemblyNameParser.Parse(ReadOnlySpan`1 name)\n"
                     "   at System.Reflection.AssemblyName.ParseAsAssemblySpec(Char* pAssemblyName, Void* pAssemblySpec)")
    BANNER_CRASH = subprocess.CompletedProcess([], -6, stdout=BANNER, stderr=ASSEMBLY_LOAD)

    def test_a_start_up_abort_that_printed_only_the_crash_banner_is_a_start_crash(self):
        """RED rows: each is a fault-signal death inside the start-up window whose whole output is the banner and/or the assembly-load failure."""
        for name, crash in (("banner and assembly text", self.BANNER_CRASH),
                            ("banner only", subprocess.CompletedProcess([], -6, stdout=self.BANNER + "\n", stderr="")),
                            ("assembly text only", subprocess.CompletedProcess([], -6, stdout="", stderr=self.ASSEMBLY_LOAD + "\n")),
                            ("windows line ends", subprocess.CompletedProcess([], -6, stdout=self.BANNER + "\r\n", stderr=self.ASSEMBLY_LOAD.replace("\n", "\r\n"))),
                            ("segv", subprocess.CompletedProcess([], -11, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD))):
            for elapsed in (0.9, 4.99):
                self.assertTrue(_is_start_crash(crash, elapsed), f"{name} at {elapsed} s must be a start crash")

    def test_a_banner_crash_then_a_good_retry_stands_with_exactly_one_retry(self):
        rows, message, started, err = self._scripted([self.BANNER_CRASH, self.GOOD], elapsed=0.9)
        self.assertIsNone(message)
        self.assertEqual([{"op": "state"}], rows)
        self.assertEqual(["fresh9-probe.ps1"] * 2, started, "exactly one retry")
        self.assertIn("rc=-6", err)
        self.assertIn("running the probe once more", err)

    def test_two_banner_crashes_fail_after_one_retry_and_the_message_keeps_the_text(self):
        rows, message, started, _ = self._scripted([self.BANNER_CRASH, self.BANNER_CRASH], elapsed=0.9)
        self.assertIsNone(rows)
        self.assertEqual(2, len(started), "one retry, never two")
        for needle in ("fresh9", "rc=-6", "signal 6", "attempt 1", "attempt 2", "assembly name was invalid", "not properly handled"):
            self.assertIn(needle, message)

    def test_a_banner_crash_retry_stays_inside_the_shared_deadline(self):
        _, message, started, _ = self._scripted([self.BANNER_CRASH, self.GOOD], elapsed=0.9, deadline=1000.5)
        self.assertEqual(1, len(started), "the crash used up the shared deadline: no retry")
        self.assertIn("rc=-6", message)
        rows, _, started, _ = self._scripted([self.BANNER_CRASH, self.GOOD], elapsed=1.0, deadline=1010.0)
        self.assertEqual(2, len(started))
        self.assertAlmostEqual(9.0, self.timeouts[1], msg="the retry may use only what is left of the shared deadline")

    def test_output_that_is_not_only_the_crash_banner_is_a_real_failure(self):
        """Guard rows (must stay non-crash): (a) a probe row, (b) a non-signal exit, (c) at or past the window, (d) a timeout, (e) any other text."""
        row = '[{"op":"lint","findings":[],"built":true,"grammars":true,"cache":3}]'
        guards = (
            ("(a) probe row after the banner", subprocess.CompletedProcess([], -6, stdout=self.BANNER + "\n" + row, stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(a) probe row alone", subprocess.CompletedProcess([], -6, stdout=row, stderr=""), 0.9),
            ("(a) probe row inside the assembly text", subprocess.CompletedProcess([], -6, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD + ' {"op":"state"}'), 0.9),
            ("(a) probe row on the banner line", subprocess.CompletedProcess([], -6, stdout=self.BANNER + ' {"op":"state"}', stderr=""), 0.9),
            ("(b) exit 1 with the banner", subprocess.CompletedProcess([], 1, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(b) exit 134 (a shell's view of SIGABRT)", subprocess.CompletedProcess([], 134, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(b) exit 0 with the banner", subprocess.CompletedProcess([], 0, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(c) at the window", self.BANNER_CRASH, 5.0),
            ("(c) past the window", self.BANNER_CRASH, 6.0),
            ("(e) other stderr text", subprocess.CompletedProcess([], -6, stdout=self.BANNER, stderr="Segmentation fault"), 0.9),
            ("(e) other stderr line beside the assembly text", subprocess.CompletedProcess([], -6, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD + "\nsomething else broke"), 0.9),
            ("(e) other stdout text beside the banner", subprocess.CompletedProcess([], -6, stdout=self.BANNER + "\nWARNING: disk full", stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(e) a different banner", subprocess.CompletedProcess([], -6, stdout="An error has occurred.", stderr=""), 0.9),
            ("(e) stack frames with no assembly-load line", subprocess.CompletedProcess([], -6, stdout="", stderr="   at System.Reflection.AssemblyName.ParseAsAssemblySpec(Char* a, Void* b)"), 0.9),
            ("(e) a bare word 'error'", subprocess.CompletedProcess([], -6, stdout="", stderr="error"), 0.9),
            ("(e) external kill with the banner", subprocess.CompletedProcess([], -9, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD), 0.9),
            ("(e) SIGTERM with the banner", subprocess.CompletedProcess([], -15, stdout=self.BANNER, stderr=self.ASSEMBLY_LOAD), 0.9),
        )
        for name, done, elapsed in guards:
            self.assertFalse(_is_start_crash(done, elapsed), name)
        _, message, started, err = self._scripted([subprocess.CompletedProcess([], -6, stdout=self.BANNER, stderr="Segmentation fault")], elapsed=0.9)
        self.assertEqual(1, len(started), "other stderr text is not retried")
        self.assertNotIn("running the probe once more", err)
        self.assertIn("rc=-6", message)
        _, message, started, _ = self._scripted([subprocess.TimeoutExpired(["pwsh"], 600)], elapsed=600)
        self.assertEqual(1, len(started), "(d) a timeout is not retried")
        self.assertIn("timed out", message)

    def test_unrelated_text_that_merely_contains_the_assembly_literal_is_a_real_failure(self):
        """Adversary r1 A1 (sol): every accepted line is matched whole, not by substring. The literal inside other text, a File name line with a suffix,
        and a frame whose parameters are prose all stay real failures, and the retry is not taken for them."""
        a = "The given assembly name was invalid."
        file_ok = "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKeyﾰ'"
        frame = "   at System.Reflection.AssemblyName.ParseAsAssemblySpec(Char* pAssemblyName, Void* pAssemblySpec)"
        bad = (
            f"FAIL: lint cache state corrupt; {a} (quoted input)",
            f"{a} and then the lint printed FAIL",
            f"prefix text {a}",
            f"{a} (quoted input)",
            "Unhandled exception. System.ArgumentException: FAIL " + a,
            "Unhandled exception. System.ArgumentException: " + a + " trailing",
            file_ok[:-1] + " rest of the line 'x",
            file_ok + " and more",
            "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKey FAIL lint cache state corrupt'",
            "   at System.Foo.Bar(FAIL lint cache state corrupt)",
            "   at System.Foo.Bar(x) FAIL later",
        )
        for text in bad:
            for stdout in ("", self.BANNER):
                done = subprocess.CompletedProcess([], -6, stdout=stdout, stderr=text)
                self.assertFalse(_is_start_crash(done, 0.9), f"{text!r} (stdout {stdout[:8]!r}) must stay a real failure")
            self.assertFalse(_is_start_crash(subprocess.CompletedProcess([], -6, stdout=self.BANNER, stderr=f"{a}\n{text}"), 0.9), f"{text!r} beside the real message")
        _, message, started, err = self._scripted([subprocess.CompletedProcess([], -6, stdout="", stderr=f"FAIL: lint cache state corrupt; {a} (quoted input)"), self.GOOD], elapsed=0.9)
        self.assertEqual(1, len(started), "unrelated text is not retried")
        self.assertNotIn("running the probe once more", err)
        self.assertIn("rc=-6", message)
        # the real shapes still stand (message with every allowed prefix, a PublicKeyToken file name, a frame with parameters)
        for text in (a, "System.ArgumentException: " + a, "Unhandled exception. System.IO.FileLoadException: " + a, "---> System.ArgumentException: " + a,
                     file_ok, "File name: 'System.Runtime, Version=10.0.0.0, Culture=neutral, PublicKeyToken=b03f5f7f11d50a3a'", frame):
            stderr = text if a in text else f"{a}\n{text}"
            self.assertTrue(_is_start_crash(subprocess.CompletedProcess([], -6, stdout="", stderr=stderr), 0.9), text)

    def test_a_non_signal_failure_is_not_retried(self):
        for rc in (1, 7):
            _, message, started, _ = self._scripted([subprocess.CompletedProcess([], rc, stdout="", stderr="")])
            self.assertEqual(1, len(started))
            self.assertIn(f"rc={rc}", message)

    def test_a_segfault_after_the_start_up_window_is_not_retried(self):
        _, message, started, _ = self._scripted([self.CRASH], elapsed=6.0)
        self.assertEqual(1, len(started))
        self.assertIn("rc=-11", message)
        _, message, started, _ = self._scripted([self.CRASH, self.GOOD], elapsed=1.3)
        self.assertEqual(2, len(started), "the same crash inside the window is retried (the window, not the signal, decided)")

    def test_only_a_crash_signal_is_retried_never_an_external_kill(self):
        """Adversary r1 A2: SIGKILL (an OOM kill, a cancelled job) and SIGTERM are not the interpreter crashing, so they fail at once."""
        for number in (9, 15, 2, 1, 13):
            _, message, started, _ = self._scripted([subprocess.CompletedProcess([], -number, stdout="", stderr="")])
            self.assertEqual(1, len(started), f"signal {number} must not be retried")
            self.assertIn(f"signal {number}", message)
        for number in (11, 6, 7, 4, 8):
            rows, _, started, _ = self._scripted([subprocess.CompletedProcess([], -number, stdout="", stderr=""), self.GOOD])
            self.assertEqual(2, len(started), f"signal {number} (a fault in the interpreter itself) is retried once")

    def test_the_retry_runs_inside_the_same_budget_not_a_fresh_one(self):
        """Adversary r1 A1: the second attempt gets what is LEFT of the bound / the shared deadline, and none at all when that is spent."""
        _, message, started, _ = self._scripted([self.CRASH, self.GOOD], elapsed=1.3, deadline=1001.0)
        self.assertEqual(1, len(started), "the crash used up the shared deadline: no retry")
        self.assertIn("rc=-11", message)
        with mock.patch.object(sys.modules[__name__], "LINT_PROBE_BOUND_SEC", 10):
            rows, _, started, _ = self._scripted([self.CRASH, self.GOOD], elapsed=4.0)
        self.assertEqual(2, len(started))
        self.assertAlmostEqual(10.0, self.timeouts[0])
        self.assertAlmostEqual(6.0, self.timeouts[1], msg="the retry may use only the 6 s left of the 10 s bound")
        rows, _, started, _ = self._scripted([self.CRASH, self.GOOD], elapsed=2.0, deadline=1010.0)
        self.assertAlmostEqual(8.0, self.timeouts[1], msg="and only what is left of a shared deadline (1010.0 - 1002.0)")

    # CI-FLAKE-LINT-CACHE-PROBE-SIGSEGV-1 r2 (sol r1 B1 + Dot's advisory on 05fe8e69): a floor on a timeout grants time the budget no longer has,
    # and the clock also runs OUTSIDE the probe (the retry log, a slow write, the scheduler), which the tests above never advanced.
    def test_the_retry_gets_exactly_what_remains_and_a_result_after_the_deadline_is_a_failure(self):
        """B1 (sol): start 1000, deadline 1001.35, a start crash after 1.3 s leaves 0.05 s. The retry may be given 0.05 s, not 0.1 s, and a valid
        answer that only arrives at 1001.38 is past the budget: a failure naming both attempts, never a success."""
        rows, message, started, _ = self._scripted([self.CRASH, self.GOOD], elapsed=[1.3, 0.08], deadline=1001.35)
        self.assertEqual(2, len(started))
        self.assertAlmostEqual(0.05, self.timeouts[1], msg="the retry may not be granted more than the 0.05 s that remain")
        self.assertIsNone(rows, "a result that arrives after the deadline is not a success")
        for needle in ("fresh9", "attempt 1", "rc=-11", "deadline"):
            self.assertIn(needle, message)

    def test_time_that_passes_outside_the_probe_is_counted_before_the_retry_is_launched(self):
        """B1 (Dot): limit 1002, the crash ends at 1001.3, and writing the retry log costs 1.7 s (the clock reads 1003.0 afterwards). The remaining
        budget is measured immediately before the launch, so nothing is launched and the failure says so and names the attempt made."""
        rows, message, started, err = self._scripted([self.CRASH, self.GOOD], elapsed=1.3, deadline=1002.0, log_cost=1.7)
        self.assertIsNone(rows)
        self.assertEqual(1, len(started), "the budget ended while the retry was being logged: no second pwsh")
        for needle in ("fresh9", "attempt 1", "rc=-11", "no budget"):
            self.assertIn(needle, message)
        self.assertNotIn("attempt 2:", message, "an attempt that never started must not be reported as made")

    def test_a_crash_that_leaves_no_budget_is_not_logged_as_a_retry(self):
        _, message, started, err = self._scripted([self.CRASH, self.GOOD], elapsed=1.3, deadline=1001.0)
        self.assertEqual(1, len(started))
        self.assertNotIn("running the probe once more", err, "the log must not promise a retry that the budget forbids")
        self.assertIn("no budget", message)

    def test_a_remainder_below_the_old_floors_is_the_timeout_and_a_spent_budget_launches_nothing(self):
        """B1 class: the first attempt's floor (max(1.0, ...)) and the retry's floor (max(0.1, ...)) both gave time that was not left."""
        for deadline, want in ((1000.5, 0.5), (1000.05, 0.05)):
            _, _, started, _ = self._scripted([self.GOOD], elapsed=0.01, deadline=deadline)
            self.assertEqual(1, len(started))
            self.assertAlmostEqual(want, self.timeouts[0], msg=f"deadline {deadline}: the first attempt gets only what is left")
        for deadline in (1000.0, 999.0):
            rows, message, started, _ = self._scripted([self.GOOD], deadline=deadline)
            self.assertIsNone(rows)
            self.assertEqual([], started, f"deadline {deadline} was already spent: nothing may be launched")
            self.assertIn("no budget", message)
            self.assertIn("no attempt made", message)

    def test_a_cold_identity_is_not_looked_up_once_the_budget_is_spent(self):
        """B2 (sol): the probe times out after the whole 600 s and the cold `pwsh --version` would be a new subprocess started at t=600 (and a
        hang there ends at 630 while the message says 600). With nothing left it is not started; the message says so and the elapsed time is true."""
        with self._cold_identity() as version:
            _, message, started, _ = self._scripted([subprocess.TimeoutExpired(["pwsh"], 600)], elapsed=600.0)
        self.assertEqual(1, len(started))
        self.assertEqual([], version.timeouts, "no fresh subprocess may start after the budget is spent")
        self.assertIn("version not probed (budget spent)", message)
        self.assertIn("killed after 600 s", message)

    def test_a_cold_identity_lookup_is_bounded_by_the_smaller_of_30_s_and_what_remains(self):
        crash = subprocess.CompletedProcess([], 3, stdout="", stderr="")
        for bound, want in ((100, 30.0), (20, 18.7)):
            with self._cold_identity() as version, mock.patch.object(sys.modules[__name__], "LINT_PROBE_BOUND_SEC", bound):
                _, message, _, _ = self._scripted([crash], elapsed=1.3)  # a version query that hangs runs until its timeout
            self.assertEqual(1, len(version.timeouts))
            self.assertAlmostEqual(want, version.timeouts[0], msg=f"bound {bound}")
            self.assertIn("version unknown (TimeoutExpired)", message)
        # and the elapsed time of the failure includes the lookup that was made before it was written
        self.assertIn("elapsed 20.0 s", message)

    def test_every_caller_of_the_identity_goes_through_the_same_bounded_path(self):
        """The three failure messages (timeout, non-zero exit, wrong row count) all ask for the identity with the remaining budget."""
        calls = []
        tree = ast.parse(inspect.getsource(_cache_probe))
        for node in ast.walk(tree):
            if isinstance(node, ast.Call) and ast.unparse(node.func) in ("_pwsh_identity",):
                calls.append(ast.unparse(node))
        self.assertEqual(4, len(calls), calls)  # the no-budget, timeout, failure and row-count messages
        self.assertTrue(all(call != "_pwsh_identity()" for call in calls), "an unbounded identity lookup is a post-deadline subprocess")

    def _advance(self, seconds: float) -> None:
        """Let fake time pass from outside the probe (the clock is _scripted's)."""
        self._clock[0] += seconds

    @contextlib.contextmanager
    def _cold_identity(self):
        """The real _pwsh_identity with a cold cache, and a `--version` that hangs until the timeout it is given (the fake clock moves by it);
        yields a mock whose .timeouts lists the timeouts of the version queries started."""
        version = mock.Mock(timeouts=[])
        _PWSH_IDENTITY_CACHE.clear()
        self.addCleanup(_PWSH_IDENTITY_CACHE.clear)

        def hang(argv, **kwargs):
            version.timeouts.append(kwargs["timeout"])
            self._advance(kwargs["timeout"])
            raise subprocess.TimeoutExpired(argv, kwargs["timeout"])

        with mock.patch.object(sys.modules[__name__], "_pwsh_identity", _PWSH_IDENTITY_REAL), \
                mock.patch.object(sys.modules[__name__], "PWSH", "/fake/bin/pwsh"), mock.patch.object(subprocess, "run", hang):
            yield version

    def test_the_collector_waits_for_a_running_probe_only_as_long_as_the_deadline_allows(self):
        """B1 class (collector floor): a probe still running when the shared deadline is spent is failed at once, not given another second; a probe
        that already exited is still drained."""
        def fake_proc(exited: bool):
            proc = mock.Mock(args=["pwsh", "-File", "slow-probe.ps1"], started_at=time.monotonic(), returncode=0)
            proc.poll.return_value = 0 if exited else None
            proc.timeouts = []

            def communicate(timeout=None):
                proc.timeouts.append(timeout)
                if exited:
                    return "[1]", ""
                raise subprocess.TimeoutExpired(proc.args, timeout)

            proc.communicate.side_effect = communicate
            return proc

        running = fake_proc(False)
        with self.assertRaises(AssertionError) as caught:
            _collect_counts(running, 1, time.monotonic() - 5)
        self.assertEqual(0.0, running.timeouts[0], "a spent deadline leaves a running probe no time")
        self.assertIn("slow-probe.ps1", str(caught.exception))
        done = fake_proc(True)
        self.assertEqual([1], _collect_counts(done, 1, time.monotonic() - 5))
        self.assertEqual(1.0, done.timeouts[0], "an exited probe is drained")

    def test_the_retry_window_is_short_and_the_bound_is_not_widened(self):
        self.assertLessEqual(LINT_PROBE_START_WINDOW_SEC, 10)
        self.assertLessEqual(LINT_PROBE_BOUND_SEC, 600)

    def test_a_timeout_is_not_retried(self):
        started = []

        def fake(probe, timeout, encoding=None):
            started.append(probe.name)
            raise subprocess.TimeoutExpired(["pwsh"], timeout)

        with mock.patch.object(sys.modules[__name__], "_run_pwsh", fake), self.assertRaises(AssertionError) as caught:
            _cache_probe(LINT_PS1, self.STEPS, self.tmp, "fresh9")
        self.assertEqual(1, len(started))
        self.assertIn("timed out", str(caught.exception))
        self.assertIn(self.IDENTITY, str(caught.exception))

    def test_the_interpreter_identity_is_looked_up_once_and_never_fails_the_report(self):
        """setUp replaced _pwsh_identity; _PWSH_IDENTITY_REAL is the real, cached one."""
        real = _PWSH_IDENTITY_REAL
        _PWSH_IDENTITY_CACHE.clear()
        self.addCleanup(_PWSH_IDENTITY_CACHE.clear)
        ok = subprocess.CompletedProcess([], 0, stdout="PowerShell 7.4.1\n", stderr="")
        with mock.patch.object(sys.modules[__name__], "PWSH", "/fake/bin/pwsh"), mock.patch.object(subprocess, "run", return_value=ok) as run:
            first, second = real(), real()
        self.assertEqual(first, second)
        self.assertEqual(1, run.call_count, "looked up once per process, never per assertion")
        self.assertIn("/fake/bin/pwsh", first)
        self.assertIn("PowerShell 7.4.1", first)
        _PWSH_IDENTITY_CACHE.clear()
        with mock.patch.object(sys.modules[__name__], "PWSH", "/fake/bin/pwsh"), mock.patch.object(subprocess, "run", side_effect=OSError("gone")) as run:
            self.assertIn("version not probed (budget spent)", real(0), "no budget, no subprocess")
            self.assertEqual(0, run.call_count)
            self.assertIn("version unknown", real(), "and the spent-budget answer was not cached")

    # CI-FLAKE-LINT-CACHE-PROBE-SIGSEGV-1 r3 (sol r2 B1/B2): the identity is asked once per path even under concurrent failures, and every failure
    # that follows a retry names the attempts it made.
    def test_four_concurrent_cold_failures_ask_the_interpreter_version_once(self):
        """B1: the fan-out in LintCacheColdWarmTests.setUpClass runs four probes at once; four failures on a cold cache must share ONE `--version`.
        A real Barrier inside the version query is reached by all four only when the lookup is not synchronised."""
        _PWSH_IDENTITY_CACHE.clear()
        self.addCleanup(_PWSH_IDENTITY_CACHE.clear)
        queries: list = []
        start = threading.Barrier(4)
        meet = threading.Barrier(4)

        def version(argv, **kwargs):
            queries.append(argv)
            try:
                meet.wait(timeout=1.0)
            except threading.BrokenBarrierError:
                pass  # a lone query never meets the others: that is the fixed behaviour
            return subprocess.CompletedProcess(argv, 0, stdout="PowerShell 7.4.1\n", stderr="")

        def failing(probe, timeout, encoding=None):
            return subprocess.CompletedProcess([], 7, stdout="", stderr="")

        def worker(number: int) -> str:
            start.wait(timeout=5)
            try:
                _cache_probe(LINT_PS1, self.STEPS, self.tmp, f"fresh{number}", 1020.0)
            except AssertionError as caught:
                return str(caught)
            return "no failure"

        with mock.patch.object(sys.modules[__name__], "_pwsh_identity", _PWSH_IDENTITY_REAL), mock.patch.object(sys.modules[__name__], "PWSH", "/fake/bin/pwsh"), \
                mock.patch.object(sys.modules[__name__], "_run_pwsh", failing), mock.patch.object(time, "monotonic", lambda: 1000.0), \
                mock.patch.object(subprocess, "run", version):
            with ThreadPoolExecutor(max_workers=4) as pool:
                messages = list(pool.map(worker, range(4)))
        self.assertEqual(1, len(queries), f"{len(queries)} concurrent `--version` queries: the identity must be asked once per path")
        for message in messages:
            self.assertIn("PowerShell 7.4.1", message)

    def test_a_start_crash_then_a_retry_timeout_names_both_attempts(self):
        """B2: attempt 1 died of SIGSEGV after 1.3 s, attempt 2 was killed at the bound: the assertion still carries the first signal."""
        rows, message, started, _ = self._scripted([self.CRASH, subprocess.TimeoutExpired(["pwsh"], 598.7)], elapsed=[1.3, 598.7])
        self.assertIsNone(rows)
        self.assertEqual(2, len(started))
        for needle in ("timed out", "rc=-11", "signal 11", "attempt 1", "attempt 2", self.IDENTITY):
            self.assertIn(needle, message)
        _, first, _, _ = self._scripted([subprocess.TimeoutExpired(["pwsh"], 600)], elapsed=600)
        self.assertIn("attempt 1", first, "a timeout on the first attempt names it too")

    def test_a_start_crash_then_a_wrong_row_count_names_both_attempts(self):
        """B2 sibling: the retry ran but answered the wrong number of rows."""
        rows, message, _, _ = self._scripted([self.CRASH, subprocess.CompletedProcess([], 0, stdout="[]", stderr="")])
        self.assertIsNone(rows)
        for needle in ("answered 0 of 1", "rc=-11", "attempt 1", "attempt 2", self.IDENTITY):
            self.assertIn(needle, message)

    def test_every_failure_message_of_the_cache_probe_carries_the_attempt_history(self):
        """B2 class: every AssertionError the probe raises names the attempts made, so no reporting path can drop the first crash."""
        raises = [n for n in ast.walk(ast.parse(inspect.getsource(_cache_probe))) if isinstance(n, ast.Raise) and "AssertionError" in ast.unparse(n)]
        self.assertEqual(4, len(raises), "no-budget, timeout, failure and row-count messages")
        for node in raises:
            self.assertIn("attempts", ast.unparse(node), f"line {node.lineno} of _cache_probe reports a failure without the attempt history")

    @requires_pwsh
    def test_a_real_pwsh_that_exits_non_zero_with_no_output_gives_a_typed_message(self):
        with tempfile.TemporaryDirectory(prefix="hubvm-cacheprobe-real-") as tmp:
            lint = Path(tmp) / "exits.ps1"
            lint.write_text("[Environment]::Exit(7)\n", encoding="utf-8")  # ends the whole process (a bare `exit` only ends the dot-sourced scope)
            with self.assertRaises(AssertionError) as caught:
                _cache_probe(lint, [{"op": "state"}], Path(tmp), "real7")
        message = str(caught.exception)
        for needle in ("real7", "rc=7", "<no output>"):
            self.assertIn(needle, message)

    def test_a_probe_that_raises_in_setupclass_leaves_no_temp_dir(self):
        made: list[Path] = []
        real_mkdtemp = tempfile.mkdtemp

        def spy(*args, **kwargs):
            made.append(Path(real_mkdtemp(*args, **kwargs)))
            return str(made[-1])

        class Throwaway(LintCacheColdWarmTests):  # own cleanup list: the real class's must never be run from here
            pass

        Throwaway._class_cleanups = []
        self.addCleanup(lambda: [shutil.rmtree(d, ignore_errors=True) for d in made])
        with mock.patch.object(sys.modules[__name__], "_cache_probe", mock.Mock(side_effect=AssertionError("probe boom"))), \
                mock.patch.object(tempfile, "mkdtemp", spy):
            try:
                with self.assertRaises(AssertionError):
                    Throwaway.setUpClass()
            finally:
                Throwaway.doClassCleanups()  # what unittest does after a failed setUpClass
        self.assertEqual(1, len(made))
        self.assertFalse(made[0].exists(), "setUpClass leaked its temp dir when a fresh probe raised")


@requires_pwsh
class InvokeLaneRefusalTests(unittest.TestCase):
    """A lane on the hub host whose prompt asks for local playback is refused before any process, run dir or receipt exists."""

    def _run(self, host: str, prompt: str, run_dir: Path, script: Path = INVOKE_LANE):
        env = dict(os.environ, COMPUTERNAME=host)
        env.pop("MLVAPP_HUB_PLAYBACK_CI_FIXTURE", None)
        return subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script), "-Lane", "sonnet", "-Prompt", prompt,
             "-WorkDir", str(ROOT), "-RunDir", str(run_dir), "-TimeoutSec", "60"],
            capture_output=True, text=True, timeout=180, env=env,
        )

    def test_a_copy_without_its_lint_refuses_every_lane_fail_closed(self):
        """Without the lint the host cannot be checked, so even a venue host with a harmless prompt is refused -- never run unchecked."""
        with tempfile.TemporaryDirectory(prefix="hubvm-nolint-") as tmp:
            script = Path(tmp) / "Invoke-Lane.ps1"
            script.write_bytes(INVOKE_LANE.read_bytes())
            run_dir = Path(tmp) / "run"
            done = self._run("BACHELOR", "Build and run the console tests.\n", run_dir, script)
            out = done.stdout + done.stderr
            self.assertNotEqual(0, done.returncode, out)
            self.assertIn("local-playback-lint-missing", out)
            self.assertIn("HUB_VM_LOCAL_PLAYBACK_REFUSED", out)
            self.assertFalse(run_dir.exists(), "the refusal must come before any run dir exists")

    def test_a_lint_without_the_host_list_refuses_every_lane_fail_closed(self):
        with tempfile.TemporaryDirectory(prefix="hubvm-nohosts-") as tmp:
            coord = Path(tmp) / "coordination"
            coord.mkdir()
            script = coord / "Invoke-Lane.ps1"
            script.write_bytes(INVOKE_LANE.read_bytes())
            (coord / LINT_PS1.name).write_bytes(LINT_PS1.read_bytes())
            run_dir = Path(tmp) / "run"
            done = self._run("BACHELOR", "Build and run the console tests.\n", run_dir, script)
            out = done.stdout + done.stderr
            self.assertNotEqual(0, done.returncode, out)
            self.assertIn("hub-hosts.json not found", out)
            self.assertFalse(run_dir.exists(), "the refusal must come before any run dir exists")

    def test_red_hub_host_with_the_incident_prompt_is_refused_before_anything_starts(self):
        with tempfile.TemporaryDirectory(prefix="hubvm-lane-") as tmp:
            run_dir = Path(tmp) / "run"
            done = self._run("VIRTUAL-TEN", "Design.\n" + INCIDENT_LINE + "\n", run_dir)
            self.assertNotEqual(0, done.returncode)
            out = done.stdout + done.stderr
            self.assertIn("local-playback-prompt-refused", out)
            self.assertIn("HUB_VM_LOCAL_PLAYBACK_REFUSED", out)
            self.assertFalse(run_dir.exists(), "the refusal must come before any run dir exists")

    def test_red_the_current_hub_pc_mini3_with_the_incident_prompt_is_refused(self):
        # HUB-HOSTS-ADD-PC-MINI3-1: PC-MINI3 (COMPUTERNAME 'PC-Mini3') is the hub host since 2026-11-14.
        with tempfile.TemporaryDirectory(prefix="hubvm-lane-mini3-") as tmp:
            run_dir = Path(tmp) / "run"
            done = self._run("PC-Mini3", "Design.\n" + INCIDENT_LINE + "\n", run_dir)
            self.assertNotEqual(0, done.returncode)
            out = done.stdout + done.stderr
            self.assertIn("local-playback-prompt-refused", out)
            self.assertIn("HUB_VM_LOCAL_PLAYBACK_REFUSED", out)
            self.assertFalse(run_dir.exists(), "the refusal must come before any run dir exists")

    def test_the_gate_sits_before_every_process_launch_and_run_dir_creation(self):
        text = INVOKE_LANE.read_text(encoding="utf-8")
        gate = text.index("local-playback-prompt-refused")
        # Call sites only (a function DEFINITION that mentions New-Item sits earlier in the file and runs nothing).
        # The Windows-only paths (%APPDATA% launchers, the job object type) come after it too, so the refusal runs on every OS (hosted ubuntu CI).
        for later in ("Write-Utf8NoBom $promptPath", "$hookCopyPath = ", "# ---------------------------------------------------------------- 0.1 pre-flight",
                      "Join-Path $env:APPDATA", "Add-Type -TypeDefinition"):
            at = text.find(later)
            # A renamed needle must fail here, not silently drop its ordering guarantee.
            self.assertNotEqual(-1, at, f"needle {later!r} no longer in Invoke-Lane.ps1; re-pin the ordering test")
            self.assertLess(gate, at, f"gate must precede {later!r}")


@requires_pwsh
class LauncherGuardBlockTests(unittest.TestCase):
    """Runs ONLY the guard block of each tracked launcher (never the launcher): the hub host is refused with the typed exit code,
    a venue host and the exact CI-fixture override fall through. Running the launcher itself with no clip is exactly the act the rule forbids."""

    @staticmethod
    def _guard_block(name: str) -> str:
        lines = (PROFILING / name).read_text(encoding="utf-8").splitlines()
        # r13 (adversary pass 25 A5 sibling): exactly one guard condition line, or which copy runs is ambiguous. r16: the guard starts at
        # that line (the hosts are literals inside it; no list assignment precedes it). r19 (A5 on 03ebd5d2): the LIVE line, so a guard
        # kept in an unused here-string is never the block that runs.
        text = "\n".join(lines)
        start = text.count("\n", 0, _launcher_guard_line(text, f"{name} guard start").start())
        end = next(i for i in range(start, len(lines)) if lines[i].strip() == "}")
        return "\n".join(lines[start : end + 1])

    def _run_block(self, name: str, host: str, override: str | None):
        cfg = _config()
        with tempfile.TemporaryDirectory(prefix="hubvm-guard-") as tmp:
            probe = Path(tmp) / "guard.ps1"
            probe.write_text(self._guard_block(name) + "\nWrite-Output 'GUARD-PASSED'\n", encoding="ascii")
            env = dict(os.environ, COMPUTERNAME=host)
            env.pop(cfg["ciFixtureOverrideEnv"], None)
            if override is not None:
                env[cfg["ciFixtureOverrideEnv"]] = override
            return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)],
                                  capture_output=True, text=True, timeout=120, env=env)

    def test_each_launcher_guard_refuses_the_hub_host(self):
        cfg = _config()
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                done = self._run_block(name, "VIRTUAL-TEN", None)
                out = done.stdout + done.stderr
                self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                self.assertIn(cfg["refusalToken"], out)
                self.assertNotIn("GUARD-PASSED", out)
                self.assertEqual(cfg["refusalExitCode"], self._run_block(name, "virtual-ten", "1").returncode, "a truthy value is not the override")
                padded = " " + cfg["ciFixtureOverrideValue"] + " "
                self.assertEqual(cfg["refusalExitCode"], self._run_block(name, "VIRTUAL-TEN", padded).returncode, "a padded value is not the override")

    def test_red_r14_a_shadowing_function_cannot_open_a_launcher_guard(self):
        # r14 fix iteration 2 (adversary A1 on 03ebd5d2, blocker): the guard piped the host list through an unqualified Where-Object,
        # so a function of that name inherited from the caller emitted nothing, the count was 0 and the hub host ran. The guard calls
        # no command: a function named like any pipeline cmdlet changes nothing. Control: the same shadows on a venue host still pass.
        cfg = _config()
        shadows = "".join(f"function {cmd} {{ }}\n" for cmd in ("Where-Object", "ForEach-Object", "Select-Object", "Measure-Object",
                                                                   "Sort-Object", "Get-Variable", "Get-ChildItem", "Test-Path"))
        for name in GUARDED_LAUNCHERS:
            for host, refused in (("VIRTUAL-TEN", True), ("PC-Mini3", True), ("BACHELOR", False)):
                with self.subTest(launcher=name, host=host), tempfile.TemporaryDirectory(prefix="hubvm-shadow-") as tmp:
                    probe = Path(tmp) / "guard.ps1"
                    probe.write_text(shadows + self._guard_block(name) + "\nWrite-Output 'GUARD-PASSED'\n", encoding="ascii")
                    env = dict(os.environ, COMPUTERNAME=host)
                    env.pop(cfg["ciFixtureOverrideEnv"], None)
                    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(probe)],
                                          capture_output=True, text=True, timeout=120, env=env)
                    out = done.stdout + done.stderr
                    if refused:
                        self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                        self.assertNotIn("GUARD-PASSED", out)
                    else:
                        self.assertEqual(0, done.returncode, out)
                        self.assertIn("GUARD-PASSED", done.stdout)

    def test_red_r15_constrained_language_cannot_open_a_launcher_guard(self):
        # r15 (adversary A1 on f15d3bbb, major, introduced): the r14 guard cast a script block to [Predicate[string]]. Under
        # ConstrainedLanguage that cast is refused (ConversionSupportedOnlyToCoreTypes), the whole if statement is skipped with
        # ErrorActionPreference=Continue, and the hub host ran. The guard uses core types only ([string]::Equals on literal hosts since
        # r16), so it refuses the hub host in ConstrainedLanguage on both runtimes. Control: a venue host still passes in the same mode.
        # The refusal line itself ([Console]::Error.WriteLine) is master's text and is refused in this mode too, so this row pins the
        # exit code and that nothing after the guard runs, not the printed token.
        cfg = _config()
        clm = "$ExecutionContext.SessionState.LanguageMode = 'ConstrainedLanguage'\n$ErrorActionPreference = 'Continue'\n"
        runtimes = [("pwsh", PWSH)]
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 and sys.platform == "win32":
            runtimes.append(("powershell.exe", ps51))
        for label, exe in runtimes:
            for name in GUARDED_LAUNCHERS:
                for host, refused in (("VIRTUAL-TEN", True), ("PC-Mini3", True), ("BACHELOR", False)):
                    with self.subTest(runtime=label, launcher=name, host=host), tempfile.TemporaryDirectory(prefix="hubvm-clm-") as tmp:
                        probe = Path(tmp) / "guard.ps1"
                        probe.write_text(clm + self._guard_block(name) + "\nWrite-Output ('GUARD-PASSED ' + $ExecutionContext.SessionState.LanguageMode)\n",
                                         encoding="ascii")
                        env = dict(os.environ, COMPUTERNAME=host)
                        env.pop(cfg["ciFixtureOverrideEnv"], None)
                        done = subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)],
                                              capture_output=True, text=True, timeout=120, env=env)
                        out = done.stdout + done.stderr
                        self.assertNotIn("Predicate", out, "the guard must not need a non-core type")
                        if refused:
                            self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                            self.assertNotIn("GUARD-PASSED", out)
                        else:
                            self.assertEqual(0, done.returncode, out)
                            self.assertIn("GUARD-PASSED ConstrainedLanguage", done.stdout, "the control must run in ConstrainedLanguage")

    def test_red_r15_caller_scope_state_cannot_open_a_launcher_guard(self):
        # r15 fix iteration 1 (adversary A1 on 4c666fa4, major, introduced): the first r15 guard assigned a foreach loop variable, so a
        # caller that preset that name ReadOnly (AllScope) made the assignment fail, the if was skipped and the hub host ran. The guard
        # now assigns no variable of its own and reads no member of the result (r16: one ordinal compare per literal hub host, joined
        # by -or; no list variable, pipeline or script block at all). Rows: the preset loop variable, a preset $_, and ETS
        # script members named Where/ForEach/Count/Length on the array types, each in Full and ConstrainedLanguage on both runtimes.
        # Control: a venue host passes under the same presets.
        cfg = _config()
        presets = {
            "loop variable": "Set-Variable -Name hubHostNoLocalPlayback -Value BACHELOR -Option ReadOnly, AllScope\n",
            "dollar underbar": "Set-Variable -Name _ -Value BACHELOR -Option ReadOnly, AllScope\n",
            "ets members": "foreach ($t in 'System.Object[]', 'System.String[]', 'System.Array', 'System.Object') { "
                           "foreach ($m in 'Where', 'ForEach') { Update-TypeData -TypeName $t -MemberType ScriptMethod -MemberName $m -Value { , @() } -Force }; "
                           "foreach ($p in 'Count', 'Length') { Update-TypeData -TypeName $t -MemberType ScriptProperty -MemberName $p -Value { 0 } -Force } }\n",
        }
        runtimes = [("pwsh", PWSH)]
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 and sys.platform == "win32":
            runtimes.append(("powershell.exe", ps51))
        for label, exe in runtimes:
            for name in GUARDED_LAUNCHERS:
                for preset, text in presets.items():
                    for mode in ("FullLanguage", "ConstrainedLanguage"):
                        for host, refused in (("VIRTUAL-TEN", True), ("PC-Mini3", True), ("BACHELOR", False)):
                            with self.subTest(runtime=label, launcher=name, preset=preset, mode=mode, host=host), \
                                    tempfile.TemporaryDirectory(prefix="hubvm-preset-") as tmp:
                                probe = Path(tmp) / "guard.ps1"
                                probe.write_text("$ErrorActionPreference = 'Continue'\n" + text
                                                 + f"$ExecutionContext.SessionState.LanguageMode = '{mode}'\n"
                                                 + self._guard_block(name) + "\nWrite-Output 'GUARD-PASSED'\n", encoding="ascii")
                                env = dict(os.environ, COMPUTERNAME=host)
                                env.pop(cfg["ciFixtureOverrideEnv"], None)
                                done = subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)],
                                                      capture_output=True, text=True, timeout=120, env=env)
                                out = done.stdout + done.stderr
                                if refused:
                                    self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                                    self.assertNotIn("GUARD-PASSED", out)
                                else:
                                    self.assertEqual(0, done.returncode, out)
                                    self.assertIn("GUARD-PASSED", done.stdout)

    def test_red_r16_a_caller_preset_host_list_cannot_open_a_launcher_guard(self):
        # r16 (adversary A1 on ddc06d7f and 7c7be986, major, introduced): the guard assigned the host list to a variable and then read it,
        # so a caller that dot-sourced a launcher after presetting that name (typed [string], so the two-host array joined into one
        # string; a ValidateSet holding a venue; ReadOnly with a venue value) decided which hosts the guard compared, and the hub host ran.
        # The guard now names each hub host as a literal inside the condition and reads no variable but $env:, so no preset reaches it.
        # Rows: each preset in Full and ConstrainedLanguage on both runtimes. Control: a venue host (BACHELOR, never the preset's own
        # value ULTRA-MAGNUS, which the old guard compared and so refused) passes under the same presets.
        cfg = _config()
        presets = {
            "typed string": "[string]$hubHostsNoLocalPlayback = ''\n",
            "validate set": "[ValidateSet('ULTRA-MAGNUS')]$hubHostsNoLocalPlayback = 'ULTRA-MAGNUS'\n",
            "read-only": "Set-Variable -Name hubHostsNoLocalPlayback -Value ULTRA-MAGNUS -Option ReadOnly, AllScope\n",
        }
        runtimes = [("pwsh", PWSH)]
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 and sys.platform == "win32":
            runtimes.append(("powershell.exe", ps51))
        for label, exe in runtimes:
            for name in GUARDED_LAUNCHERS:
                for preset, text in presets.items():
                    for mode in ("FullLanguage", "ConstrainedLanguage"):
                        for host, refused in (("VIRTUAL-TEN", True), ("PC-Mini3", True), ("BACHELOR", False)):
                            with self.subTest(runtime=label, launcher=name, preset=preset, mode=mode, host=host), \
                                    tempfile.TemporaryDirectory(prefix="hubvm-list-preset-") as tmp:
                                probe = Path(tmp) / "guard.ps1"
                                probe.write_text("$ErrorActionPreference = 'Continue'\n" + text
                                                 + f"$ExecutionContext.SessionState.LanguageMode = '{mode}'\n"
                                                 + self._guard_block(name) + "\nWrite-Output 'GUARD-PASSED'\n", encoding="ascii")
                                env = dict(os.environ, COMPUTERNAME=host)
                                env.pop(cfg["ciFixtureOverrideEnv"], None)
                                done = subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)],
                                                      capture_output=True, text=True, timeout=120, env=env)
                                out = done.stdout + done.stderr
                                if refused:
                                    self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                                    self.assertNotIn("GUARD-PASSED", out)
                                else:
                                    self.assertEqual(0, done.returncode, out)
                                    self.assertIn("GUARD-PASSED", done.stdout)

    def test_red_r16_an_ets_member_on_string_cannot_open_a_launcher_guard(self):
        # r16 fix iteration 1 (adversary A1 on 38fdfaa7, major): the guard trimmed COMPUTERNAME with .Trim(), and an ETS ScriptMethod
        # named Trim on System.String (Update-TypeData in the caller's session) wins over the .NET method, so it returned a venue name,
        # no host compare matched and the hub host ran. The guard trims with the -replace operator and calls no member at all. Rows:
        # ETS Trim/TrimStart/TrimEnd/ToUpperInvariant on System.String (an ETS ToString or Equals on String wedges the runtime itself),
        # Full and ConstrainedLanguage, both runtimes. Control: BACHELOR passes.
        cfg = _config()
        ets = "".join(f"Update-TypeData -TypeName System.String -MemberType ScriptMethod -MemberName {m} -Value {{ 'BACHELOR' }} -Force\n"
                      for m in ("Trim", "TrimStart", "TrimEnd", "ToUpperInvariant"))
        runtimes = [("pwsh", PWSH)]
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 and sys.platform == "win32":
            runtimes.append(("powershell.exe", ps51))
        for label, exe in runtimes:
            for name in GUARDED_LAUNCHERS:
                for mode in ("FullLanguage", "ConstrainedLanguage"):
                    for host, refused in (("VIRTUAL-TEN", True), (" PC-Mini3 ", True), ("BACHELOR", False)):
                        with self.subTest(runtime=label, launcher=name, mode=mode, host=host), \
                                tempfile.TemporaryDirectory(prefix="hubvm-ets-") as tmp:
                            probe = Path(tmp) / "guard.ps1"
                            probe.write_text("$ErrorActionPreference = 'Continue'\n" + ets
                                             + f"$ExecutionContext.SessionState.LanguageMode = '{mode}'\n"
                                             + self._guard_block(name) + "\nWrite-Output 'GUARD-PASSED'\n", encoding="ascii")
                            env = dict(os.environ, COMPUTERNAME=host)
                            env.pop(cfg["ciFixtureOverrideEnv"], None)
                            done = subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)],
                                                  capture_output=True, text=True, timeout=120, env=env)
                            out = done.stdout + done.stderr
                            if refused:
                                self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                                self.assertNotIn("GUARD-PASSED", out)
                            else:
                                self.assertEqual(0, done.returncode, out)
                                self.assertIn("GUARD-PASSED", done.stdout)

    def test_red_r16_the_guard_condition_calls_no_member(self):
        # r16 fix iteration 1 (adversary A1 on 38fdfaa7): an instance member an ETS extension could shadow decides nothing. Only static
        # members of core types (`[string]::Equals`, `[StringComparison]::...`) appear in the condition.
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                cond = re.sub(r"'[^']*'", "''", HubHostOrdinalIdentityTests._guard_condition(name))
                self.assertNotRegex(cond, r"(?<!:)\.\s*[A-Za-z_]", f"{name}: the guard condition calls an instance member")

    def test_red_r16_the_guard_reads_only_environment_variables_and_invokes_nothing(self):
        # r16 (the A1 class, plus fast-suites on 7c7be986): every variable the guard block reads is an $env: name (a caller can preset any
        # other one), and it holds no invocation operator, pipeline or command. A `&` site also breaks the attr-CUDA closure census of
        # every generator older than its exclusion entry (test_dual_venue_evidence GeneratorByteIdentityAndVariantTests and
        # LookReceiptGeneratorTests run the baseline generator over this head's run-release-gui-smoke.ps1).
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                block = self._guard_block(name)
                names = re.findall(r"\$(?:\{([^}]*)\}|([A-Za-z_][\w:]*))", block)
                read = sorted({(a or b) for a, b in names})
                self.assertEqual([], [v for v in read if not v.lower().startswith("env:")], f"{name}: the guard reads a non-$env: variable")
                code = re.sub(r"'[^']*'|\"[^\"]*\"", "''", block)
                self.assertNotRegex(code, r"&|\|", f"{name}: the guard holds an invocation operator or a pipeline")
                self.assertNotRegex(code, r"(?m)(?:^|[\s(;])\.\s*[{$'\"(\w]", f"{name}: the guard dot-sources something")
                self.assertNotRegex(code, r"=(?!=)", f"{name}: the guard assigns something")

    def test_each_launcher_guard_refuses_every_listed_hub_host_in_any_case(self):
        # HUB-HOSTS-ADD-PC-MINI3-1: the current hub's COMPUTERNAME is 'PC-Mini3'; every host in the json, in every spelling, is refused.
        cfg = _config()
        self.assertIn("PC-MINI3", cfg["hubHosts"])
        spellings = {"PC-Mini3"}
        for host in cfg["hubHosts"]:
            spellings |= {host, host.lower(), host.title()}
        for name in GUARDED_LAUNCHERS:
            for spelling in sorted(spellings):
                with self.subTest(launcher=name, host=spelling):
                    done = self._run_block(name, spelling, None)
                    out = done.stdout + done.stderr
                    self.assertEqual(cfg["refusalExitCode"], done.returncode, out)
                    self.assertIn(cfg["refusalToken"], out)
                    self.assertNotIn("GUARD-PASSED", out)

    def test_each_launcher_guard_lets_a_venue_and_the_fixture_override_through(self):
        cfg = _config()
        for name in GUARDED_LAUNCHERS:
            with self.subTest(launcher=name):
                for host, override in (("BACHELOR", None), ("ULTRA-MAGNUS", None), ("Bachelor", None), ("Ultra-Magnus", None),
                                       ("VIRTUAL-TEN", cfg["ciFixtureOverrideValue"]), ("PC-Mini3", cfg["ciFixtureOverrideValue"])):
                    done = self._run_block(name, host, override)
                    self.assertEqual(0, done.returncode, f"{host}/{override}: {done.stdout}{done.stderr}")
                    self.assertIn("GUARD-PASSED", done.stdout)


def _oracle_hub_refuses(name: str, override: str | None, hosts: list[str], value: str) -> bool:
    """The exact rule (r5, sol r4 B1): the override is set only by the exact value (ordinal, untrimmed), and a host is a hub host only
    when its trimmed name equals a listed name as a WHOLE, ignoring ASCII case only. The listed names are ASCII, so a name holding any
    non-ASCII character is never a hub host, however a runtime's linguistic table weighs that character."""
    if override == value:
        return False
    n = name.strip()
    return n.isascii() and n.upper() in {h.upper() for h in hosts}


@requires_pwsh
class HubHostOrdinalIdentityTests(unittest.TestCase):
    """HUB-HOSTS-ADD-PC-MINI3-1 r5 (sol r4 B1 on 71c55907, HOST-GUARD-ORDINAL-IDENTITY). Windows PowerShell 5.1 compared the host name
    linguistically (-contains after ToUpperInvariant in the seven launcher guards, -ieq in Test-HubHost): its .NET Framework table gives
    no weight to a letter newer than Unicode 8, so 'PC-MINI3'+U+0860 and U+1C90+'PC-MINI3' WERE the hub there (exit 17), and pwsh said
    another host. The same linguistic compare let 'CI_FIXTURE_ONLY'+U+00AD pass as the override on both runtimes (sol r4 hardening
    HUB-FIXTURE-ORDINAL-OVERRIDE, same line, same defect class). Every guard copy runs in ONE process per runtime here, over the
    verdict-table names and a seeded generated set, against the exact oracle _oracle_hub_refuses. r10 (G5 scope restore): Test-HubHost
    in the prompt lint keeps master's text in this PR; its ordinal form is HUB-HOSTS-LINT-FAIL-CLOSED-1's."""

    VERDICT_ROWS = (
        ("PC-MINI3" + "ࡠ", None),
        ("Ა" + "PC-MINI3", None),
        ("PC-Mini3", None),
        ("PC-MINI3-2", None),
    )

    @staticmethod
    def _guard_condition(name: str) -> str:
        lines = (PROFILING / name).read_text(encoding="utf-8").splitlines()
        # r13 (adversary pass 25 A5 sibling): exactly one guard condition line, or which copy runs is ambiguous. r16: the hosts are
        # literals inside it, so the condition alone is the whole guard decision. r19 (A5 on 03ebd5d2): the LIVE line.
        start = _launcher_guard_line("\n".join(lines), f"{name} guard start").group(0)
        cond = re.fullmatch(r"if \((.*)\) \{", start)
        if cond is None:
            raise AssertionError(f"{name}: the guard if-line changed shape: {start!r}")
        return cond.group(1)

    @classmethod
    def _cases(cls) -> list[tuple[str, str | None]]:
        cfg = _config()
        hosts, value = cfg["hubHosts"], cfg["ciFixtureOverrideValue"]
        rng = random.Random(20261202 + 5)
        cases: list[tuple[str, str | None]] = list(cls.VERDICT_ROWS)
        # Named shapes: the reported letters on the other side, a soft hyphen and joiners, letters a fold table could map onto ASCII
        # (dotless i, long s, Kelvin sign, dotted capital I), case, padding, longer names, and the override's exact and near values.
        for h in hosts:
            cases += [(h, None), (h.lower(), None), (h.title(), None), (" " + h + " ", None), (h + "-2", None), ("X" + h, None),
                      (h + "Ა", None), ("ࡠ" + h, None), (h + "­", None), (h[:2] + "‍" + h[2:], None),
                      (h[:2] + "‌" + h[2:], None), (h.replace("I", "ı", 1), None), (h.replace("I", "İ", 1), None),
                      (h.lower().replace("i", "ı", 1), None), (h.replace("T", "K", 1), None), (h.lower() + "ſ", None),
                      (h, value), (h, value + "­"), (h, value + "ࡠ"), (h, "Ა" + value), (h, " " + value), (h, value + " "),
                      (h, value.lower()), (h, "1")]
        pool = [c for c in range(0x80, 0x10000) if not 0xD800 <= c <= 0xDFFF and c not in (0xFFFE, 0xFFFF, 0x180E)
                and unicodedata.category(chr(c)) not in ("Cc", "Zs", "Zl", "Zp")]
        for i in range(240):
            h = hosts[i % len(hosts)]
            ch = chr(rng.choice(pool))
            at = rng.randrange(len(h) + 1)
            flipped = "".join(c.lower() if rng.random() < 0.5 else c for c in h)
            shape = i % 6
            if shape == 0:
                cases.append((ch + flipped, None))
            elif shape == 1:
                cases.append((flipped + ch, None))
            elif shape == 2:
                cases.append((flipped[:at] + ch + flipped[at:], None))
            elif shape == 3:
                at = min(at, len(h) - 1)
                cases.append((flipped[:at] + ch + flipped[at + 1:], None))
            elif shape == 4:
                cases.append((flipped, value[:at % len(value)] + ch + value[at % len(value):]))
            else:
                cases.append((flipped, None))
        return cases

    def _verdicts(self, exe: str, cases: list[tuple[str, str | None]]) -> dict[str, list[int]]:
        cfg = _config()
        env_name = cfg["ciFixtureOverrideEnv"]
        with tempfile.TemporaryDirectory(prefix="hubvm-ordinal-") as tmp:
            corpus = Path(tmp) / "cases.json"
            corpus.write_text(json.dumps([{"n": n, "o": o} for n, o in cases]), encoding="ascii")
            # r10 (G5 scope restore): the seven launcher guards only. Test-HubHost in the prompt lint keeps master's compare in this PR;
            # its ordinal form moved to HUB-HOSTS-LINT-FAIL-CLOSED-1 with the rest of the lint hardening.
            body = []
            labels = []
            for k, launcher in enumerate(GUARDED_LAUNCHERS):
                cond = self._guard_condition(launcher)
                body.append(f"function GuardProbe{k} {{ [bool]({cond}) }}")
                labels.append((f"GuardProbe{k}", launcher))
            # No @( ) around the pipeline: Windows PowerShell 5.1's ConvertFrom-Json writes the whole array as ONE object, and @( ) would
            # wrap it into a one-element array; assigning it and enumerating the variable walks the elements on both runtimes.
            body.append("$cases = Get-Content -LiteralPath " + _psq(corpus) + " -Raw -Encoding UTF8 | ConvertFrom-Json")
            body.append("$i = 0")
            body.append("foreach ($c in $cases) {")
            body.append(f"    if ($null -eq $c.o) {{ Remove-Item -LiteralPath Env:\\{env_name} -ErrorAction SilentlyContinue }} "
                        f"else {{ [Environment]::SetEnvironmentVariable('{env_name}', [string]$c.o) }}")
            body.append("    $env:COMPUTERNAME = [string]$c.n")
            for fn, _ in labels:
                body.append(f"    'V {fn} ' + $i + ' ' + [int](& {fn})")
            body.append("    $i++")
            body.append("}")
            probe = Path(tmp) / "probe.ps1"
            _write_probe(probe, "\n".join(body) + "\n")
            env = dict(os.environ)
            env.pop(env_name, None)
            # r22 (adversary advisory A13 on 2cfd95d1): bytes, decoded by _probe_text, so a bare CR reaches the record check below
            # (text=True's universal newlines turned it into LF in the pipe, and CR-terminated records were collected).
            done = subprocess.run([exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)],
                                  capture_output=True, timeout=LINT_PROBE_BOUND_SEC, env=env)
        stdout, stderr = _probe_text(done.stdout), _probe_text(done.stderr)
        out: dict[str, list[int]] = {launcher: [-1] * len(cases) for _, launcher in labels}
        names = dict(labels)
        # r14 (adversary pass 25 advisory A14): the probe's own number indexed the slots, so 'V GuardProbe0 -1 0' filled the last slot by
        # negative indexing. A record is exactly 'V <listed guard> <unsigned index in range> <0|1>', each slot is filled once, and every
        # other non-empty stdout line fails the collector.
        bad: list[str] = []
        # r14 fix iteration 2 (adversary advisory A9 on 03ebd5d2): records end at LF only, and an index has at most 9 digits.
        # r22 fix iteration 1 (adversary advisory A4 on 236ccd11): a record ends at LF (a CR directly before it dropped), so text
        # after the last LF is an unterminated record, a bare CR anywhere stays in its line, and only an EMPTY line is skipped.
        *records, tail = re.split(r"\r?\n", stdout)
        if tail:
            bad.append(tail)
        for ln in records:
            if ln == "":
                continue
            m = re.fullmatch(r"V (GuardProbe\d{1,3}) (0|[1-9][0-9]{0,8}) ([01])", ln)
            if m is None or m.group(1) not in names or int(m.group(2)) >= len(cases) or out[names[m.group(1)]][int(m.group(2))] != -1:
                bad.append(ln)
                continue
            out[names[m.group(1)]][int(m.group(2))] = int(m.group(3))
        self.assertEqual([], bad[:20], f"{exe}: {len(bad)} malformed, unlisted, out-of-range or repeated probe record(s)")
        self.assertEqual("", stderr, f"{exe}: the probe wrote to stderr rc={done.returncode}")
        missing = [k for k, v in out.items() if -1 in v]
        self.assertEqual([], missing, f"{exe}: probe incomplete rc={done.returncode} stderr={stderr[-2000:]}")
        # r11 (adversary pass 22 advisory A9): every record arriving is not enough; the probe must also have exited 0.
        self.assertEqual(0, done.returncode, f"{exe}: probe failed rc={done.returncode} stderr={stderr[-2000:]}")
        return out

    def _runtimes(self) -> list[tuple[str, str]]:
        runtimes = [("pwsh", PWSH)]
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 and sys.platform == "win32":
            runtimes.append(("powershell.exe", ps51))
        return runtimes

    def test_red_r5_the_verdict_table_names_are_decided_by_whole_name_on_both_runtimes(self):
        cfg = _config()
        cases = list(self.VERDICT_ROWS)
        expect = [0, 0, 1, 0]
        self.assertEqual(expect, [int(_oracle_hub_refuses(n, o, cfg["hubHosts"], cfg["ciFixtureOverrideValue"])) for n, o in cases])
        runtimes = self._runtimes()
        if sys.platform == "win32":
            self.assertEqual(2, len(runtimes), "Windows PowerShell 5.1 must run this row on Windows (the defect was 5.1-only)")
        for label, exe in runtimes:
            for guard, got in self._verdicts(exe, cases).items():
                with self.subTest(runtime=label, guard=guard):
                    self.assertEqual(expect, got, f"{label} {guard}: 'PC-MINI3'+U+0860, U+1C90+'PC-MINI3', 'PC-Mini3', 'PC-MINI3-2'")

    def test_red_r5_every_guard_copy_matches_the_exact_oracle_on_both_runtimes(self):
        # FIX-ROUND-CLASS-SWEEP item 4: a differential test over generated names and overrides against the exact oracle.
        cfg = _config()
        cases = self._cases()
        expect = [int(_oracle_hub_refuses(n, o, cfg["hubHosts"], cfg["ciFixtureOverrideValue"])) for n, o in cases]
        self.assertGreater(sum(expect), 20, "the generated set must hold hub names too, not only other hosts")
        self.assertGreater(len(expect) - sum(expect), 150, "the generated set must hold many longer and marked names")
        results = {}
        for label, exe in self._runtimes():
            results[label] = self._verdicts(exe, cases)
            for guard, got in results[label].items():
                with self.subTest(runtime=label, guard=guard):
                    wrong = [(repr(n), repr(o), g, e) for (n, o), g, e in zip(cases, got, expect) if g != e]
                    self.assertEqual([], wrong[:20], f"{label} {guard}: {len(wrong)} of {len(cases)} disagree (name, override, got, oracle)")
        if "powershell.exe" in results:
            self.assertEqual(results["pwsh"], results["powershell.exe"], "powershell.exe and pwsh disagree")

    def test_red_r11_a_failed_probe_fails_the_verdict_collector(self):
        # r11 (adversary pass 22 advisory A9 on d331cd1d): the collector checked only that every verdict record arrived, so a probe that
        # printed them all and then exited 17 still validated. A non-zero probe exit fails the collector; exit 0 with the same records
        # is collected (control).
        cases = list(self.VERDICT_ROWS)
        vector = [i % 2 for i in range(len(cases))]
        stdout = "".join(f"V GuardProbe{k} {i} {v}\n" for k in range(len(GUARDED_LAUNCHERS)) for i, v in enumerate(vector))
        failed = subprocess.CompletedProcess(args=[], returncode=17, stdout=stdout, stderr="synthetic failure after last verdict")
        with mock.patch.object(subprocess, "run", return_value=failed):
            with self.assertRaisesRegex(AssertionError, "rc=17"):
                self._verdicts(PWSH, cases)
        ok = subprocess.CompletedProcess(args=[], returncode=0, stdout=stdout, stderr="")
        with mock.patch.object(subprocess, "run", return_value=ok):
            self.assertEqual({launcher: vector for launcher in GUARDED_LAUNCHERS}, self._verdicts(PWSH, cases))

    def test_red_r14_a_malformed_probe_record_fails_the_verdict_collector(self):
        # r14 (adversary pass 25 advisory A14 on bfe4b98a): the collector indexed its slots with the probe's own number, so
        # 'V GuardProbe0 -1 0' filled the LAST slot through Python's negative indexing and a complete-looking vector validated. Every
        # record must name one listed guard, one case index in range, once, with a 0/1 verdict; a stray line or stderr on exit 0 fails.
        # Generated rows: every guard x every malformation, each against the same clean vector (control: the clean vector is collected).
        cases = list(self.VERDICT_ROWS)
        last = len(cases) - 1
        vector = [i % 2 for i in range(len(cases))]

        def records(k_bad: int, swap: tuple[str, str] | None = None, extra: str = "") -> str:
            lines = [f"V GuardProbe{k} {i} {v}" for k in range(len(GUARDED_LAUNCHERS)) for i, v in enumerate(vector)]
            if swap is not None:
                at = lines.index(swap[0].format(k=k_bad))
                lines[at] = swap[1].format(k=k_bad)
            return "\n".join(lines) + "\n" + extra.format(k=k_bad)

        malformed = {
            "negative index": (records, (f"V GuardProbe{{k}} {last} {vector[last]}", f"V GuardProbe{{k}} -1 {vector[last]}"), ""),
            "index past the end": (records, (f"V GuardProbe{{k}} {last} {vector[last]}", f"V GuardProbe{{k}} {last + 1} {vector[last]}"), ""),
            "duplicate record": (records, None, f"V GuardProbe{{k}} 0 {vector[0]}\n"),
            "conflicting duplicate": (records, None, f"V GuardProbe{{k}} 0 {1 - vector[0]}\n"),
            "signed index": (records, (f"V GuardProbe{{k}} 0 {vector[0]}", f"V GuardProbe{{k}} +0 {vector[0]}"), ""),
            "verdict not 0/1": (records, (f"V GuardProbe{{k}} 0 {vector[0]}", "V GuardProbe{k} 0 2"), ""),
            "negative verdict": (records, (f"V GuardProbe{{k}} 0 {vector[0]}", "V GuardProbe{k} 0 -1"), ""),
            "unlisted guard": (records, None, f"V GuardProbe{len(GUARDED_LAUNCHERS)} 0 0\n"),
            "stray line": (records, None, "WARNING: synthetic nonterminating warning\n"),
            # r14 fix iteration 2 (adversary advisory A9 on 03ebd5d2): an index too long for int() fails as a record, not a ValueError
            "huge index": (records, (f"V GuardProbe{{k}} 0 {vector[0]}", "V GuardProbe{k} " + "9" * 4301 + f" {vector[0]}"), ""),
        }
        # A9: records separated by U+000B or U+2028 instead of LF are ONE line (str.splitlines invented the seven records).
        for sep in ("\v", " ", "\f", "\x85"):
            glued = subprocess.CompletedProcess(args=[], returncode=0, stderr="",
                                                stdout=sep.join(f"V GuardProbe{k} {i} {v}" for k in range(len(GUARDED_LAUNCHERS))
                                                                for i, v in enumerate(vector)) + sep)
            with self.subTest(separator=repr(sep)), mock.patch.object(subprocess, "run", return_value=glued):
                with self.assertRaisesRegex(AssertionError, "probe record"):
                    self._verdicts(PWSH, cases)
        for k in range(len(GUARDED_LAUNCHERS)):
            for label, (build, swap, extra) in malformed.items():
                with self.subTest(guard=k, malformation=label):
                    bad = subprocess.CompletedProcess(args=[], returncode=0, stdout=build(k, swap, extra), stderr="")
                    with mock.patch.object(subprocess, "run", return_value=bad):
                        with self.assertRaisesRegex(AssertionError, "probe record"):
                            self._verdicts(PWSH, cases)
        # r14 fix iteration 1 (adversary advisory A4 on 2ec2c096): whitespace on stderr is output too; only an EMPTY stderr is quiet.
        for err in ("synthetic nonterminating error", " \t\n", "\n", " "):
            noisy = subprocess.CompletedProcess(args=[], returncode=0, stdout=records(0), stderr=err)
            with self.subTest(stderr=err), mock.patch.object(subprocess, "run", return_value=noisy):
                with self.assertRaisesRegex(AssertionError, "stderr"):
                    self._verdicts(PWSH, cases)
        ok = subprocess.CompletedProcess(args=[], returncode=0, stdout=records(0), stderr="")
        with mock.patch.object(subprocess, "run", return_value=ok):
            self.assertEqual({launcher: vector for launcher in GUARDED_LAUNCHERS}, self._verdicts(PWSH, cases))

    def test_red_r22_a_bare_cr_never_ends_a_probe_record(self):
        # r22 (adversary advisory A13 on 2cfd95d1, minor, introduced): the probe was captured with text=True, whose universal newlines
        # turn a bare CR into LF in the pipe, so a vector of CR-terminated records was collected as valid. The fake run returns what
        # subprocess returns for the arguments it is given: bytes, or (text, universal_newlines, encoding or errors set) the decoded
        # text with CRLF and then CR translated to LF (subprocess._translate_newlines). Controls: LF and CRLF records are collected.
        cases = list(self.VERDICT_ROWS)
        vector = [i % 2 for i in range(len(cases))]
        lines = [f"V GuardProbe{k} {i} {v}" for k in range(len(GUARDED_LAUNCHERS)) for i, v in enumerate(vector)]
        real_run = subprocess.run

        def fake(stdout: bytes):
            def run(*args, **kwargs):
                if Path(str(args[0][-1])).name != "probe.ps1":
                    return real_run(*args, **kwargs)  # the code mask that reads each guard condition runs for real
                if kwargs.get("text") or kwargs.get("universal_newlines") or kwargs.get("encoding") or kwargs.get("errors"):
                    text = stdout.decode(kwargs.get("encoding") or "utf-8", kwargs.get("errors") or "strict")
                    return subprocess.CompletedProcess(args[0], 0, stdout=text.replace("\r\n", "\n").replace("\r", "\n"), stderr="")
                return subprocess.CompletedProcess(args[0], 0, stdout=stdout, stderr=b"")
            return run

        rows = {
            "A13 input: every record ends at a bare CR": "\r".join(lines) + "\r",
            "CR CR LF after every record": "\r\r\n".join(lines) + "\r\r\n",
            "bare CR inside the stream, CRLF at its end": "\r".join(lines) + "\r\n",
            "one bare CR between two records": "\n".join(lines[:3]) + "\r" + "\n".join(lines[3:]) + "\n",
            # r22 fix iteration 1 (adversary advisory A4 on 236ccd11): the LAST record ended by a bare CR at end of output, and a line
            # holding only U+000B (skipped as blank), were collected; a record ends at LF, and only an empty line is skipped.
            "A4 input: the last record ends at a bare CR": "\n".join(lines) + "\r",
            "A4 input: a line holding only U+000B": "\n".join(lines) + "\n\x0b\n",
            "the last record has no terminator": "\n".join(lines),
        }
        for label, stdout in rows.items():
            with self.subTest(row=label), mock.patch.object(subprocess, "run", side_effect=fake(stdout.encode("ascii"))):
                with self.assertRaisesRegex(AssertionError, "probe record"):
                    self._verdicts(PWSH, cases)
        for label, sep in (("control: LF", "\n"), ("control: CRLF", "\r\n")):
            with self.subTest(row=label), mock.patch.object(subprocess, "run", side_effect=fake((sep.join(lines) + sep).encode("ascii"))):
                self.assertEqual({launcher: vector for launcher in GUARDED_LAUNCHERS}, self._verdicts(PWSH, cases))

    def test_host_identity_compares_are_ordinal_in_every_copy(self):
        # Static pin: no linguistic operator decides host identity or the override in a launcher guard.
        cfg = _config()
        for launcher in GUARDED_LAUNCHERS:
            with self.subTest(launcher=launcher):
                cond = self._guard_condition(launcher)
                self.assertIn("[StringComparison]::OrdinalIgnoreCase", cond)
                self.assertIn(f"[string]::Equals($env:{cfg['ciFixtureOverrideEnv']}, '{cfg['ciFixtureOverrideValue']}', "
                              "[StringComparison]::Ordinal)", cond)
                self.assertNotRegex(cond, r"(?i)-(?:c|i)?(?:contains|in|eq|ne|like|match)\b|ToUpper|ToLower")


class CollectCountsRuntimeLoadFaultTests(unittest.TestCase):
    """CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1 (Dot request 6719935021, hub ACK 6720120141 on PR #420). Tests run 42465921249 attempt 1, job 128685301743
    (Repo Hygiene Python ubuntu shard 1/4): PromptLintTests.test_green_r13_an_executable_carrying_its_own_route_passes died in _collect_counts with
    "lint probe failed: Unhandled exception. System.IO.FileLoadException: The given assembly name was invalid." -- the pwsh child failed to load a framework
    assembly before any lint code ran (the same start fault as run 41585926746 job 125751263016 and run 40208899717, where `_findings` printed `0 != -6`).
    These tests feed _collect_counts a scripted probe carrying that exact stderr, so no pwsh is needed. Base behaviour (0a553b4e): the generic "lint probe failed"."""

    # The stderr as the job log printed it (stdout is not in the log). The PublicKeyToken is 15 hex characters there, one short of the real key.
    REAL_STDERR = ("Unhandled exception. System.IO.FileLoadException: The given assembly name was invalid.\n"
                   "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKeyToken=b03f5f7f11d50a3'\n"
                   "   at System.Reflection.AssemblyNameParser.Parse(ReadOnlySpan`1 name)\n"
                   "   at System.Reflection.AssemblyName.ParseAsAssemblySpec(Char* pAssemblyName, Void* pAssemblySpec)\n\n")
    BANNER = "An error has occurred that was not properly handled. Additional information is shown below. The PowerShell process will exit."

    class Scripted:
        """A finished probe: what Popen.communicate() would hand back, and when it started and ended (time.monotonic())."""

        def __init__(self, returncode: int, stdout: str, stderr: str, lasted: float = 0.9,
                     name: str = "r13-pass-probe.ps1", *, started_at: float | None = None):
            self.args = ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", name]
            self.returncode = returncode
            self.started_at = time.monotonic() if started_at is None else started_at
            self.ended_at = self.started_at + lasted
            self._streams = (stdout, stderr)

        def poll(self):
            return self.returncode

        def communicate(self, timeout=None):
            return self._streams

    def _collect(self, first, later=(), deadline_in: float = 600.0):
        """_collect_counts(first, 1) with each re-probe taken from `later`; returns (counts or None, message or None, probes started, stderr text)."""
        started: list = []
        script = list(later)

        def fake_popen(probe, counted=True):
            started.append(probe.name)
            return script.pop(0)

        err = io.StringIO()
        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", fake_popen), contextlib.redirect_stderr(err):
            try:
                counts = _collect_counts(first, 1, time.monotonic() + deadline_in)
            except AssertionError as caught:
                return None, str(caught), started, err.getvalue()
        return counts, None, started, err.getvalue()

    def _fault(self, **kw):
        return self.Scripted(-6, kw.pop("stdout", ""), kw.pop("stderr", self.REAL_STDERR), **kw)

    def test_a_runtime_load_fault_is_re_probed_once_and_the_second_answer_stands(self):
        counts, message, started, err = self._collect(self._fault(), [self.Scripted(0, "[1]", "")])
        self.assertIsNone(message)
        self.assertEqual([1], counts)
        self.assertEqual(["r13-pass-probe.ps1"], started, "exactly one re-probe of the same probe script")
        self.assertIn("r13-pass-probe.ps1", err, "the re-probe is logged on stderr with the probe name")
        self.assertIn("rc=-6", err)

    def test_two_runtime_load_faults_raise_the_typed_start_fault_not_the_generic_lint_failure(self):
        counts, message, started, _ = self._collect(self._fault(), [self._fault(stdout=self.BANNER)])
        self.assertIsNone(counts)
        self.assertEqual(1, len(started), "one re-probe, never two")
        self.assertTrue(message.startswith("lint probe start fault: pwsh runtime load failure"), message)
        self.assertNotIn("lint probe failed", message)
        for needle in ("r13-pass-probe.ps1", "rc=-6", "attempt 1", "attempt 2", "The given assembly name was invalid", "System.Collections.Specialized"):
            self.assertIn(needle, message)

    def test_the_re_probe_stays_inside_the_shared_deadline(self):
        counts, message, started, _ = self._collect(self._fault(), [self.Scripted(0, "[1]", "")], deadline_in=-1.0)
        self.assertIsNone(counts)
        self.assertEqual([], started, "a spent deadline leaves no budget for the re-probe")
        self.assertTrue(message.startswith("lint probe start fault: pwsh runtime load failure"), message)
        self.assertIn("no budget", message)

    def test_a_genuine_lint_failure_is_not_re_probed_and_keeps_the_generic_message(self):
        """Guard rows: each is a pwsh failure that is NOT a start fault, so it fails once, as before, with "lint probe failed"."""
        row = '[{"op":"lint","findings":[]}]'
        # A real monotonic timestamp can round start + window down when it
        # crosses a precision boundary. Give this synthetic boundary exact endpoints.
        at_boundary = self.Scripted(
            -6, "", self.REAL_STDERR, lasted=LINT_PROBE_START_WINDOW_SEC, started_at=0.0
        )
        rows = (
            ("(a) lint output present", self.Scripted(-6, row, self.REAL_STDERR)),
            ("(a) lint output beside the banner", self.Scripted(-6, self.BANNER + "\n[1]", self.REAL_STDERR)),
            ("(b) a plain non-zero exit", self.Scripted(1, "", self.REAL_STDERR)),
            ("(b) exit 134", self.Scripted(134, "", self.REAL_STDERR)),
            ("(c) at the start window", at_boundary),
            ("(c) past the start window", self.Scripted(-6, "", self.REAL_STDERR, lasted=30.0)),
            ("(d) another stderr text", self.Scripted(-6, "", "Segmentation fault")),
            ("(d) a lint error", self.Scripted(1, "", "Get-LocalPlaybackPromptFindings : the term is not recognized")),
            ("(d) another line beside the real one", self.Scripted(-6, "", self.REAL_STDERR + "FAIL: lint cache state corrupt\n")),
            ("(d) the literal inside prose", self.Scripted(-6, "", "FAIL: lint state corrupt; The given assembly name was invalid. (quoted input)")),
            ("(e) an external kill", self.Scripted(-9, "", self.REAL_STDERR)),
        )
        for name, probe in rows:
            counts, message, started, err = self._collect(probe, [self.Scripted(0, "[1]", "")])
            self.assertIsNone(counts, name)
            self.assertTrue(message.startswith("lint probe failed: "), f"{name}: {message}")
            self.assertEqual([], started, f"{name} must not be re-probed")
            self.assertNotIn("start fault", err)

    def test_a_probe_that_times_out_is_not_re_probed(self):
        class Slow(self.Scripted):
            def poll(self):
                return None

            def kill(self):
                self.returncode = -9

            def communicate(self, timeout=None):
                if self.returncode == -9:
                    return self._streams
                raise subprocess.TimeoutExpired(self.args, timeout)

        counts, message, started, _ = self._collect(Slow(-6, "", self.REAL_STDERR), [self.Scripted(0, "[1]", "")], deadline_in=0.05)
        self.assertIsNone(counts)
        self.assertEqual([], started)
        self.assertIn("did not finish inside its budget", message)

    def test_a_re_probe_that_fails_for_a_real_reason_reports_that_reason(self):
        counts, message, started, _ = self._collect(self._fault(), [self.Scripted(1, "", "Get-LocalPlaybackPromptFindings : the term is not recognized")])
        self.assertIsNone(counts)
        self.assertEqual(1, len(started))
        self.assertTrue(message.startswith("lint probe failed: "), message)
        self.assertIn("not recognized", message)

    def test_a_probe_that_succeeds_is_untouched(self):
        counts, message, started, err = self._collect(self.Scripted(0, "[0]", ""))
        self.assertEqual(([0], None, [], ""), (counts, message, started, err))

    def test_the_typed_failure_is_an_assertion_error_that_names_the_kind(self):
        _, message, _, _ = self._collect(self._fault(), [self._fault()])
        with self.assertRaises(LintProbeStartFault) as caught:
            self._raise_typed()  # two scripted faults in a row
        self.assertIsInstance(caught.exception, AssertionError)
        self.assertEqual("pwsh runtime load failure", caught.exception.kind)
        self.assertIn("pwsh runtime load failure", message)
        # a silent fault signal is a start fault too, but it is not called a runtime load failure
        _, silent, _, _ = self._collect(self.Scripted(-11, "", ""), [self.Scripted(-11, "", "")])
        self.assertTrue(silent.startswith("lint probe start fault: pwsh start-up crash"), silent)

    def _raise_typed(self):
        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", lambda probe, counted=True: self._fault()):
            return _collect_counts(self._fault(), 1, time.monotonic() + 60)

    def test_the_classifier_accepts_each_stderr_shape_the_hosted_logs_printed(self):
        """The three real shapes: run 42465921249 (15 hex digits of the token), run 40208899717 (`PublicKeyToken=b0` + a garbage character), run 41585926746
        (`PublicKey` + a garbage character, with the banner on stdout)."""
        head = "Unhandled exception. System.IO.FileLoadException: The given assembly name was invalid.\n"
        tail = ("   at System.Reflection.AssemblyNameParser.Parse(ReadOnlySpan`1 name)\n"
                "   at System.Reflection.AssemblyName.ParseAsAssemblySpec(Char* pAssemblyName, Void* pAssemblySpec)\n")
        shapes = (
            ("run 42465921249", "", self.REAL_STDERR),
            ("run 40208899717", "", head + "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKeyToken=b0ﾰ'\n" + tail),
            ("run 41585926746", self.BANNER, head + "File name: 'System.Collections.Specialized, Version=10.0.0.0, Culture=neutral, PublicKeyﾰ'\n" + tail),
            ("a full 16-digit token", "", head + "File name: 'System.Runtime, Version=10.0.0.0, Culture=neutral, PublicKeyToken=b03f5f7f11d50a3a'\n" + tail),
        )
        for name, stdout, stderr in shapes:
            self.assertTrue(_is_start_crash(subprocess.CompletedProcess([], -6, stdout=stdout, stderr=stderr), 0.9), name)
        for name, stderr in (("17 digits", "PublicKeyToken=b03f5f7f11d50a3ab"), ("non-hex", "PublicKeyToken=zzzz"), ("a suffix", "PublicKeyToken=b0' and more")):
            bad = head + f"File name: 'System.Runtime, Version=10.0.0.0, Culture=neutral, {stderr}" + ("'\n" if "'" not in stderr else "\n") + tail
            self.assertFalse(_is_start_crash(subprocess.CompletedProcess([], -6, stdout="", stderr=bad), 0.9), name)

    def test_the_foreground_helper_re_runs_a_start_fault_once(self):
        calls = []

        def run_script(*results):
            queue = list(results)
            calls.clear()

            def run():
                calls.append(1)
                return queue.pop(0)
            return run

        fault = subprocess.CompletedProcess([], -6, stdout="", stderr=self.REAL_STDERR)
        good = subprocess.CompletedProcess([], 0, stdout="[]", stderr="")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertIs(good, _run_retrying_start_fault(run_script(fault, good), "in-probe.ps1"))
            self.assertEqual(2, len(calls))
            self.assertIn("in-probe.ps1", err.getvalue())
            with self.assertRaises(LintProbeStartFault) as twice:
                _run_retrying_start_fault(run_script(fault, fault), "in-probe.ps1")
            self.assertEqual(2, len(calls), "one re-run, never two")
        self.assertTrue(str(twice.exception).startswith("lint probe start fault: pwsh runtime load failure"), str(twice.exception))
        # guard rows: these come back unchanged after ONE run, for the caller's own check to fail as before
        genuine = (subprocess.CompletedProcess([], 1, stdout="", stderr=self.REAL_STDERR),
                   subprocess.CompletedProcess([], -6, stdout="[1]", stderr=self.REAL_STDERR),
                   subprocess.CompletedProcess([], -6, stdout="", stderr="Segmentation fault"),
                   subprocess.CompletedProcess([], 1, stdout="", stderr="Get-LocalPlaybackPromptFindings : not recognized"))
        for done in genuine:
            self.assertIs(done, _run_retrying_start_fault(run_script(done, good), "in-probe.ps1"))
            self.assertEqual(1, len(calls), done)
        timeout = subprocess.TimeoutExpired(["pwsh"], 120)

        def times_out():
            calls.append(1)
            raise timeout
        calls.clear()
        with self.assertRaises(subprocess.TimeoutExpired):
            _run_retrying_start_fault(times_out, "in-probe.ps1")
        self.assertEqual(1, len(calls), "a timeout is not re-run")

    def test_adversary_a1_the_deadline_is_rechecked_after_the_retry_is_logged(self):
        """Adversary r1 A1: logging the retry takes time; the launch must still be inside the shared deadline (the clock is scripted: the log write costs 1.7 s)."""
        clock = [1000.0]

        class SlowLog(io.StringIO):
            def write(self, text):
                clock[0] += 1.7
                return super().write(text)

        started: list = []
        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", lambda probe, counted=True: started.append(probe.name) or self.Scripted(0, "[1]", "")), \
                mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(SlowLog()):
            with self.assertRaises(AssertionError) as caught:
                _collect_counts(self._fault(), 1, 1000.7)
        self.assertEqual([], started, "the deadline passed while the retry was being logged: no launch")
        self.assertTrue(str(caught.exception).startswith("lint probe start fault: pwsh runtime load failure"), str(caught.exception))
        self.assertIn("no budget", str(caught.exception))

    def test_adversary_a1_pass2_a_re_probe_that_ended_after_the_deadline_is_not_accepted(self):
        """Adversary pass 2 A1: an exited re-probe is drained without a timeout, so its recorded end is what proves it finished inside the shared deadline."""
        counts, message, started, _ = self._collect(self._fault(), [self.Scripted(0, "[1]", "", lasted=30.0)], deadline_in=10.0)
        self.assertIsNone(counts, "a re-probe that ended 20 s after the deadline must not stand")
        self.assertEqual(1, len(started))
        self.assertIn("after the shared deadline", message)
        self.assertIn("The given assembly name was invalid", message, "attempt 1's start fault is still named")
        counts, message, _, _ = self._collect(self._fault(), [self.Scripted(0, "[1]", "", lasted=9.0)], deadline_in=10.0)
        self.assertEqual([1], counts, "a re-probe that ended inside the deadline stands")

    def test_adversary_pass3_a1_a_re_probe_with_no_recorded_end_is_judged_by_the_clock_at_collection(self):
        """Adversary pass 3 A1: with no exit watcher (the thread could not start) an exited re-probe is drained; if it is collected after the deadline it is not accepted."""
        clock = [1000.0]

        class NoWatcher(self.Scripted):
            def __init__(self):
                super().__init__(0, "[1]", "")
                self.ended_at = None

            def communicate(self, timeout=None):
                clock[0] = 1002.0  # drained at 1002 against a deadline of 1001
                return self._streams

        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", lambda probe, counted=True: NoWatcher()), \
                mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(AssertionError) as caught:
                _collect_counts(self._fault(), 1, 1001.0)
        self.assertIn("after the shared deadline", str(caught.exception))
        clock[0] = 1000.0

        class QuickNoWatcher(NoWatcher):
            def __init__(self, drained_at):
                super().__init__()
                self.drained_at = drained_at

            def communicate(self, timeout=None):
                clock[0] = self.drained_at
                return self._streams

        # pass 4 A1 / Dot item 2: with no recorded end there is NO grace on this head (an earlier head allowed 0.5 s). 0.2 s past the deadline is late
        # (rejected); inside it is accepted. This is the shared-deadline check of the background re-probe; the foreground re-run has no such deadline
        # and is bounded per attempt by its own 120 s timeout instead (see _run_retrying_start_fault).
        for drained_at, late in ((1001.2, True), (1000.9, False)):
            clock[0] = 1000.0
            with mock.patch.object(sys.modules[__name__], "_popen_pwsh", lambda probe, counted=True: QuickNoWatcher(drained_at)), \
                    mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
                if late:
                    with self.assertRaises(AssertionError):
                        _collect_counts(self._fault(), 1, 1001.0)
                else:
                    self.assertEqual([1], _collect_counts(self._fault(), 1, 1001.0))

    class RecordingTimer:
        """threading.Timer stand-in: remembers what was scheduled and runs it only when the test says so (a real timer would sleep the real 5 s)."""

        def __init__(self, interval, function, args=None, kwargs=None):
            self.interval, self.function, self.args = interval, function, tuple(args or ())
            self.daemon, self.cancelled = False, False
            type(self).created.append(self)

        def start(self):
            pass

        def cancel(self):
            self.cancelled = True

        def fire(self):
            if not self.cancelled:
                self.function(*self.args)

    @contextlib.contextmanager
    def recording_timers(self):
        recorder = type("Recorder", (self.RecordingTimer,), {"created": []})
        with mock.patch.object(threading, "Timer", recorder):
            yield recorder.created

    def test_adversary_pass3_a2_the_start_time_is_taken_before_the_process_is_created(self):
        """Adversary pass 3 A2: a parent stalled inside Popen() must not shrink the child's measured life; the lifetime runs from BEFORE the launch."""
        clock = [1000.0]

        class StalledPopen:
            def __init__(self, *args, **kwargs):
                clock[0] += 6.0  # the parent was descheduled for 6 s while the child ran and died
                self.returncode = -6

            def wait(self, timeout=None):
                return self.returncode

        with mock.patch.object(subprocess, "Popen", StalledPopen), mock.patch.object(time, "monotonic", lambda: clock[0]), self.recording_timers() as timers:
            proc = _popen_pwsh(Path("stalled-probe.ps1"), counted=False)
            proc.exit_watch.join(5)
            lasted = _probe_lasted(proc)
        self.assertEqual(1000.0, proc.started_at, "the start is taken BEFORE Popen() runs, so the 6 s stall is not cut off the front of the child's life")
        self.assertEqual([(LINT_PROBE_START_WINDOW_SEC, 1006.0 + LINT_PROBE_START_WINDOW_SEC)], [(t.interval, t.args[1]) for t in timers],
                         "the window is proven from when the process existed (after the stall), never from before it")
        # r4 (sol r3 blocker) supersedes the pass-3 A2 expectation of 6.0: that figure was the watcher's own observation time, and the same figure is what a
        # watcher woken late reports for a child that died at 0.9 s. Nothing proved this child outlived the window, so its life is unproven, which is not long,
        # and the one recognized start-fault retry stays available.
        self.assertLess(lasted, LINT_PROBE_START_WINDOW_SEC)
        self.assertTrue(_is_start_crash(subprocess.CompletedProcess([], -6, stdout="", stderr=self.REAL_STDERR), lasted))

    class ScheduledPopen:
        """r4: a pwsh child on a scripted clock (the list `clock`, patched in as time.monotonic). It started at clock 1000.0 and ends at `exit_at`; its exit
        watcher is only scheduled again at `wake_at` (never before `exit_at`), when its unbounded wait returns. `poll_blind` is POSIX's reaping lock held by the
        collector: Popen.poll() answers None whatever the child did, and the returncode attribute stays None until that collector has finished (the reaper
        has the child's status but has not recorded it yet). r5: `reaped_at` is when the child was reaped and Popen.returncode recorded (default `exit_at`);
        `recycled` is a NEW child of the same parent that has taken over the original's PID, so a peek of that PID answers "running"."""

        clock = [1000.0]
        exit_at = 1000.9
        wake_at = 1006.0
        begin_at = None  # the clock when Popen() returns: a parent stalled inside the launch
        poll_blind = False
        recycled = False
        reaped_at = None
        pid = 4242

        def __init__(self, argv, **kwargs):
            self.args = argv
            self.stdout = self.stderr = self.stdin = None
            self.collected = False
            if self.begin_at is not None:
                self.clock[0] = self.begin_at

        @property
        def returncode(self):  # None while the child runs, as Popen's is until somebody reaps AND records it
            if self.poll_blind and not self.collected:
                return None
            reaped = self.exit_at if self.reaped_at is None else self.reaped_at
            return -6 if self.clock[0] >= reaped else None

        gate = None  # r6 (Dot E1): when set, the exit watcher is held here until the scheduler releases it, so events happen in the order the scripted clock says

        waited = False  # r6 pass 14 A1: set when somebody REAPS the child through Popen.wait() (the watcher must not, where the handle could not be opened)

        def wait(self, timeout=None):
            self.waited = True
            if self.gate is not None:
                self.gate.wait(30)
            self.clock[0] = max(self.clock[0], self.wake_at)
            return -6

        def poll(self):
            return None if self.poll_blind else self.returncode

        def kill(self):
            pass

        def communicate(self, timeout=None):
            self.clock[0] = max(self.clock[0], self.exit_at)  # collecting waits for the child to end
            self.collected = True
            return "", CollectCountsRuntimeLoadFaultTests.REAL_STDERR

    def _scheduled_child(self, exit_at: float, wake_at: float, timer_at: "float | None" = None, begin_at: "float | None" = None, poll_blind: bool = False,
                         reaped: bool = False, recycled: bool = False, reaped_at: "float | None" = None, pidfd: bool = False, pidfd_error: "OSError | None" = None):
        """_popen_pwsh over a ScheduledPopen on a scripted clock. The exit watcher runs (observing the exit at `wake_at`), then the window timer is fired at
        `timer_at` (default: the instant it is due, 5 s after the process existed), the clock being the one the child sees. `reaped`: the collector has already
        reaped the child, so the non-reaping peek (waitid) reports ChildProcessError. r6 (Dot E1): the two events happen in the order of their scripted times --
        the timer fires first whenever it is due before the watcher wakes (the watcher is held until then, and only the watcher closes the handle), and the clock
        is never rewound under a watcher that already ran. `pidfd_error`: the REAL _open_pidfd runs against a pidfd_open() that raises this error (the child
        counts as a genuine Popen for it). Returns (the watched child, the clock list)."""
        clock = [1000.0]
        child = type("Scheduled", (self.ScheduledPopen,), {"clock": clock, "exit_at": exit_at, "wake_at": wake_at, "begin_at": begin_at, "poll_blind": poll_blind,
                                                                  "recycled": recycled, "reaped_at": reaped_at, "gate": threading.Event()})

        def waitid(idtype, pid, options):
            if not options & 1:  # no WNOHANG: the exit watcher blocking until the child ends, without reaping it (r6 pass 14 A1)
                child.gate.wait(30)
                clock[0] = max(clock[0], wake_at)
                return object()
            if recycled or clock[0] < exit_at:  # r5: a recycled PID names a NEW running child of the same parent, whatever became of the original
                return None
            if reaped:
                raise ChildProcessError(10, "No child processes")
            return object()  # an exited, not yet reaped child

        class FakePidfd:
            """r5 pass 11 A1: the pidfd of the ORIGINAL child on the scripted clock -- it reports that one process's exit whatever was or was not recorded."""

            opened = True

            def __init__(self):
                self.closed = False

            def running(self):  # r6 (Dot E1): a closed real handle answers False, whenever it is asked
                return not self.closed and clock[0] < exit_at

            def wait_exited(self):  # r7 (R6-W1): the exit watcher blocks on the pidfd (never the PID) until the scheduler releases it
                child.gate.wait(30)
                clock[0] = max(clock[0], wake_at)

            def kill(self):
                return not self.closed

            def close(self):
                self.closed = True

        # on every platform the peek is the scripted one: a Windows host has no os.waitid, a POSIX host would ask the kernel about pid 4242
        open_pidfd = _open_pidfd if pidfd_error is not None else (lambda proc: FakePidfd() if pidfd else None)
        with mock.patch.object(subprocess, "Popen", child), mock.patch.object(time, "monotonic", lambda: clock[0]), self.recording_timers() as timers, \
                mock.patch.object(sys.modules[__name__], "_open_pidfd", open_pidfd), \
                mock.patch.object(sys.modules[__name__], "_REAL_POPEN", child if pidfd_error is not None else subprocess.Popen), \
                (mock.patch.object(os, "pidfd_open", mock.Mock(side_effect=pidfd_error), create=True) if pidfd_error is not None else contextlib.nullcontext()), \
                mock.patch.multiple(os, create=True, waitid=waitid, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x1000000):
            proc = _popen_pwsh(Path("r4-clock-probe.ps1"), counted=False)
            self.assertEqual(1, len(timers), "one window timer per child")
            fire_at = timer_at if timer_at is not None else timers[0].args[1]
            if fire_at >= wake_at:  # the watcher wakes first, and the clock stays where the watcher left it when the timer then runs
                child.gate.set()
                proc.exit_watch.join(30)
                self.assertFalse(proc.exit_watch.is_alive(), "the scripted watcher has finished")
                clock[0] = fire_at
                timers[0].fire()
                proc.closed_after_timer = getattr(proc.pid_handle, "closed", None)
            else:  # the timer is due first: it looks while the watcher is still blocked in wait(), then the watcher wakes
                clock[0] = max(clock[0], fire_at)
                timers[0].fire()
                proc.closed_after_timer = getattr(proc.pid_handle, "closed", None)  # r6: the watcher has not run, so nothing may have closed the handle yet
                child.gate.set()
                proc.exit_watch.join(30)
                self.assertFalse(proc.exit_watch.is_alive(), "the scripted watcher has finished")
            self.assertEqual(max(wake_at, begin_at or 0.0), proc.ended_at, "the exit is observed when the watcher is next scheduled")
            clock[0] = max(clock[0], proc.ended_at)
        return proc, clock

    def _late_watcher_case(self, collect, **child) -> None:
        """r4 (sol r3 blocker): the child starts at 1000, dies of the recorded fault at 1000.9 and its watcher is only scheduled again at 1006. `collect(proc,
        relaunched, good)` runs one of the two consumers over it with a shared deadline of 1600; the recorded fault must still be recovered with ONE re-run.
        `child` overrides the schedule (see _scheduled_child)."""
        proc, clock = self._scheduled_child(**({"exit_at": 1000.9, "wake_at": 1006.0} | child))
        relaunched: list = []
        with mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
            good = self.Scripted(0, "[1]", "")  # built on the scripted clock, so its recorded end is comparable with the deadline
            collect(proc, relaunched, good)
        self.assertEqual(["r4-clock-probe.ps1"], relaunched, "exactly one re-run, of the same probe file")

    def _recovers_through_collect_counts(self, proc, relaunched, good) -> None:
        def fake_popen(probe, counted=True):
            relaunched.append(probe.name)
            return good
        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", fake_popen):
            self.assertEqual([1], _collect_counts(proc, 1, 1600.0))

    def _recovers_through_the_communicate_helper(self, proc, relaunched, good) -> None:
        stood, out, _ = _communicate_retrying_start_fault(proc, deadline=1600.0, popen=lambda path: relaunched.append(path.name) or good)
        self.assertIs(good, stood)
        self.assertEqual("[1]", out)

    def test_r4_sol_r3_a_late_watcher_does_not_turn_an_early_start_fault_into_a_lint_failure_in_collect_counts(self):
        self._late_watcher_case(self._recovers_through_collect_counts)

    def test_r4_sol_r3_a_late_watcher_does_not_turn_an_early_start_fault_into_a_lost_re_launch_in_the_communicate_helper(self):
        self._late_watcher_case(self._recovers_through_the_communicate_helper)

    def test_r4_adversary_pass9_a1_a_watcher_that_wakes_a_few_hundredths_late_does_not_make_a_4_99_s_death_a_5_02_s_one(self):
        """Pass 9 A1: exit at 1004.99 (inside the window), watcher scheduled at 1005.02. The timer, due at 1005.0, finds it already dead: no proof."""
        for who in (self._recovers_through_collect_counts, self._recovers_through_the_communicate_helper):
            with self.subTest(who.__name__):
                self._late_watcher_case(who, exit_at=1004.99, wake_at=1005.02)

    def test_r4_adversary_pass9_a2_a_peek_that_does_not_need_the_reaping_lock_decides_whether_the_child_was_running(self):
        """Pass 9 A2 (POSIX): the collector reaped the child at 1000.9 and sits on Popen's reaping lock, so Popen.poll() answers None (still running) at 1005 --
        the very instant the window timer is due. The non-reaping peek (waitid) says ChildProcessError, i.e. not running, and no proof of life is recorded."""
        for who in (self._recovers_through_collect_counts, self._recovers_through_the_communicate_helper):
            with self.subTest(who.__name__):
                self._late_watcher_case(who, exit_at=1000.9, wake_at=1006.3, poll_blind=True, reaped=True)

    def test_r5_adversary_a1_a_recycled_pid_cannot_give_a_dead_original_child_a_proof_of_life(self):
        """r5 adversary A1 (introduced, major): the original child (PID 4242) dies at 1000.9 and is reaped at once, its watcher pausing until 1006 before it
        records the end. A NEW child of the same parent has taken PID 4242, so a bare-PID peek at 1005 (the original's window timer) answers "running". The
        proof is bound to the ORIGINAL Popen (its own returncode says it was reaped), so the dead original gets none and keeps its one recognized-fault re-run."""
        for who in (self._recovers_through_collect_counts, self._recovers_through_the_communicate_helper):
            with self.subTest(who.__name__):
                self._late_watcher_case(who, exit_at=1000.9, wake_at=1006.0, recycled=True)

    def test_r5_adversary_a1_the_proof_is_bound_to_the_child_whatever_the_watchers_timing(self):
        """The same recycled PID, over the schedules the r4 table covers: no death inside the window ever reads as a long life; a child that really outlived the
        window (it is still running, unreaped, when the timer looks) still gets its proof, recycled PID or not."""
        for label, schedule, outlived in (
                ("died at 1000.9, watcher woke at 1006, PID recycled", dict(exit_at=1000.9, wake_at=1006.0, recycled=True), False),
                ("died at 1000.9, watcher woke at 1030, PID recycled", dict(exit_at=1000.9, wake_at=1030.0, recycled=True), False),
                ("died at 1004.99, watcher on time, PID recycled", dict(exit_at=1004.99, wake_at=1004.99, recycled=True), False),
                ("died at 1000.9, reaped at 1001 by the collector, PID recycled", dict(exit_at=1000.9, wake_at=1006.0, reaped_at=1001.0, recycled=True), False),
                ("died at 1006 (provably outlived the window), PID recycled after", dict(exit_at=1006.0, wake_at=1006.0, recycled=True), True)):
            with self.subTest(label):
                proc, _ = self._scheduled_child(**schedule)
                known = _probe_lasted(proc)
                self.assertEqual(outlived, proc.window_proof is True)
                self.assertEqual(outlived, known >= LINT_PROBE_START_WINDOW_SEC, f"known life {known:.3f} s")

    def test_r5_pass11_a1_a_reaper_that_has_not_recorded_the_status_yet_cannot_let_a_recycled_pid_prove_a_dead_child_alive(self):
        """Pass 11 A1: the original dies at 1000.9, is REAPED, but the reaper is descheduled before Popen records returncode (it stays None -- `poll_blind` models that
        until the collector finishes). A new child has taken PID 4242, so the peek at 1005 says "running" and no returncode contradicts it. The pidfd taken at launch
        names the original process and says it exited, so neither consumer loses its one re-run."""
        for who in (self._recovers_through_collect_counts, self._recovers_through_the_communicate_helper):
            with self.subTest(who.__name__):
                self._late_watcher_case(who, exit_at=1000.9, wake_at=1006.0, poll_blind=True, recycled=True, pidfd=True)

    def test_r5_pass11_a1_the_pidfd_proof_follows_the_original_process_whatever_the_watchers_timing(self):
        for label, schedule, outlived in (
                ("died at 1000.9, status unrecorded, PID recycled, watcher woke at 1006", dict(exit_at=1000.9, wake_at=1006.0, poll_blind=True, recycled=True), False),
                ("died at 1004.99, status unrecorded, PID recycled, watcher on time", dict(exit_at=1004.99, wake_at=1004.99, poll_blind=True, recycled=True), False),
                ("died at 1006 (outlived the window), PID recycled after", dict(exit_at=1006.0, wake_at=1006.0, poll_blind=True, recycled=True), True),
                ("died at 1005.01, watcher woke at 1030", dict(exit_at=1005.01, wake_at=1030.0, recycled=True), True)):
            with self.subTest(label):
                proc, _ = self._scheduled_child(pidfd=True, **schedule)
                known = _probe_lasted(proc)
                self.assertEqual(outlived, proc.window_proof is True)
                self.assertEqual(outlived, known >= LINT_PROBE_START_WINDOW_SEC, f"known life {known:.3f} s")
                self.assertTrue(proc.pid_handle.closed, "the descriptor is released once the proof is decided")

    def test_r5_pass12_a2_an_interrupt_while_the_watchers_are_being_set_up_does_not_strand_the_child(self):
        """Pass 12 A2: Popen() succeeded, the caller does not own the child yet, and KeyboardInterrupt (not an Exception) arrives while the clock is being set up.
        The child must be killed, its descriptor released, and the interrupt must still propagate -- from both the background and the foreground entry points."""
        killed: list = []
        child = type("Live", (self.ScheduledPopen,), {"kill": lambda self: killed.append(self.pid), "exit_at": 9e9, "wake_at": 9e9})

        class InterruptedTimer:
            def __init__(self, *args, **kwargs):
                raise KeyboardInterrupt

        for label, start in (("background", lambda: _popen_pwsh(Path("r5-probe.ps1"), counted=False)),
                             ("foreground", lambda: _run_pwsh_witnessed(Path("r5-probe.ps1"), 120))):
            killed.clear()
            child.clock[0] = 1000.0  # collecting the first child's corpse ran the shared scripted clock forward
            handle = self.FakeHandle(killed)  # r6, changed on purpose: the unowned child is signalled through its handle ("pidfd"), then the handle is released
            with self.subTest(label), mock.patch.object(subprocess, "Popen", child), mock.patch.object(threading, "Timer", InterruptedTimer), \
                    mock.patch.object(sys.modules[__name__], "_open_pidfd", lambda proc: handle):
                with self.assertRaises(KeyboardInterrupt):
                    start()
                self.assertEqual(["pidfd"], killed, "the unowned child was killed through its handle, and not by PID number")
                self.assertTrue(handle.closed, "and the descriptor was released afterwards")

    class FakeHandle:
        """r6: a duck-typed _PidHandle that records what is done through it. `kill()` answers True when it delivered a verdict (signalled, or found the child gone)."""

        def __init__(self, signalled: list, closed: bool = False):
            self.signalled, self.closed = signalled, closed

        def kill(self):
            if self.closed:
                return False
            self.signalled.append("pidfd")
            return True

        def running(self):
            return not self.closed

        def close(self):
            self.closed = True

    def _unrecorded_reap_child(self, bare: list):
        """r6: a Popen whose child the watcher has REAPED but whose status it has not recorded yet (`poll()` says None), and whose PID may already belong to someone else.
        A bare `kill()` -- Popen's signal by number -- is recorded in `bare`."""
        return type("Reaped", (self.ScheduledPopen,), {"clock": [1000.0], "exit_at": 1000.9, "wake_at": 1006.0, "poll_blind": True, "recycled": True,
                                                         "kill": lambda self: bare.append(self.pid)})(["pwsh"])

    def test_r6_a1_kill_signals_the_original_child_through_its_handle_never_a_pid_that_may_be_recycled(self):
        """r6 A1 (adversary pass 13, sol r5 blocker): _kill() asked Popen.poll() and then Popen.kill(), which signals a NUMBER. Between the watcher's waitpid() returning
        and its recording returncode, poll() still says None and the number may belong to another process. The signal goes through the pidfd taken at launch, which names
        the original child only; no number is ever signalled while that handle is open."""
        bare: list = []
        signalled: list = []
        proc = self._unrecorded_reap_child(bare)
        proc.pid_handle = self.FakeHandle(signalled)
        _kill(proc)
        self.assertEqual(["pidfd"], signalled)
        self.assertEqual([], bare, "no signal by PID number while the child's handle is open")

    def test_r6_a1_the_pid_handle_signals_the_one_process_it_names_and_reports_when_it_cannot(self):
        sent: list = []

        def gone(fd):
            raise ProcessLookupError(3, "No such process")

        def denied(fd):
            raise PermissionError(1, "Operation not permitted")  # r6 pass 14 A2

        with mock.patch.object(sys.modules[__name__], "_pidfd_send_kill", sent.append), mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None):
            handle = _PidHandle(77)
            self.assertTrue(handle.kill())
            self.assertEqual([77], sent)
            with mock.patch.object(sys.modules[__name__], "_pidfd_send_kill", gone):
                self.assertTrue(handle.kill(), "ESRCH: the child already exited -- a verdict, with no signal and no error")
            with mock.patch.object(sys.modules[__name__], "_pidfd_send_kill", denied):
                self.assertFalse(handle.kill(), "a refused signal settles nothing (the child may be alive): the caller falls back to Popen's own poll()/kill()")
            handle.close()
            self.assertFalse(handle.kill(), "a closed handle cannot signal, and says so (the caller decides)")
            self.assertEqual([77], sent)

    def test_r6_a1_a_live_child_is_still_cleaned_up_when_its_handle_is_already_closed_or_there_is_none(self):
        """A closed handle (or none: Windows, or no pidfd) must not leave a LIVE child running; a recorded exit must never be signalled."""
        for label, handle in (("closed handle", self.FakeHandle([], closed=True)), ("no handle", None)):
            bare: list = []
            live = type("Live", (self.ScheduledPopen,), {"clock": [1000.0], "exit_at": 9e9, "wake_at": 9e9, "kill": lambda self: bare.append(self.pid)})(["pwsh"])
            live.pid_handle = handle
            with self.subTest(label + ", child running"):
                _kill(live)
                self.assertEqual([4242], bare, "the live child is killed")
            dead = type("Dead", (self.ScheduledPopen,), {"clock": [1000.0], "exit_at": 900.0, "wake_at": 900.0, "kill": lambda self: bare.append(self.pid)})(["pwsh"])
            dead.pid_handle = handle
            bare.clear()
            with self.subTest(label + ", exit recorded"):
                _kill(dead)
                self.assertEqual([], bare, "a recorded exit is never signalled")

    def test_r6_pass14_a2_a_refused_pidfd_signal_still_gets_the_child_killed_by_the_ordinary_path(self):
        """Pass 14 A2: pidfd_send_signal raised PermissionError, the handle said 'settled', and _kill returned with the child alive (its communicate then timed out
        and was swallowed). A refusal now falls through to Popen.poll()/kill()."""
        bare: list = []
        live = type("Live", (self.ScheduledPopen,), {"clock": [1000.0], "exit_at": 9e9, "wake_at": 9e9, "kill": lambda self: bare.append(self.pid)})(["pwsh"])
        denied = mock.Mock(side_effect=PermissionError(1, "Operation not permitted"))
        with mock.patch.object(sys.modules[__name__], "_pidfd_send_kill", denied), mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None):
            live.pid_handle = _PidHandle(77)
            _kill(live)
            live.pid_handle.close()  # inside the seam: a dropped handle would otherwise os.close(77) for real
        self.assertEqual(1, denied.call_count)
        self.assertEqual([4242], bare, "the live child was killed after the refusal")

    def test_r6_pass14_a4_an_interrupt_after_the_descriptor_is_handed_over_closes_it_exactly_once(self):
        """Pass 14 A4 / pass 15 A2: pidfd_open returned 77 and KeyboardInterrupt arrived right after the handle took it. The handle is the ONE owner from then on, so
        the descriptor is closed once (by the handle, when it is dropped) and never twice -- a second close could release a descriptor another thread has since
        been given under the same number."""
        closed: list = []
        adopt = getattr(_PidHandle, "adopt", None)

        def interrupted(self, fd):
            adopt(self, fd) if adopt is not None else setattr(self, "_fd", fd)
            raise KeyboardInterrupt

        real_like = mock.Mock(spec=subprocess.Popen, pid=4242)
        with mock.patch.object(os, "pidfd_open", lambda pid: 4091, create=True), mock.patch.object(_PidHandle, "adopt", interrupted, create=True), \
                mock.patch.object(sys.modules[__name__], "_close_pidfd", closed.append):
            with self.assertRaises(KeyboardInterrupt) as raised:
                _open_pidfd(real_like)
            raised.exception.__traceback__ = None  # the frames hold the handle
            del raised
            gc.collect()
        self.assertEqual([4091], closed, "closed exactly once")

    def test_r6_pass14_a1_the_exit_watcher_never_reaps_so_a_signal_by_pid_number_cannot_reach_a_recycled_pid(self):
        """Pass 14 A1 / pass 15 A1: every fall-back to a signal by PID number (no handle: Windows-like or no pidfd; an unopened handle; a refused or unimplemented
        pidfd_send_signal) is safe exactly as long as nobody but the owner reaps the child, because an exited, unreaped child is a zombie that keeps its PID. Where
        the platform has waitid the exit watcher observes the exit with a WNOWAIT waitid and never calls Popen.wait(); the lifetime evidence is the same."""
        for label, kwargs in (("unopened handle (EMFILE)", dict(pidfd_error=OSError(24, "Too many open files"))), ("usable pidfd", dict(pidfd=True)), ("no pidfd", dict())):
            with self.subTest(label):
                proc, _ = self._scheduled_child(exit_at=1000.9, wake_at=1006.0, poll_blind=True, recycled=True, **kwargs)
                self.assertFalse(proc.waited, "the watcher did not reap the child")
                self.assertEqual(1006.0, proc.ended_at, "and still noted when it saw the exit")
                if kwargs:  # with no pidfd at all the proof is the documented residual (pass 12 A1), unchanged by this round
                    self.assertNotEqual(True, proc.window_proof)

    class PidTable:
        """r7 (R6-W1): a PID-reuse-capable fake os.waitid. PID 4242 was the ORIGINAL child, which exited at 1000.9 and whose exit Popen has RECORDED (returncode set);
        the kernel has since handed 4242 to a DIFFERENT live child of the same parent, which exits at 1030. A blocking waitid on the bare PID therefore waits for
        that other child and reports ITS exit (the clock moves to 1030). Every call is recorded in `calls` as (idtype, id, options)."""

        P_PID, P_PIDFD, WEXITED, WNOHANG, WNOWAIT = 1, 3, 4, 1, 0x1000000

        def __init__(self, clock: list, recycled_exit_at: float = 1030.0):
            self.clock, self.recycled_exit_at, self.calls = clock, recycled_exit_at, []

        def waitid(self, idtype, ident, options):
            self.calls.append((idtype, ident, options))
            if idtype == self.P_PID and ident == 4242:
                self.clock[0] = max(self.clock[0], self.recycled_exit_at)  # the recycled child, not the original, is what this wait observes
                return object()
            return object()

        def patch(self):
            return mock.patch.multiple(os, create=True, waitid=self.waitid, P_PID=self.P_PID, P_PIDFD=self.P_PIDFD, WEXITED=self.WEXITED, WNOHANG=self.WNOHANG,
                                       WNOWAIT=self.WNOWAIT)

    def _recorded_exit_child(self, clock: list, handle=None):
        """r7: a Popen-like child whose exit is already RECORDED (returncode -6). Like Popen.wait(), wait() then answers from the record without touching the clock."""
        proc = mock.Mock(pid=4242, returncode=-6, pid_handle=handle, started_at=1000.0, window_timer=None, ended_at=None)
        proc.wait.side_effect = lambda timeout=None: -6
        return proc

    def test_r7_w1_a_recorded_exit_is_never_waited_for_again(self):
        """R6-W1 control (i): once the original child's exit is recorded (returncode set), the exit observer issues NO waitid at all -- neither on the PID (which
        may belong to another child by now) nor on a pidfd -- and Popen.wait() answers from the record."""
        for label, handle in (("no pidfd", None), ("pidfd held", _PidHandle(77))):
            with self.subTest(label), mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None), \
                    mock.patch.object(sys.modules[__name__], "_dup_pidfd", lambda fd: 91, create=True):
                clock = [1001.0]
                table = self.PidTable(clock)
                proc = self._recorded_exit_child(clock, handle)
                with table.patch(), mock.patch.object(time, "monotonic", lambda: clock[0]):
                    self.assertFalse(_wait_without_reaping(proc), "recorded: the caller's Popen.wait() answers from the record")
                    self.assertEqual([], table.calls, "no waitid once the exit is recorded")
                if handle is not None:
                    handle.close()  # inside the seam: a dropped handle would otherwise os.close(77) for real

    def test_r7_w1_a_recycled_live_child_under_the_same_pid_is_never_credited_with_the_originals_exit(self):
        """R6-W1 control (ii): the original exited and was recorded at 1000.9; PID 4242 now names a different LIVE child that exits at 1030. The exit watcher must not
        wait on that PID: its observation (ended_at) stays the moment it ran (1001), the window timer is still cancelled on time, and the handle is released at once."""
        for label, handle in (("no pidfd", None), ("pidfd held", _PidHandle(77))):
            with self.subTest(label), mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None), \
                    mock.patch.object(sys.modules[__name__], "_dup_pidfd", lambda fd: 91, create=True):
                clock = [1001.0]
                table = self.PidTable(clock)
                proc = self._recorded_exit_child(clock, handle)
                timer = mock.Mock(interval=LINT_PROBE_START_WINDOW_SEC)
                proc.window_timer = timer
                with table.patch(), mock.patch.object(time, "monotonic", lambda: clock[0]):
                    _note_exit(proc)
                self.assertEqual([], [call for call in table.calls if call[1] == 4242], "the recycled PID was never waited on")
                self.assertEqual(1001.0, proc.ended_at, "the original's exit is not credited with the recycled child's exit time (1030)")
                timer.cancel.assert_called_once_with()
                if handle is not None:
                    self.assertFalse(handle.running(), "the handle was released when the exit was noted, not when the recycled child ended")

    def test_r7_w1_a_held_pidfd_is_waited_on_never_the_bare_pid_and_never_reaped(self):
        """R6-W1 control (iii): where a pidfd is held the observer waits on it (a private duplicate, so a concurrent close cannot hand the number to another file),
        with WEXITED | WNOWAIT (it never reaps) and no WNOHANG; the bare PID is never asked. The duplicate is closed, the handle itself stays open."""
        closed: list = []
        with mock.patch.object(sys.modules[__name__], "_close_pidfd", closed.append), \
                mock.patch.object(sys.modules[__name__], "_dup_pidfd", lambda fd: 91 if fd == 77 else -1, create=True):
            clock = [1001.0]
            table = self.PidTable(clock)
            handle = _PidHandle(77)
            proc = mock.Mock(pid=4242, returncode=None, pid_handle=handle)
            with table.patch():
                self.assertTrue(_wait_without_reaping(proc))
            self.assertEqual([(table.P_PIDFD, 91, table.WEXITED | table.WNOWAIT)], table.calls, "P_PIDFD on the duplicate, WNOWAIT, blocking")
            self.assertEqual([91], closed, "the duplicate is closed; the handle's own descriptor is not")
            proc.wait.assert_not_called()
            handle.close()
            self.assertEqual([91, 77], closed)

    def test_r7_w1_the_pidfd_wait_fallbacks_never_use_the_pid_and_never_reap(self):
        """The pidfd forms that cannot block in waitid(P_PIDFD) -- the kernel lacks it (Linux 5.3: EINVAL), the duplicate cannot be made (EMFILE), the handle is already
        closed -- watch the pidfd by polling instead; a pidfd whose process was already reaped (ECHILD) is an exit seen now. None of them asks the PID or calls
        Popen.wait()."""
        cases = (
            ("waitid(P_PIDFD) unsupported", dict(waitid_error=OSError(22, "Invalid argument")), [False, True]),
            ("dup fails", dict(dup_error=OSError(24, "Too many open files")), [False, False, True]),
            ("already reaped (ECHILD)", dict(waitid_error=ChildProcessError(10, "No child processes")), []),
            ("handle already closed", dict(closed=True), []))
        for label, case, exits in cases:
            with self.subTest(label):
                polled = list(exits)
                table_calls: list = []

                def waitid(idtype, ident, options, error=case.get("waitid_error")):
                    table_calls.append((idtype, ident, options))
                    raise error

                def dup(fd, error=case.get("dup_error")):
                    if error is not None:
                        raise error
                    return 91

                with mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None), \
                        mock.patch.object(sys.modules[__name__], "_dup_pidfd", dup, create=True), \
                        mock.patch.object(sys.modules[__name__], "_pidfd_exited", lambda fd: polled.pop(0) if polled else True), \
                        mock.patch.object(time, "sleep", lambda s: None), \
                        mock.patch.multiple(os, create=True, waitid=waitid, P_PID=1, P_PIDFD=3, WEXITED=4, WNOHANG=1, WNOWAIT=0x1000000):
                    handle = _PidHandle(77)
                    if case.get("closed"):
                        handle.close()
                    proc = mock.Mock(pid=4242, returncode=None, pid_handle=handle)
                    self.assertTrue(_wait_without_reaping(proc), "the exit is observed through the pidfd")
                    handle.close()
                self.assertEqual([], [call for call in table_calls if call[0] != 3], "never the bare PID")
                self.assertEqual([], polled, "polled until the pidfd said the process exited")
                proc.wait.assert_not_called()

    def test_r7_w1_without_a_pidfd_the_documented_bare_pid_fallback_still_never_reaps(self):
        """No pidfd held (none on this platform, or pidfd_open failed: an unopened handle): the bare-PID WNOWAIT wait is the documented fallback, taken only while
        the exit is unrecorded; ECHILD (already reaped) is an exit seen now, never a reason to call Popen.wait()."""
        for label, handle in (("no handle", None), ("unopened handle", _PidHandle())):
            with self.subTest(label):
                clock = [1001.0]
                table = self.PidTable(clock, recycled_exit_at=1001.0)
                proc = mock.Mock(pid=4242, returncode=None, pid_handle=handle)
                with table.patch():
                    self.assertTrue(_wait_without_reaping(proc))
                    self.assertEqual([(1, 4242, 4 | 0x1000000)], table.calls)
                    with mock.patch.object(os, "waitid", mock.Mock(side_effect=ChildProcessError(10, "No child processes"))):
                        self.assertTrue(_wait_without_reaping(proc), "already reaped: seen now")
                proc.wait.assert_not_called()

    def test_r6_pass15_a1_a_pidfd_signal_the_kernel_does_not_implement_falls_through_to_the_ordinary_kill(self):
        bare: list = []
        live = type("Live", (self.ScheduledPopen,), {"clock": [1000.0], "exit_at": 9e9, "wake_at": 9e9, "kill": lambda self: bare.append(self.pid)})(["pwsh"])
        with mock.patch.object(sys.modules[__name__], "_pidfd_send_kill", mock.Mock(side_effect=OSError(38, "Function not implemented"))), \
                mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None):
            live.pid_handle = _PidHandle(77)
            _kill(live)
            live.pid_handle.close()  # inside the seam: a dropped handle would otherwise os.close(77) for real
        self.assertEqual([4242], bare)

    def test_r6_a1_the_window_timer_does_not_close_the_handle_a_live_child_is_cleaned_up_through(self):
        """The timer decides the proof and nothing else: the descriptor stays open for the life of the child (only the watcher closes it, after the exit), so a
        cleanup after the window still signals the original child."""
        handle = self.FakeHandle([])
        proc = mock.Mock(pid=4242, returncode=None, pid_handle=handle, window_proof=None)
        with mock.patch.object(time, "monotonic", lambda: 1010.0):
            _witness_window(proc, 1005.0)
        self.assertTrue(proc.window_proof, "a child still running at the end of the window is proven")
        self.assertFalse(handle.closed, "the timer does not close the handle")

    def test_r6_e1_the_scheduler_orders_the_timer_and_the_watcher_by_their_scripted_times(self):
        """Dot E1: the timer is not fired under a watcher that already ran (clock rewound) and the handle is closed only by the watcher, after the exit."""
        for label, schedule, timer_first in (
                ("timer due at 1005, watcher wakes at 1006", dict(exit_at=1000.9, wake_at=1006.0), True),
                ("watcher wakes at 1004.99, timer ran at 1030", dict(exit_at=1004.99, wake_at=1004.99, timer_at=1030.0), False)):
            with self.subTest(label):
                proc, _ = self._scheduled_child(pidfd=True, **schedule)
                self.assertIs(not timer_first, proc.closed_after_timer, "the handle is open when the timer looks only if the watcher has not run yet")
                self.assertTrue(proc.pid_handle.closed, "the watcher closed it after the exit")
                self.assertNotEqual(True, proc.window_proof, "an early death is never proven long, whichever event came first")

    def test_r6_sol_r5_a_pidfd_open_that_fails_on_a_supported_kernel_never_proves_a_dead_child_alive(self):
        """sol r5 blocker (pass 12 A1, supported-platform form): pidfd_open() itself raised (EMFILE) on Linux, so the old code fell back to the returncode/peek logic,
        which a PID recycled during an unrecorded reap defeats -- the early death got a proof of life, a 6 s lifetime and no re-run. A failed open now leaves a handle
        that answers 'not running' (an unknown life, never a long one), so both consumers keep their one re-run."""
        for error in (OSError(24, "Too many open files"), OSError(12, "Cannot allocate memory")):
            for who in (self._recovers_through_collect_counts, self._recovers_through_the_communicate_helper):
                with self.subTest(f"{error.strerror}, {who.__name__}"):
                    self._late_watcher_case(who, exit_at=1000.9, wake_at=1006.0, poll_blind=True, recycled=True, pidfd_error=error)

    def test_r6_sol_r5_a_failed_pidfd_open_gives_no_proof_even_to_a_child_that_outlived_the_window(self):
        """The cost, stated: where the open failed, a long life cannot be PROVEN either, so a recognized start-fault signature may get its one extra attempt
        (the safe direction, see _is_start_crash). The window proof stays unset and nothing raises."""
        proc, _ = self._scheduled_child(exit_at=1030.0, wake_at=1030.0, poll_blind=True, recycled=True, pidfd_error=OSError(24, "Too many open files"))
        self.assertNotEqual(True, proc.window_proof)

    def test_r5_pass11_a1_the_pid_handle_reads_one_process_and_is_closed_exactly_once(self):
        exited = [False]
        closed: list = []
        with mock.patch.object(sys.modules[__name__], "_pidfd_exited", lambda fd: exited[0]), \
                mock.patch.object(sys.modules[__name__], "_close_pidfd", closed.append):
            handle = _PidHandle(77)
            self.assertTrue(handle.running())
            exited[0] = True
            self.assertFalse(handle.running(), "readable pidfd = the process exited")
            exited[0] = False
            handle.close()
            handle.close()
            self.assertEqual([77], closed, "closed once, however often close() is called")
            self.assertFalse(handle.running(), "a closed handle is never 'running'")
            failing = _PidHandle(78)
            with mock.patch.object(sys.modules[__name__], "_close_pidfd", mock.Mock(side_effect=OSError("bad fd"))):
                failing.close()  # tolerated: the descriptor is advisory

    def test_r5_pass11_a1_a_pidfd_is_opened_only_for_a_real_popen_child(self):
        opened: list = []

        def pidfd_open(pid):
            opened.append(pid)
            return 55

        with mock.patch.object(os, "pidfd_open", pidfd_open, create=True), mock.patch.object(sys.modules[__name__], "_close_pidfd", lambda fd: None):
            real_like = mock.Mock(spec=subprocess.Popen, pid=4242)
            handle = _open_pidfd(real_like)
            self.assertIsInstance(handle, _PidHandle)
            handle.close()
            self.assertEqual([4242], opened)
            self.assertIsNone(_open_pidfd(self.ScheduledPopen(["pwsh"])), "a scripted child is never given a pidfd for its made-up PID")
            self.assertEqual([4242], opened)
            with mock.patch.object(os, "pidfd_open", mock.Mock(side_effect=OSError("ESRCH")), create=True):
                failed = _open_pidfd(real_like)  # r6 (sol r5 blocker), changed on purpose: a failed open on a platform that HAS pidfd_open no longer falls back to a PID
                self.assertIsInstance(failed, _PidHandle, "a failing pidfd_open leaves an unopened handle, not the returncode/peek fallback")
                self.assertFalse(failed.running(), "an unopened handle never proves a life")
                self.assertFalse(failed.kill(), "and cannot signal: the caller decides")
        if hasattr(os, "pidfd_open"):
            return
        self.assertIsNone(_open_pidfd(mock.Mock(spec=subprocess.Popen, pid=4242)), "no pidfd_open on this platform: the fallback stands")

    def test_r5_pass11_a1_a_probe_with_a_handle_asks_the_handle_not_the_pid(self):
        """_child_is_running prefers the handle: a recycled PID (the peek says running) and a blind returncode are both overruled by the handle's answer."""
        handle = mock.Mock(**{"running.return_value": False})
        with mock.patch.multiple(os, create=True, waitid=lambda *a: None, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x1000000):
            self.assertFalse(_child_is_running(mock.Mock(pid=4242, returncode=None, pid_handle=handle)))
            handle.running.return_value = True
            self.assertTrue(_child_is_running(mock.Mock(pid=4242, returncode=None, pid_handle=handle)))
            self.assertEqual(2, handle.running.call_count)

    def test_r5_adversary_a1_the_peek_trusts_popens_own_record_before_and_after_it_looks_at_the_pid(self):
        """The unit under the A1 fix: a recorded return code means the original is gone (its PID names someone else), checked BEFORE the peek and again AFTER
        it, so a reap that lands between the two is not mistaken for a proof of life."""
        def waitid(idtype, pid, options):
            return None  # whatever now has this PID is running

        with mock.patch.multiple(os, create=True, waitid=waitid, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x1000000):
            self.assertTrue(_child_is_running(mock.Mock(pid=4242, pid_handle=None, returncode=None)), "an unreaped child that is running")
            self.assertFalse(_child_is_running(mock.Mock(pid=4242, pid_handle=None, returncode=-6)), "reaped: the PID may belong to a new child")
            self.assertFalse(_child_is_running(mock.Mock(pid=4242, pid_handle=None, returncode=0)))

            reaped_during_the_look = mock.Mock(pid=4242, pid_handle=None, returncode=None)

            def reaping_waitid(idtype, pid, options):
                reaped_during_the_look.returncode = -6  # the reaper records the status while the peek is in flight
                return None

            with mock.patch.object(os, "waitid", reaping_waitid):
                self.assertFalse(_child_is_running(reaped_during_the_look), "a peek that overlapped a reap proves nothing")

    def test_r4_the_peek_reads_a_running_child_as_running_and_an_unreadable_one_as_not(self):
        calls = []
        outcome = [None]

        def waitid(idtype, pid, options):
            calls.append((idtype, pid, options))
            return outcome[0]

        child = mock.Mock(pid=4242, pid_handle=None, returncode=None, **{"poll.return_value": 0})  # r5: a fixture child with no recorded exit (Mock would invent one)
        with mock.patch.multiple(os, create=True, waitid=waitid, P_PID=1, WEXITED=4, WNOHANG=1, WNOWAIT=0x1000000):
            self.assertTrue(_child_is_running(child), "no state change under WNOHANG is a running child -- whatever Popen.poll() says")
            self.assertEqual([(1, 4242, 4 | 1 | 0x1000000)], calls, "WEXITED | WNOHANG | WNOWAIT: the child is not reaped by the look")
            outcome[0] = object()
            self.assertFalse(_child_is_running(child), "an exited, unreaped child")
            with mock.patch.object(os, "waitid", mock.Mock(side_effect=ChildProcessError(10, "reaped"))):
                self.assertFalse(_child_is_running(child), "an already reaped child")
            with mock.patch.object(os, "waitid", mock.Mock(side_effect=OSError("no"))):
                self.assertFalse(_child_is_running(child), "an unreadable child is not taken to be running")
        self.assertTrue(_child_is_running(mock.Mock(pid=None, pid_handle=None, returncode=None, **{"poll.return_value": None})), "without waitid (Windows) poll() decides")
        self.assertFalse(_child_is_running(mock.Mock(pid=None, pid_handle=None, returncode=None, **{"poll.return_value": 0})))

    def test_r4_sol_r3_the_window_is_proven_by_a_witness_not_read_off_the_observation_time(self):
        for label, schedule, outlived in (
                ("exit at 1000.9, watcher woke at 1006", dict(exit_at=1000.9, wake_at=1006.0), False),
                ("exit at 1000.9, watcher woke at 1010", dict(exit_at=1000.9, wake_at=1010.0), False),
                ("exit at 1000.9, watcher on time", dict(exit_at=1000.9, wake_at=1000.9), False),
                ("exit at 1004.9, watcher on time (0.1 s inside the window)", dict(exit_at=1004.9, wake_at=1004.9), False),
                ("exit at 1004.99, watcher woke at 1005.02", dict(exit_at=1004.99, wake_at=1005.02), False),
                ("exit at 1005.01, watcher on time (0.01 s past the window)", dict(exit_at=1005.01, wake_at=1005.01), True),
                ("exit at 1006, watcher on time (a life that provably outlived the window)", dict(exit_at=1006.0, wake_at=1006.0), True),
                ("exit at 1006, watcher woke at 1030", dict(exit_at=1006.0, wake_at=1030.0), True),
                ("exit at 1005.01, but the timer itself only ran at 1005.02: unproven, so not long", dict(exit_at=1005.01, wake_at=1005.01, timer_at=1005.02), False)):
            with self.subTest(label):
                proc, _ = self._scheduled_child(**schedule)
                known = _probe_lasted(proc)
                self.assertEqual(outlived, proc.window_proof is True)
                self.assertEqual(outlived, known >= LINT_PROBE_START_WINDOW_SEC, f"known life {known:.3f} s")
                self.assertEqual(outlived, not _is_start_crash(subprocess.CompletedProcess(proc.args, -6, stdout="", stderr=self.REAL_STDERR), known))

    def test_r4_sol_r3_control_a_fault_that_provably_outlived_the_window_is_not_re_run(self):
        """The classifier is not loosened: a child the window timer found running past the start-up window gets no re-launch from either consumer."""
        for who, exit_at in (("collect_counts", 1006.0), ("communicate_helper", 1006.0), ("collect_counts", 1005.01), ("communicate_helper", 1005.01)):
            with self.subTest(f"{who} exit at {exit_at}"):  # 1005.01 is r4 adversary A2 of pass 8: 0.01 s past the window is still past it
                proc, clock = self._scheduled_child(exit_at=exit_at, wake_at=exit_at)
                relaunched: list = []
                with mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
                    late_good = self.Scripted(0, "[1]", "")
                    if who == "collect_counts":
                        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", lambda probe, counted=True: relaunched.append(probe.name) or late_good):
                            with self.assertRaises(AssertionError) as caught:
                                _collect_counts(proc, 1, 1600.0)
                        self.assertTrue(str(caught.exception).startswith("lint probe failed: "), str(caught.exception))
                    else:
                        stood, _, _ = _communicate_retrying_start_fault(proc, deadline=1600.0, popen=lambda path: relaunched.append(path.name) or late_good)
                        self.assertIs(proc, stood, "the failed original child is handed back unchanged")
                self.assertEqual([], relaunched, "no re-launch for a death outside the start-up window")

    def test_r4_adversary_pass9_a3_the_foreground_retry_is_judged_on_the_child_not_on_how_late_the_parent_came_back(self):
        """Pass 9 A3: run() returns at 1006 (the parent was descheduled) for a child that died at 1000.9. Its own evidence, `known_life`, decides."""
        clock = [1000.0]

        def run_script(known_life):
            calls = []

            def run():
                calls.append(1)
                if len(calls) == 1:
                    clock[0] += 6.0
                    done = subprocess.CompletedProcess([], -6, stdout="", stderr=self.REAL_STDERR)
                    done.known_life = known_life
                    return done
                return subprocess.CompletedProcess([], 0, stdout="[]", stderr="")
            return run, calls

        for label, known_life, reruns in (("died at 0.9 s, parent late", 0.9, 2), ("provably outlived the window", 6.0, 1)):
            run, calls = run_script(known_life)
            with self.subTest(label), mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
                done = _run_retrying_start_fault(run, "in-probe.ps1")
            self.assertEqual(reruns, len(calls))
            self.assertEqual(0 if reruns == 2 else -6, done.returncode)

    def test_r4_adversary_pass9_a3_the_witnessed_foreground_run_carries_the_known_life(self):
        """_run_pwsh_witnessed is subprocess.run plus `known_life`: the first launch dies early and is only noticed at 1006, the second succeeds."""
        clock = [1000.0]
        launches: list = []
        late = type("Late", (self.ScheduledPopen,), {"clock": clock, "exit_at": 1000.9, "wake_at": 1006.0})

        class Good:
            def __init__(self, argv, **kwargs):
                self.args, self.returncode = argv, 0

            def wait(self, timeout=None):
                return 0

            def poll(self):
                return 0

            def kill(self):
                pass

            def communicate(self, timeout=None):
                return "[]", ""

        def popen(argv, **kwargs):
            launches.append(argv)
            return (late if len(launches) == 1 else Good)(argv, **kwargs)

        with mock.patch.object(subprocess, "Popen", popen), mock.patch.object(time, "monotonic", lambda: clock[0]), self.recording_timers(), \
                contextlib.redirect_stderr(io.StringIO()):
            done = _run_retrying_start_fault(lambda: _run_pwsh_witnessed(Path("in-probe.ps1"), 120), "in-probe.ps1")
        self.assertEqual(2, len(launches), "the early fault was run once more although the parent only came back at 1006")
        self.assertEqual(("[]", 0), (done.stdout, done.returncode))
        self.assertIsInstance(done.known_life, float)

    def test_r4_sol_r3_a1_a_foreground_re_run_that_times_out_leaves_no_duplicate_spawn_entry(self):
        """r3 advisory A1: the second foreground run is entered in _PWSH_SPAWNS before it raises TimeoutExpired; the entry must still be dropped."""
        before = len(_PWSH_SPAWNS)
        calls: list = []

        def run():
            _PWSH_SPAWNS.append("lists-probe.ps1")
            calls.append(1)
            if len(calls) == 1:
                return subprocess.CompletedProcess([], -6, stdout="", stderr=self.REAL_STDERR)
            raise subprocess.TimeoutExpired(["pwsh"], 120)

        try:
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(subprocess.TimeoutExpired):
                _run_retrying_start_fault(run, "lists-probe.ps1")
            self.assertEqual(2, len(calls))
            self.assertEqual(["lists-probe.ps1"], _PWSH_SPAWNS[before:], "one logical probe, however many times it was run")
        finally:
            del _PWSH_SPAWNS[before:]

    def test_adversary_pass3_a3_a_recovered_foreground_re_run_is_not_counted(self):
        """Adversary pass 3 A3: the foreground re-run (word lists) starts a second pwsh through _run_pwsh; the witnesses and the 28-probe ceiling count logical probes."""
        results = iter([subprocess.CompletedProcess([], -6, stdout="", stderr=self.REAL_STDERR), subprocess.CompletedProcess([], 0, stdout="{}", stderr="")])
        before = len(_PWSH_SPAWNS)

        def run():
            _PWSH_SPAWNS.append("lists-probe.ps1")
            return next(results)

        try:
            with contextlib.redirect_stderr(io.StringIO()):
                done = _run_retrying_start_fault(run, "lists-probe.ps1")
            self.assertEqual(0, done.returncode)
            self.assertEqual(["lists-probe.ps1"], _PWSH_SPAWNS[before:], "one logical probe, however many times it was run")
        finally:
            del _PWSH_SPAWNS[before:]

    def test_adversary_a3_the_re_probe_is_not_counted_as_a_second_logical_probe(self):
        """Adversary r1 A3: _PWSH_SPAWNS is what the differential witnesses count (one probe per distinct lint/corpus); a recovered re-probe must not add to it."""
        flags: list = []

        def fake_popen(probe, counted=True):
            flags.append(counted)
            return self.Scripted(0, "[1]", "")

        with mock.patch.object(sys.modules[__name__], "_popen_pwsh", fake_popen), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual([1], _collect_counts(self._fault(), 1, time.monotonic() + 60))
        self.assertEqual([False], flags, "the re-probe is started uncounted")

    def test_item1_the_communicate_helper_re_launches_a_start_fault_once_and_only_that(self):
        """Dot item 1: _communicate_retrying_start_fault (the clock probes' recovery) re-launches only the recognized signature, once, inside one deadline."""
        launched: list = []

        def relaunch(later):
            script = list(later)

            def popen(path):
                launched.append(path.name)
                return script.pop(0)
            return popen

        def run(first, later=(), **kw):
            launched.clear()
            with contextlib.redirect_stderr(io.StringIO()):
                return _communicate_retrying_start_fault(first, popen=relaunch(later), **kw)

        good = self.Scripted(0, "[1]", "")
        first = self._fault()
        proc, out, _ = run(first, [good])
        self.assertIs(good, proc)
        self.assertEqual(("[1]", ["r13-pass-probe.ps1"]), (out, launched))
        with self.assertRaises(LintProbeStartFault) as twice:
            run(self._fault(), [self._fault()])
        self.assertEqual(1, len(launched), "one re-launch, never two")
        for needle in ("lint probe start fault: pwsh runtime load failure", "attempt 1", "attempt 2", "The given assembly name was invalid"):
            self.assertIn(needle, str(twice.exception))
        # guard rows: each is returned as it came, with no re-launch
        for name, genuine in (("a plain non-zero exit", self.Scripted(1, "", self.REAL_STDERR)),
                              ("lint output present", self.Scripted(-6, '[{"op":"lint"}]', self.REAL_STDERR)),
                              ("a late death", self.Scripted(-6, "", self.REAL_STDERR, lasted=30.0)),
                              ("another stderr text", self.Scripted(-6, "", "Segmentation fault")),
                              ("a success", self.Scripted(0, "[1]", ""))):
            proc, out, _ = run(genuine, [good])
            self.assertIs(genuine, proc, name)
            self.assertEqual([], launched, name)
        # a spent deadline leaves no budget for the re-launch
        with self.assertRaises(LintProbeStartFault) as spent:
            run(self._fault(), [good], deadline=time.monotonic() - 1.0)
        self.assertEqual([], launched)
        self.assertIn("no budget", str(spent.exception))

    def test_r2_adversary_a1_the_communicate_helper_rechecks_the_deadline_after_announcing_the_re_launch(self):
        """r2 adversary A1 (blocking, introduced): logging the re-launch takes time; the launch must still be inside the shared deadline, as in _collect_counts."""
        clock = [1000.0]

        class SlowLog(io.StringIO):
            def write(self, text):
                clock[0] += 1.7
                return super().write(text)

        launched: list = []
        with mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(SlowLog()):
            with self.assertRaises(LintProbeStartFault) as caught:
                _communicate_retrying_start_fault(self._fault(), deadline=1000.7, popen=lambda path: launched.append(path.name) or self.Scripted(0, "[1]", ""))
        self.assertEqual([], launched, "the deadline passed while the re-launch was being logged: no launch")
        self.assertIn("no budget", str(caught.exception))
        self.assertTrue(str(caught.exception).startswith("lint probe start fault: pwsh runtime load failure"), str(caught.exception))

    def test_r2_adversary_a2_the_communicate_helper_does_not_accept_a_re_launch_that_finished_after_the_deadline(self):
        """r2 adversary A2 (blocking, introduced): a re-launch's recorded end, or with none the clock at collection, must be inside the shared deadline; no grace."""
        clock = [1000.0]

        class NoWatcher(self.Scripted):
            def __init__(self, drained_at):
                super().__init__(0, "[1]", "")
                self.ended_at = None
                self.drained_at = drained_at

            def communicate(self, timeout=None):
                clock[0] = self.drained_at
                return self._streams

        cases = (
            ("a recorded end 0.2 s late", lambda: self.Scripted(0, "[1]", "", lasted=1.2), True),
            ("a recorded end inside", lambda: self.Scripted(0, "[1]", "", lasted=0.9), False),
            ("no recorded end, collected 1.0 s late", lambda: NoWatcher(1002.0), True),
            ("no recorded end, collected 0.2 s late", lambda: NoWatcher(1001.2), True),
            ("no recorded end, collected inside", lambda: NoWatcher(1000.9), False),
        )
        for name, replacement, late in cases:
            clock[0] = 1000.0
            with mock.patch.object(time, "monotonic", lambda: clock[0]), contextlib.redirect_stderr(io.StringIO()):
                first = self._fault()
                if late:
                    with self.assertRaises(AssertionError, msg=name) as caught:
                        _communicate_retrying_start_fault(first, deadline=1001.0, popen=lambda path: replacement())
                    self.assertIn("after the shared deadline", str(caught.exception), name)
                    self.assertIn("The given assembly name was invalid", str(caught.exception), "attempt 1's start fault is still named: " + name)
                else:
                    proc, out, _ = _communicate_retrying_start_fault(first, deadline=1001.0, popen=lambda path: replacement())
                    self.assertEqual("[1]", out, name)

    def test_r2_adversary_a3_the_communicate_helper_kills_a_re_launch_it_cannot_finish_collecting(self):
        """r2 adversary A3 (advisory, introduced): if collecting the re-launch raises (here a before_collect callback that needs a watcher that never started)
        the re-launch is killed, not left running; and the test's own callback tolerates a missing watcher."""
        killed: list = []

        class Running(self.Scripted):
            def __init__(self):
                super().__init__(0, "[1]", "")
                self.exit_watch = None

            def poll(self):
                return None if not killed else self.returncode

            def kill(self):
                killed.append(1)

        def needs_a_watcher(attempt):
            attempt.exit_watch.join(timeout=120)

        first = self._fault()
        first.exit_watch = mock.Mock()
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(AttributeError):
                _communicate_retrying_start_fault(first, popen=lambda path: Running(), before_collect=needs_a_watcher)
        self.assertEqual([1], killed, "the re-launch is killed when its collection raises")

    def test_item1_the_communicate_helper_does_not_re_launch_a_timeout(self):
        class Slow(self.Scripted):
            def poll(self):
                return None

            def kill(self):
                self.returncode = -9

            def communicate(self, timeout=None):
                if self.returncode == -9:
                    return self._streams
                raise subprocess.TimeoutExpired(self.args, timeout)

        launched: list = []
        with self.assertRaises(AssertionError) as caught:
            _communicate_retrying_start_fault(Slow(-6, "", self.REAL_STDERR), deadline=time.monotonic() + 0.05, popen=lambda path: launched.append(path.name))
        self.assertEqual([], launched)
        self.assertIn("did not finish inside its budget", str(caught.exception))

    def test_the_start_window_is_the_one_the_lint_cache_probe_uses(self):
        """The classifier, the window and the signal set are the LintCache probe's own (#718, #747), not a second copy."""
        self.assertEqual(5, LINT_PROBE_START_WINDOW_SEC)
        self.assertIn(6, LINT_PROBE_CRASH_SIGNALS)
        self.assertIn("_is_start_crash(", inspect.getsource(_collect_counts_once))
        self.assertIn("_is_start_crash(", inspect.getsource(_run_retrying_start_fault))
        self.assertIn("_is_start_crash(", inspect.getsource(_communicate_retrying_start_fault))


@requires_pwsh
class PopenPwshExitClockTests(unittest.TestCase):
    """_popen_pwsh records when the child ended, so a shard collected late still reports how long it lived.

    CI-FLAKE-PROMPT-LINT-PWSH-RUNTIME-LOAD-1 r2 (Dot item 1, advisory 6721928751): the two cases below start a REAL pwsh, so a runtime-load start fault of
    that pwsh used to fail them with a bare `'' != '[1]'`. The `scripted_fault` variants make the FIRST launch die of the recorded fault (a scripted Popen,
    so no pwsh crash is needed) and let any later launch be real."""

    class FaultedPwsh:
        """A pwsh child that already died of the recorded runtime-load fault: what Popen would hold for run 42465921249's probe."""

        def __init__(self, argv):
            self.args = argv
            self.returncode = -6
            self.stdout = self.stderr = self.stdin = None

        def wait(self, timeout=None):
            return self.returncode

        def poll(self):
            return self.returncode

        def kill(self):
            pass

        def communicate(self, timeout=None):
            return "", CollectCountsRuntimeLoadFaultTests.REAL_STDERR

    @contextlib.contextmanager
    def first_launch_dies(self):
        """subprocess.Popen answers its FIRST call with FaultedPwsh and every later call with the real thing; yields the argv list of each launch."""
        real = subprocess.Popen
        launches: list = []

        def popen(argv, *args, **kwargs):
            launches.append(argv)
            return self.FaultedPwsh(argv) if len(launches) == 1 else real(argv, *args, **kwargs)

        with mock.patch.object(subprocess, "Popen", popen):
            yield launches

    def _quick_probe(self) -> Path:
        tmp = Path(tempfile.mkdtemp(prefix="hubvm-exitclock-"))
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        probe = tmp / "quick-probe.ps1"
        _write_probe(probe, "'[1]'\n")
        return probe

    @staticmethod
    def _record_first_result(first) -> list:
        """r3 (Dot 0aef3ba): keep what the helper's first collection of `first` returned -- (a CompletedProcess of its return code and streams, the time it lasted
        by the helper's own clock, taken at the same moment) -- so a test can ask the SAME _is_start_crash classifier whether a re-launch was owed. Only the first
        successful collection is kept; later calls (the test's own _kill) pass through."""
        seen: list = []
        collect = first.communicate

        def communicate(*args, **kwargs):
            out, err = collect(*args, **kwargs)
            if not seen:
                seen.append((subprocess.CompletedProcess(first.args, first.returncode, stdout=out, stderr=err), _probe_lasted(first)))
            return out, err

        first.communicate = communicate
        return seen

    def _assert_whose_clock(self, scripted_fault: bool, first, proc, first_result: list, relaunches: list) -> None:
        """r3 (Dot 0aef3ba): which child's clock a probe case asserts on. A scripted fault must have been re-launched once. Without one, the first child stands,
        OR -- because the first child is a REAL pwsh that can hit the recognized start fault on a loaded runner -- exactly one re-launch stands in for it, and only
        when the first child's own result meets _is_start_crash (never any other failure, never a second re-launch)."""
        if scripted_fault:
            self.assertIsNot(proc, first, "after a start fault the clock asserted is the re-launch's own")
            self.assertEqual(1, len(relaunches))
            return
        if proc is first:
            self.assertEqual([], relaunches, "the first child stood, so nothing was re-launched")
            return
        self.assertEqual(1, len(relaunches), "a re-launch stood in for the first child: exactly one was made")
        self.assertEqual(1, len(first_result), "the first child's result was collected once")
        done, lasted = first_result[0]
        self.assertTrue(_is_start_crash(done, lasted), f"the first child was replaced without a recognized start fault: rc={done.returncode} after {lasted:.1f} s: {done.stderr!r}")

    def _lifetime_case(self, scripted_fault: bool, external_fault: bool = False) -> None:
        probe = self._quick_probe()
        before = len(_PWSH_SPAWNS)
        def collected_late(attempt) -> None:
            if attempt.exit_watch is not None:  # r2 adversary A3: a watcher that could not start leaves None
                attempt.exit_watch.join(timeout=120)
            time.sleep(1.5)  # collected late

        with self.first_launch_dies() if scripted_fault or external_fault else contextlib.nullcontext([]) as launches:
            first = proc = _popen_pwsh(probe)
            first_result = self._record_first_result(first)
            relaunches: list = []
            try:
                proc, out, _ = _communicate_retrying_start_fault(proc, before_collect=collected_late,
                                                                 popen=lambda path: relaunches.append(path.name) or _popen_pwsh(path, counted=False))
                lasted = _probe_lasted(proc)
            finally:
                _kill(proc)
                _kill(first)
        spawned = _PWSH_SPAWNS[before:]
        del _PWSH_SPAWNS[before:]
        self.assertEqual(["[1]"], [out.strip()])
        self.assertEqual(["quick-probe.ps1"], spawned, "one logical probe, however many launches it took")
        self.assertEqual(2 if scripted_fault or external_fault else 0, len(launches))
        self._assert_whose_clock(scripted_fault, first, proc, first_result, relaunches)
        if proc.exit_watch is not None:  # r5 (pass-10 advisory A2): the watcher is advisory; a runner that cannot start a thread has no recorded end to assert on
            self.assertIsNotNone(proc.ended_at)
            self.assertLess(lasted, time.monotonic() - proc.started_at - 1.0, "the lifetime excludes the 1.5 s the probe waited to be collected")
        self.assertEqual(float("inf"), _probe_lasted(mock.Mock(spec=[])), "a probe with no start time is never taken to be inside the window")

    def test_a_real_probe_reports_how_long_it_lived_not_how_late_it_was_collected(self):
        self._lifetime_case(scripted_fault=False)

    def test_item1_the_lifetime_probe_survives_a_scripted_start_fault(self):
        """Dot item 1 (:6144-6150): the first pwsh dies of the recorded runtime-load fault; the probe is run once more and the re-launch's own clock is asserted."""
        self._lifetime_case(scripted_fault=True)

    def test_r3_dot_0aef3ba_the_unscripted_lifetime_assertions_accept_a_recognized_real_start_fault(self):
        """Dot 0aef3ba (PR 775 comment 6722660169): the ORDINARY (scripted_fault=False) assertions of the lifetime case, run with a recognized start fault
        injected from OUTSIDE (the first launch dies of the recorded fault, as a real pwsh can), must hold on the re-launch: one re-launch, the same classifier."""
        self._lifetime_case(scripted_fault=False, external_fault=True)

    def test_r3_dot_0aef3ba_the_unscripted_no_watcher_assertions_accept_a_recognized_real_start_fault(self):
        """Dot 0aef3ba: the same for the no-watcher case (the ordinary assertion path, a recognized start fault injected from outside)."""
        self._no_watcher_case(scripted_fault=False, external_fault=True)

    def test_r3_dot_0aef3ba_the_unscripted_check_is_not_loosened_to_any_replacement(self):
        """Dot 0aef3ba / hub ruling: without a scripted fault a replaced first child passes ONLY for a recognized start fault and exactly one re-launch."""
        first, other = object(), object()
        fault = (subprocess.CompletedProcess([], -6, stdout="", stderr=CollectCountsRuntimeLoadFaultTests.REAL_STDERR), 0.0)
        self._assert_whose_clock(False, first, first, [], [])  # the first child stood
        self._assert_whose_clock(False, first, other, [fault], ["a.ps1"])  # one re-launch of a recognized fault
        plain_failure = (subprocess.CompletedProcess([], 1, stdout="", stderr="boom"), 0.0)
        late_signal = (subprocess.CompletedProcess([], -6, stdout="", stderr=CollectCountsRuntimeLoadFaultTests.REAL_STDERR), 600.0)
        for label, result, relaunches in (("a plain non-zero exit", plain_failure, ["a.ps1"]), ("a fault signal outside the start-up window", late_signal, ["a.ps1"]),
                                          ("two re-launches", fault, ["a.ps1", "a.ps1"]), ("no recorded first result", None, ["a.ps1"]), ("no re-launch at all", fault, [])):
            with self.subTest(label), self.assertRaises(AssertionError):
                self._assert_whose_clock(False, first, other, [] if result is None else [result], relaunches)
        with self.assertRaises(AssertionError):  # a scripted fault still demands a re-launch
            self._assert_whose_clock(True, first, first, [fault], [])

    def _no_watcher_case(self, scripted_fault: bool, external_fault: bool = False) -> None:
        probe = self._quick_probe()
        before = len(_PWSH_SPAWNS)

        class NoThreads:
            def __init__(self, *args, **kwargs):
                pass

            def start(self):
                raise RuntimeError("can't start new thread")

        def start_without_a_watcher(path: Path, counted: bool = True):
            with mock.patch.object(threading, "Thread", NoThreads):
                return _popen_pwsh(path, counted=counted)  # must not raise: the clock is advisory

        with self.first_launch_dies() if scripted_fault or external_fault else contextlib.nullcontext([]) as launches:
            first = proc = start_without_a_watcher(probe)
            first_result = self._record_first_result(first)
            relaunches: list = []
            try:
                proc, out, _ = _communicate_retrying_start_fault(proc, popen=lambda path: relaunches.append(path.name) or start_without_a_watcher(path, counted=False))
                lasted = _probe_lasted(proc)
            finally:
                _kill(proc)
                _kill(first)
        spawned = _PWSH_SPAWNS[before:]
        del _PWSH_SPAWNS[before:]
        self.assertEqual("[1]", out.strip())
        self.assertEqual(["quick-probe.ps1"], spawned, "one logical probe, however many launches it took")
        self.assertEqual(2 if scripted_fault or external_fault else 0, len(launches))
        self._assert_whose_clock(scripted_fault, first, proc, first_result, relaunches)
        self.assertIsNone(proc.ended_at)
        self.assertIsNone(proc.exit_watch)
        self.assertTrue(lasted >= 0, "judged as ending when collected")

    def test_adversary_a2_a_watcher_thread_that_cannot_start_does_not_orphan_the_child(self):
        """Adversary r1 A2: if the exit watcher cannot be started the child is still returned (owned by the caller, who kills it), never left running unowned."""
        self._no_watcher_case(scripted_fault=False)

    def test_r5_pass10_a2_the_lifetime_case_tolerates_a_runner_that_cannot_start_a_watcher_thread(self):
        """Pass-10 advisory A2: the exit watcher is advisory, so the lifetime case's own end-time assertions apply only when a watcher exists."""
        real_thread = threading.Thread

        class NoWatcherThread(real_thread):  # only the exit watcher cannot start; subprocess's own helper threads still can
            def start(self):
                if getattr(self, "_target", None) is _note_exit:
                    raise RuntimeError("can't start new thread")
                super().start()

        with mock.patch.object(threading, "Thread", NoWatcherThread):
            self._lifetime_case(scripted_fault=False)

    def test_item1_the_no_watcher_probe_survives_a_scripted_start_fault(self):
        """Dot item 1 (:6165-6177): the first pwsh dies of the recorded fault; the re-launch is made while the watcher thread still cannot start."""
        self._no_watcher_case(scripted_fault=True)

    def test_adversary_a3_an_uncounted_start_is_not_in_the_spawn_list(self):
        tmp = Path(tempfile.mkdtemp(prefix="hubvm-exitclock-"))
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        probe = tmp / "uncounted-probe.ps1"
        _write_probe(probe, "'[1]'\n")
        before = len(_PWSH_SPAWNS)
        proc = _popen_pwsh(probe, counted=False)
        try:
            proc.communicate(timeout=60)
        finally:
            _kill(proc)
        self.assertEqual(before, len(_PWSH_SPAWNS))
        proc = _popen_pwsh(probe)
        try:
            proc.communicate(timeout=60)
        finally:
            _kill(proc)
        self.assertEqual(["uncounted-probe.ps1"], _PWSH_SPAWNS[before:], "a normal start is still counted")


if __name__ == "__main__":
    unittest.main()
