"""BATCH-LOGGER-STDERR-READER-GONE-1: run the real app's ``--batch`` entry with a console reader that is gone or stuck.

    python3 tools/testing/batch_console_readers.py --app <path to the built app>

Each row starts the app once with native pipes. No clip, no export, no window: every row ends at the argument checks.

* ``gone``: the last reader of the pipe is closed before the app starts.
* ``full``: the pipe is filled until it takes nothing more, set back to blocking, and its reader stays open and never reads.
* ``read``: a healthy reader.

The parent never holds a write end while the app runs, drains only the streams of healthy readers, and has the only
deadline that counts: a row that passes it is RED, and the app's whole process group is ended and reaped. The app's
SIGPIPE disposition is set between fork and exec (POSIX): ``default`` and ``ignored`` are separate rows, because an
ignored signal proves nothing about the default one.

Exit 0: every row green. Exit 1: at least one row RED. Every row prints one JSON line with what was observed.
"""

from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

POSIX = os.name == "posix"
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
ROW_SECONDS = 20.0  # an app start on a hosted runner; a blocked row is ended here
ERROR = "[BATCH] ERROR: --input and --output are required.\n\n"
TRACE = "[BATCH] WARNING STREAM_DISABLED "


def full_pipe() -> tuple[int, int]:
    """A pipe that takes no more bytes, its write end blocking again."""
    reader, writer = os.pipe()
    os.set_blocking(writer, False)
    for block in (b"\0" * 4096, b"\0"):
        while True:
            try:
                if not os.write(writer, block):
                    break
            except (BlockingIOError, OSError):
                break
    os.set_blocking(writer, True)
    return reader, writer


def where_it_waits(pid: int) -> str:
    """Linux: each thread's name and the system call it is in, as the kernel says them. Empty elsewhere."""
    threads = []
    for task in sorted(Path(f"/proc/{pid}/task").glob("*")):
        try:
            threads.append((task / "comm").read_text().strip() + " " + " ".join((task / "syscall").read_text().split()[:4]))
        except OSError as error:
            threads.append(f"{task.name} {error.strerror}")
    return "; ".join(threads)


class Reader(threading.Thread):
    def __init__(self, fd: int) -> None:
        super().__init__(daemon=True)
        self.fd = fd
        self.data = b""
        self.start()

    def run(self) -> None:
        while True:
            try:
                block = os.read(self.fd, 65536)
            except OSError:
                break
            if not block:
                break
            self.data += block
        os.close(self.fd)


class Run:
    """One start of the app. ``out`` and ``err`` are gone, full or read; ``err`` also same (one pipe for both streams) or
    read-end (the read end of stdout's pipe: a descriptor that takes no output)."""

    def __init__(self, app: str, arguments: list[str], root: Path, *, out: str = "read", err: str = "read",
                 sigpipe: str = "default", environment: dict[str, str] | None = None) -> None:
        self.forensics = root / "forensics"
        self.forensics.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update({"QT_QPA_PLATFORM": "offscreen" if POSIX else "windows", "HOME": str(root),
                    "MLVAPP_CRASH_FORENSICS_LOG_DIR": str(self.forensics)})
        env.update(environment or {})
        kept: list[int] = []
        readers: dict[str, Reader] = {}

        def end(kind: str, name: str) -> int:
            reader, writer = full_pipe() if kind == "full" else os.pipe()
            if kind == "gone":
                os.close(reader)
            elif kind == "read":
                readers[name] = Reader(reader)
            else:
                kept.append(reader)
            return writer

        stdout = end(out, "out")
        stderr = stdout if err == "same" else os.dup(readers["out"].fd) if err == "read-end" else end(err, "err")

        def before_exec() -> None:
            os.setpgid(0, 0)  # a group and no session: the app's worker start makes its own group, which a session leader cannot
            signal.signal(signal.SIGPIPE, signal.SIG_IGN if sigpipe == "ignored" else signal.SIG_DFL)

        extra = {"preexec_fn": before_exec, "restore_signals": False} if POSIX else {}
        started = time.monotonic()
        child = subprocess.Popen([app, *arguments], stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr, env=env,
                                 cwd=root, creationflags=_NO_WINDOW, **extra)
        for writer in {stdout, stderr}:
            os.close(writer)
        self.timed_out = False
        self.stuck_in = ""
        try:
            child.wait(ROW_SECONDS)
        except subprocess.TimeoutExpired:
            self.timed_out = True
            self.stuck_in = where_it_waits(child.pid)
            if POSIX:
                os.killpg(child.pid, signal.SIGKILL)
            else:
                child.kill()
            child.wait(10)
        self.code = child.returncode
        self.seconds = round(time.monotonic() - started, 3)
        for reader in readers.values():
            reader.join(5)
        for reader in kept:
            os.close(reader)
        text = {name: reader.data.decode("utf-8", "replace").replace("\r\n", "\n") for name, reader in readers.items()}
        self.out, self.err = text.get("out", ""), text.get("err", "")

    def file_traces(self) -> list[str]:
        """The stream records in the rotating log."""
        return [line for path in sorted(self.forensics.glob("mlvapp-*.log"))
                for line in path.read_text("utf-8", "replace").splitlines() if TRACE in line]


class Rows:
    def __init__(self, app: str, base: Path) -> None:
        self.app, self.base, self.red, self.count = app, base, 0, 0
        self.help = ""

    def row(self, name: str, run: Run, problems: list[str], log: Path | None = None) -> None:
        self.count += 1
        self.red += bool(problems)
        state = "timeout" if run.timed_out else f"signal {-run.code}" if run.code < 0 else f"exit {run.code}"
        logged = log.read_text("utf-8", "replace") if log and log.is_file() else None
        print(json.dumps({"row": name, "verdict": "RED" if problems else "GREEN", "ended": state, "seconds": run.seconds,
                          "problems": problems, "logBytes": None if logged is None else len(logged),
                          "logHead": None if logged is None else logged[:60], "stuckIn": run.stuck_in,
                          "errHead": run.err[:400], "fileTraces": run.file_traces()}), flush=True)

    def start(self, name: str, arguments: list[str], **how: object) -> tuple[Run, Path, Path]:
        root = self.base / name.replace(" ", "-")
        root.mkdir()
        log = root / "run.log"
        return Run(self.app, [a.replace("{log}", str(log)) for a in arguments], root, **how), log, root  # type: ignore[arg-type]

    def check(self, name: str, arguments: list[str], code: int, *, log_body: str | None, trace: str | None,
              **how: object) -> Run:
        run, log, _ = self.start(name, arguments, **how)
        problems = []
        if run.timed_out:
            problems.append("did not end within the row's deadline")
        elif run.code != code:
            problems.append(f"ended with {run.code}, expected {code}")
        logged = log.read_text("utf-8", "replace") if log.is_file() else ""
        traces = [line for line in logged.splitlines() if line.startswith(TRACE)]
        body = "".join(line for line in logged.splitlines(True) if not line.startswith(TRACE))
        if log_body is not None:
            if body != log_body:
                problems.append("the log does not hold the original records, whole and once")
            if run.file_traces():
                problems.append("the record went to the rotating log although the run has its own log")
        else:
            traces = run.file_traces()
        if trace is None and traces:
            problems.append("a stream was given up in a healthy run")
        if trace is not None and (len(traces) != 1 or trace not in traces[0] or "undelivered_bytes=" not in traces[0]):
            problems.append(f"expected one record with {trace!r}, found {traces}")
        self.row(name, run, problems, log)
        return run

    def all(self) -> int:
        usage = ["--batch", "--log", "{log}"]
        control, log, _ = self.start("control", usage)
        logged = log.read_text("utf-8", "replace") if log.is_file() else ""
        self.help = logged[len(ERROR):]
        bad = []
        if control.code != 2 or not logged.startswith(ERROR) or "--input" not in self.help:
            bad.append("the healthy run is not the missing-input error and the help text")
        if not control.err.endswith(logged) or control.out or TRACE in control.err + logged or control.file_traces():
            bad.append("the healthy reader did not get exactly the original records")
        self.row("control", control, bad, log)

        sigpipes = ["default", "ignored"] if POSIX else ["default"]
        for sigpipe in sigpipes:
            self.check(f"first stderr gone sigpipe {sigpipe}", usage, 2, log_body=logged, err="gone", sigpipe=sigpipe,
                       trace="stream=stderr reason=broken_pipe")
        self.check("first stderr full", usage, 2, log_body=logged, err="full", trace="stream=stderr reason=backpressure")
        self.check("both on one gone pipe", usage, 2, log_body=logged, out="gone", err="same",
                   trace="stream=stdout+stderr reason=broken_pipe")
        helped = ["--batch", "--help", "--log", "{log}"]
        self.check("help stdout gone", helped, 0, log_body=self.help, out="gone", trace="stream=stdout reason=broken_pipe")
        self.check("help stdout full", helped, 0, log_body=self.help, out="full", trace="stream=stdout reason=backpressure")

        if POSIX:
            run = self.check("stderr is a read end", helped, 0, log_body=self.help, trace=None, err="read-end")
            if run.out != self.help:
                self.red += 1
                print(json.dumps({"row": "stderr is a read end, stdout", "verdict": "RED", "out": run.out[:200]}), flush=True)

        # no log, a log that cannot be opened, and the option parser ending the process itself
        self.check("no log stderr gone", ["--batch"], 2, log_body=None, err="gone", trace="stream=stderr reason=broken_pipe")
        self.check("no log stderr full", ["--batch"], 2, log_body=None, err="full", trace="stream=stderr reason=backpressure")
        self.check("parser exit stderr gone", ["--batch", "--no-such-option"], 1, log_body=None, err="gone",
                   trace="stream=stderr reason=broken_pipe")
        folder = self.base / "a-folder"
        folder.mkdir()
        self.check("log is a folder stderr gone", ["--batch", "--log", str(folder)], 2, log_body=None, err="gone",
                   trace="stream=stderr reason=broken_pipe")
        if POSIX:
            lock = {"MLVAPP_BATCH_PARENT_PID": str(os.getpid()), "MLVAPP_BATCH_WORKER_LOCK": "/no/such/folder/w.lock"}
            self.check("worker lock exit stderr gone", ["--batch"], 131, log_body=None, err="gone", environment=lock,
                       trace="stream=stderr reason=broken_pipe")

        # --progress-json: one reader fails, the other one still gets everything
        events = ["--batch", "--progress-json", "--log", "{log}"]
        healthy = self.check("json healthy", events, 2, log_body=logged, trace=None)
        expected = self.events(healthy.out)
        if [e.get("event") for e in expected] != ["error"]:
            self.red += 1
            print(json.dumps({"row": "json healthy events", "verdict": "RED", "events": expected}), flush=True)
        for kind, reason in (("gone", "broken_pipe"), ("full", "backpressure")):
            run = self.check(f"json stderr {kind}", events, 2, log_body=logged, err=kind, trace=f"stream=stderr reason={reason}")
            if self.events(run.out) != expected:
                self.red += 1
                print(json.dumps({"row": f"json stderr {kind} events", "verdict": "RED", "out": run.out[:400]}), flush=True)
            run = self.check(f"json stdout {kind}", events, 2, log_body=logged, out=kind, trace=f"stream=stdout reason={reason}")
            if not run.err.endswith(logged):
                self.red += 1
                print(json.dumps({"row": f"json stdout {kind} stderr", "verdict": "RED"}), flush=True)
        print(json.dumps({"rows": self.count, "red": self.red, "platform": sys.platform}), flush=True)
        return 1 if self.red else 0

    @staticmethod
    def events(text: str) -> list[dict[str, object]]:
        """Every event without its clock; [] when a line is no event or the sequence has a hole."""
        try:
            events = [json.loads(line) for line in text.splitlines()]
        except ValueError:
            return []
        for number, event in enumerate(events, 1):
            if not isinstance(event, dict) or type(event.get("seq")) is not int or event.pop("seq") != number:
                return []
        for event in events:
            event.pop("ms", None)
        return events


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n", 1)[0])
    parser.add_argument("--app", required=True)
    app = str(Path(parser.parse_args().app).resolve())
    with tempfile.TemporaryDirectory(prefix="batch-console-readers-") as folder:
        return Rows(app, Path(folder)).all()


if __name__ == "__main__":
    sys.exit(main())
