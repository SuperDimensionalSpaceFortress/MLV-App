"""BATCH-LOGGER-STDERR-READER-GONE-1: run the real app's ``--batch`` entry with a console reader that is gone or stuck.

    python3 tools/testing/batch_console_readers.py --app <path to the built app>

Each row starts the app once with native pipes. No clip, no export, no window: every row ends at the argument checks. The
last POSIX rows need a C and a C++ compiler (``cc``, ``c++``): a library that writes before ``main()``, and the guard alone in a
process that has no descriptor left.

* ``gone``: the last reader of the pipe is closed before the app starts.
* ``full``: the pipe is filled until it takes nothing more, set back to blocking, and its reader stays open and never reads.
* ``read``: a healthy reader.

The parent never holds a pipe's write end while the app runs, drains only the streams of healthy readers, and has the only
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
from collections.abc import Callable
from pathlib import Path

POSIX = os.name == "posix"
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
ROW_SECONDS = 20.0  # an app start on a hosted runner; a blocked row is ended here
ERROR = "[BATCH] ERROR: --input and --output are required.\n\n"
TRACE = "[BATCH] WARNING STREAM_DISABLED "
GUARD = Path(__file__).resolve().parents[2] / "src" / "batch"

# a library whose initialiser writes EARLY_BYTES to stderr, in lines of 4096, and EARLY_PAIRS times "E" to stderr and "O" to stdout
EARLY_WRITER = r"""
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
__attribute__((constructor)) static void early(void)
{
    static char line[4096];
    const char *bytes = getenv("EARLY_BYTES");
    long left = bytes ? atol(bytes) : 0;
    memset(line, 'e', sizeof line);
    line[sizeof line - 1] = '\n';
    while (left > 0)
    {
        const ssize_t done = write(2, line, left < (long)sizeof line ? (size_t)left : sizeof line);
        if (done <= 0) return;
        left -= done;
    }
    const char *pairs = getenv("EARLY_PAIRS");
    for (left = pairs ? atol(pairs) : 0; left > 0; --left)
        if (write(2, "E\n", 2) != 2 || write(1, "O\n", 2) != 2) return;
}
"""
# a library in whose process there is neither a file in memory nor a null device. Its initialiser opens $EARLY_INPUT, and at the end of
# the process it says in $EARLY_RESULT whether its descriptor is still that file. (No getenv() in open(): that runs before libc is ready.)
NO_NULL_DEVICE = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#define OPEN(name) \
    int name(const char *path, int flags, ...) \
    { \
        va_list more; \
        va_start(more, flags); \
        const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(more, int) : 0; \
        va_end(more); \
        if (strcmp(path, "/dev/null") == 0) { errno = ENOENT; return -1; } \
        return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode); \
    }
OPEN(open)
OPEN(open64)
int memfd_create(const char *name, unsigned int flags) { (void)name; (void)flags; errno = EPERM; return -1; }
static int input = -1;
static struct stat before;
__attribute__((constructor)) static void early(void)
{
    input = open(getenv("EARLY_INPUT"), O_RDONLY);
    fstat(input, &before);
}
__attribute__((destructor)) static void late(void)
{
    struct stat now;
    const int same = fstat(input, &now) == 0 && now.st_ino == before.st_ino && now.st_dev == before.st_dev;
    const int result = open(getenv("EARLY_RESULT"), O_WRONLY | O_CREAT, 0600);
    char said[] = "?? ?\n";
    said[0] = (char)('0' + input / 10 % 10);
    said[1] = (char)('0' + input % 10);
    said[3] = same ? 'y' : 'n';
    if (write(result, said, 5) == 5) close(result);
}
"""
# starts argv[1] where memfd_create is refused (a sandbox), with the library above
NO_MEMORY_FILE = r"""
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
int main(int argc, char **argv)
{
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_memfd_create, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
    struct sock_fprog program = {sizeof code / sizeof code[0], code};
    if (argc < 2 || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) return 90;
    setenv("LD_PRELOAD", getenv("EARLY_LIBRARY"), 1);
    execv(argv[1], argv + 1);
    return 91;
}
"""
# the guard with argv[1] descriptors left: stdout is a full pipe, stderr a file
FEW_DESCRIPTORS = r"""
#include "BatchConsoleGuard.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
int main(int, char **argv)
{
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = 64;
    setrlimit(RLIMIT_NOFILE, &limit);
    std::vector<int> taken;
    for (int fd; (fd = open("/dev/null", O_RDONLY)) >= 0;) taken.push_back(fd);
    for (int n = std::atoi(argv[1]); n > 0; --n) { close(taken.back()); taken.pop_back(); }
    batch_console_guard::install();
    const std::string help(100000, 'h');
    for (std::size_t at = 0; at < help.size();)
    {
        const ssize_t done = write(1, help.data() + at, help.size() - at);
        if (done <= 0) break;
        at += static_cast<std::size_t>(done);
    }
    batch_console_guard::finish();
    for (const batch_console_guard::Trace &trace : batch_console_guard::takeTraces()) std::fputs(trace.line.c_str(), stderr);
    return 0;
}
"""
# another process on the same pipe, SIGPIPE at its default: exit 7 when its write is an error, ended by the signal otherwise
OTHER_WRITER = """import os, signal
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
try:
    os.write(1, b"x")
except BrokenPipeError:
    os._exit(7)
"""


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


def full_terminal() -> tuple[int, int]:
    """POSIX: a terminal whose other side is open and never read, and which takes no more bytes. Its write end is blocking again."""
    other_side, terminal = os.openpty()
    os.set_blocking(terminal, False)
    quiet = 0
    while quiet < 4:  # the kernel moves what was written to the other side a little later, and has room again then
        try:
            quiet = 0 if os.write(terminal, b"\0" * 64) else quiet + 1
        except BlockingIOError:
            quiet += 1
            time.sleep(0.05)
    os.set_blocking(terminal, True)
    return other_side, terminal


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
    """One start of the app. ``out`` and ``err`` are gone, full or read, or a full terminal (``terminal``, POSIX) or a file
    (``file``); ``err`` also same (one pipe for both streams) or read-end (the read end of stdout's pipe: a descriptor that takes
    no output)."""

    def __init__(self, app: str, arguments: list[str], root: Path, *, out: str = "read", err: str = "read",
                 sigpipe: str = "default", environment: dict[str, str] | None = None, leads_session: bool = False,
                 through: Path | None = None, rotating_log: Callable[[Path], None] | None = None) -> None:
        self.forensics = root / "forensics"
        self.forensics.mkdir(parents=True, exist_ok=True)
        if rotating_log:  # makes what stands under the rotating log's name; the local date may change while the row runs
            for day in (time.time(), time.time() + 86400):
                rotating_log(self.forensics / time.strftime("mlvapp-%Y%m%d.log", time.localtime(day)))
        env = dict(os.environ)
        env.update({"QT_QPA_PLATFORM": "offscreen" if POSIX else "windows", "HOME": str(root),
                    "MLVAPP_CRASH_FORENSICS_LOG_DIR": str(self.forensics)})
        env.update(environment or {})
        kept: list[int] = []
        readers: dict[str, Reader] = {}

        def end(kind: str, name: str) -> int:
            if kind == "file":
                return os.open(root / f"{name}.txt", os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
            if kind == "terminal":
                other_side, terminal = full_terminal()
                # the one write end that stays open here: macOS makes the last one that is closed wait for the reader
                kept.extend((other_side, os.dup(terminal)))
                return terminal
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
            if leads_session:
                os.setsid()
            else:
                os.setpgid(0, 0)  # the app's worker start makes its own group, which a session leader cannot
            signal.signal(signal.SIGPIPE, signal.SIG_IGN if sigpipe == "ignored" else signal.SIG_DFL)

        extra = {"preexec_fn": before_exec, "restore_signals": False} if POSIX else {}
        started = time.monotonic()
        child = subprocess.Popen([*([str(through)] if through else []), app, *arguments], stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr, env=env,
                                 cwd=root, creationflags=_NO_WINDOW, **extra)
        for writer in {stdout, stderr}:
            os.close(writer)
        self.timed_out = False
        self.stuck_in = ""
        try:
            child.wait(max(0.0, started + ROW_SECONDS - time.monotonic()))  # the start counts too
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
        for name in ("out", "err"):
            if (root / f"{name}.txt").is_file():
                text[name] = (root / f"{name}.txt").read_text("utf-8", "replace")
        self.out, self.err = text.get("out", ""), text.get("err", "")

    def file_traces(self) -> list[str]:
        """The stream records in the rotating log."""
        return [line for path in sorted(self.forensics.glob("mlvapp-*.log")) if path.is_file() and not path.is_symlink()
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

    def check(self, name: str, arguments: list[str], code: int, *, log_body: str | None, trace: str | tuple[str, ...] | None,
              **how: object) -> Run:
        wanted = () if trace is None else (trace,) if isinstance(trace, str) else trace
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
        if not wanted and traces:
            problems.append("a stream was given up in a healthy run")
        elif len(traces) != len(wanted) or any(f"{want} undelivered_bytes=" not in line for want, line in zip(wanted, traces)):
            problems.append(f"expected one record each of {wanted}, found {traces}")
        self.row(name, run, problems, log)
        return run

    def verdict(self, name: str, problems: list[str], **seen: object) -> None:
        self.count += 1
        self.red += bool(problems)
        print(json.dumps({"row": name, "verdict": "RED" if problems else "GREEN", "problems": problems, **seen}), flush=True)

    def compile(self, name: str, source: str, *command: str) -> Path:
        text, built = self.base / name, self.base / (name + ".out")
        text.write_text(source, "utf-8")
        subprocess.run([*command, str(text), "-o", str(built)], check=True, timeout=120, creationflags=_NO_WINDOW)
        return built

    def few_descriptors(self) -> None:
        """Whatever number of descriptors is left, the full pipe does not stay under stdout."""
        try:
            program = self.compile("few.cpp", FEW_DESCRIPTORS, "c++", "-std=c++17", "-pthread", f"-I{GUARD}", str(GUARD / "BatchConsoleGuard.cpp"))
        except subprocess.CalledProcessError:
            self.verdict("descriptors left", ["the guard does not build by itself"])
            return
        for left in range(9):
            reader, writer = full_pipe()
            said = self.base / f"few-{left}.txt"
            problems = []
            with said.open("wb") as stderr:
                try:
                    code = subprocess.run([str(program), str(left)], stdin=subprocess.DEVNULL, stdout=writer, stderr=stderr, timeout=10,
                                          creationflags=_NO_WINDOW).returncode
                    if code != 0:
                        problems.append(f"ended with {code}")
                except subprocess.TimeoutExpired:
                    problems.append("did not end")
            os.close(reader)
            os.close(writer)
            record = said.read_text("utf-8", "replace")
            if record.count(TRACE + "stream=stdout reason=") != 1:
                problems.append("expected one record of stdout")
            self.verdict(f"{left} descriptors left", problems, record=record[:200])

    def shared_pipe(self) -> None:
        """macOS: a batch run that ends leaves the other processes on its readers' pipe as safe as they were with it."""
        reader, writer = os.pipe()
        root = self.base / "shared-pipe"
        root.mkdir()
        env = {**os.environ, "HOME": str(root), "MLVAPP_CRASH_FORENSICS_LOG_DIR": str(root), "QT_QPA_PLATFORM": "offscreen"}
        first = subprocess.run([self.app, "--batch", "--help"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=writer, env=env,
                               cwd=root, timeout=ROW_SECONDS, creationflags=_NO_WINDOW).returncode
        os.close(reader)
        second = subprocess.run([sys.executable, "-c", OTHER_WRITER], stdin=subprocess.DEVNULL, stdout=writer, timeout=ROW_SECONDS,
                                creationflags=_NO_WINDOW).returncode
        os.close(writer)
        self.verdict("another process on the same pipe", [] if (first, second) == (0, 7) else ["it lost its protection"], first=first, second=second)

    def no_file(self) -> None:
        """POSIX: a log that keeps nothing (the failed stream itself, the null device) is not the place for the stream's record, and
        neither is a rotating log that is a link to the stream or a FIFO, which must not stop the run either."""
        for name, log in (("the stream itself", "/dev/fd/2"), ("the null device", "/dev/null")):
            self.check(f"log is {name}", ["--batch", "--log", log], 2, log_body=None, err="gone", trace="stream=stderr reason=broken_pipe")
        for name, make in (("a link to the stream", lambda path: path.symlink_to("/dev/fd/2")), ("a fifo", os.mkfifo)):
            run, _, _ = self.start(f"rotating log is {name}", ["--batch"], err="gone", rotating_log=make)
            problems = [] if run.code == 2 and not run.timed_out else ["did not end with 2"]
            if run.out.count(TRACE + "stream=stderr reason=broken_pipe ") != 1:
                problems.append("the other stream did not get the record, which nothing else kept")
            self.row(f"rotating log is {name}", run, problems)

    def no_file_at_all(self) -> None:
        """No log and no rotating log. The other stream gets the record only when it cannot wait for a reader: a file does, a terminal
        or a pipe that nobody reads does not stop the run."""
        for kind, reason in (("gone", "broken_pipe"), ("full", "backpressure")):
            for out in ("terminal", "file", "full") if POSIX else ("file", "full"):
                name = f"no file at all, stderr {kind}, stdout {out}"
                run, _, _ = self.start(name, ["--batch"], err=kind, out=out,
                                       environment={"MLVAPP_CRASH_FORENSICS_LOG_DIR": str(Path(__file__).resolve())})
                problems = [] if run.code == 2 and not run.timed_out else ["did not end with 2"]
                record = TRACE + f"stream=stderr reason={reason} "
                if out == "file" and (run.out.count(record) != 1 or run.out.count("\n") != 1):
                    problems.append("stdout, a file, does not hold the one record")
                self.row(name, run, problems)

    def refused_start(self) -> None:
        """POSIX: a batch start with a word of the GUI modes is refused on the hub host before anything else, and says so. The words
        are the feature probe, which the app answers without playing anything, also where nothing refuses it."""
        for kind, reason in (("read", ""), ("gone", "broken_pipe"), ("full", "backpressure")):
            run, _, _ = self.start(f"refused start, stderr {kind}", "--batch --gui-smoke-playback --help".split(), err=kind,
                                   environment={"COMPUTERNAME": "VIRTUAL-TEN"})
            problems = [] if run.code == 17 and not run.timed_out else ["did not end with 17"]
            if kind == "read" and run.err.count("HUB_VM_LOCAL_PLAYBACK_REFUSED") != 1:
                problems.append("the reader did not get the refusal")
            record = TRACE + f"stream=stderr reason={reason} "  # there is no log yet
            if run.out.count(record) != (kind != "read"):
                problems.append("the failed stream's record is wrong")
            self.row(f"refused start, stderr {kind}", run, problems)

    def event_checker(self) -> None:
        """events() itself: one event per line, LF at its end, nothing else."""
        event = json.dumps({"seq": 1, "event": "error"})
        for name, text, count in (("one line", event + "\n", 1), ("nothing", "", 0), ("U+2028 as the line end", event + "\u2028", 0),
                                  ("an empty line", event + "\n\n", 0), ("no line end", event, 0)):
            self.verdict(f"event checker, {name}", [] if len(self.events(text)) == count else [f"expected {count} events"])

    def before_main(self, logged: str) -> None:
        """Linux: a library writes to stderr before main(), more than any pipe holds, or just before a worker's start is refused;
        or to both streams; or where no file in memory can be made."""
        library = self.compile("early.c", EARLY_WRITER, "cc", "-shared", "-fPIC")
        pairs = {"LD_PRELOAD": str(library), "EARLY_PAIRS": "3"}
        helped = ["--batch", "--help", "--log", "{log}"]
        run = self.check("early text on both streams, one pipe", helped, 0, log_body=self.help, trace=None, err="same", environment=pairs)
        if "E\nO\n" * 3 not in run.out:
            self.verdict("early text on both streams, one pipe, the reader", ["not in the order it was written"], got=run.out[:200])
        for kind, reason in (("gone", "broken_pipe"), ("full", "backpressure")):
            self.check(f"early text, stdout's reader {kind}", helped, 0, log_body=self.help, trace=f"stream=stdout reason={reason}",
                       out=kind, environment=pairs)
        launcher = self.compile("no_memory_file.c", NO_MEMORY_FILE, "cc")
        refused_file = {"EARLY_LIBRARY": str(library), "EARLY_BYTES": "1"}
        for kind in ("gone", "full"):
            self.check(f"no file in memory, reader {kind}", ["--batch", "--log", "{log}"], 2, log_body=logged, err=kind,
                       trace=("stream=stderr reason=setup_failed", "stream=stdout reason=setup_failed"),  # stdout, a pipe too, had no file either
                       environment=refused_file, through=launcher)
            self.check(f"no file in memory, both on one pipe, reader {kind}", ["--batch", "--log", "{log}"], 2, log_body=logged, out=kind,
                       err="same", trace="stream=stdout+stderr reason=setup_failed", environment=refused_file, through=launcher)
        bare = self.compile("no_null_device.c", NO_NULL_DEVICE, "cc", "-shared", "-fPIC")
        for out, err, trace in (("gone", "read", ("stream=stderr reason=setup_failed", "stream=stdout reason=setup_failed")),
                                ("gone", "same", "stream=stdout+stderr reason=setup_failed")):
            name = f"no null device either, stdout gone, stderr {err}"
            said = self.base / f"early-result-{err}.txt"
            self.check(name, helped, 0, log_body=self.help, trace=trace, out=out, err=err,
                       environment={"LD_PRELOAD": str(bare), "EARLY_INPUT": str(Path(__file__).resolve()), "EARLY_RESULT": str(said)})
            result = said.read_text("utf-8") if said.is_file() else "nothing"
            self.verdict(f"{name}, the library's file", [] if result.endswith(" y\n") and int(result[:2]) > 2 else ["it was closed or took a console's number"],
                         got=result)
        for name, err, size, trace in (("early text", "read", 1048577, None), ("early text, reader full", "full", 1048577, "stream=stderr reason=backpressure")):
            run = self.check(name, ["--batch", "--log", "{log}"], 2, log_body=logged, trace=trace, err=err,
                             environment={"LD_PRELOAD": str(library), "EARLY_BYTES": str(size)})
            if err == "read" and (run.err.count("e" * 4095 + "\n") != size // 4096 or not run.err.endswith(logged)):
                self.verdict(name + ", the reader", ["it did not get all of it"], got=len(run.err))
        refused = self.check("a session leader is no worker", ["--batch"], 131, log_body=None, trace=None, leads_session=True,
                             environment={"LD_PRELOAD": str(library), "EARLY_BYTES": "819200", "MLVAPP_BATCH_PARENT_PID": str(os.getpid())})
        if refused.err.count("e" * 4095 + "\n") != 200:
            self.verdict("a session leader is no worker, the reader", ["it did not get all of it"], got=len(refused.err))

    def all(self) -> int:
        self.event_checker()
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
        self.no_file_at_all()
        if POSIX:
            lock = {"MLVAPP_BATCH_PARENT_PID": str(os.getpid()), "MLVAPP_BATCH_WORKER_LOCK": "/no/such/folder/w.lock"}
            self.check("worker lock exit stderr gone", ["--batch"], 131, log_body=None, err="gone", environment=lock,
                       trace="stream=stderr reason=broken_pipe")
            self.no_file()
            self.refused_start()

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
        if POSIX:
            self.few_descriptors()
        if sys.platform == "darwin":
            self.shared_pipe()
        if sys.platform.startswith("linux"):
            self.before_main(logged)
        print(json.dumps({"rows": self.count, "red": self.red, "platform": sys.platform}), flush=True)
        return 1 if self.red else 0

    @staticmethod
    def events(text: str) -> list[dict[str, object]]:
        """Every event without its clock; [] when a line is no event or not ended by LF (CRLF is LF by now), or the sequence has a hole."""
        lines = text.split("\n")
        if lines.pop():
            return []
        try:
            events = [json.loads(line) for line in lines]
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
