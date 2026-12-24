"""CI-FLAKE-STAGE-TIMING-RECORD-INTERLEAVE-1 r2 (sol key r1 blocker): opening the stage-timing log never waits.

src/debug/StageTiming.h tries a named log that did not open again on the next record, on the thread that makes the frame.
When that name has become a FIFO that no process reads, POSIX fopen(path, "a") waits for a reader, and the frame waits with
it. These tests compile the real header into a small program and run it. They need POSIX FIFOs, so they run in the hosted
ubuntu shards (Repo Hygiene Python) and skip on Windows, where the header still calls fopen. No hosted job runs the
pipeline or console suite on Linux or macOS, so a test there would never run.
"""
import os
from pathlib import Path
import shlex
import shutil
import stat
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "src/debug/StageTiming.h"

# The language modes the header is compiled in: lj92's standalone tools (-std=c99, which hides fdopen), the app's C files
# on Linux (-std=gnu99) and every C++ file.
MODES = {"c99": ["-std=c99"], "gnu99": ["-std=gnu99"], "c++17": ["-x", "c++", "-std=c++17"]}

# A child that blocks is killed after this long: a regression fails, it does not hang the shard.
KILL_AFTER_SECONDS = 60
# The control below is expected to block, so it is given less.
CONTROL_KILL_AFTER_SECONDS = 5

RECORD = "[mlv-stage-timing] frame=%d stage=%s ms=1.000\n"

# Each argument is a shell command that runs before the next record. Plain C, so -std=c99 hides nothing it uses.
RECORDS_DRIVER = r"""
#include "debug/StageTiming.h"
int main(int argc, char ** argv)
{
    mlv_stage_timing_note_elapsed("first", 0, 1.0);
    for (int i = 1; i < argc; ++i)
    {
        if (system(argv[i]) != 0) return 2;
        fprintf(stderr, "step %d done\n", i);
        fflush(stderr);
        mlv_stage_timing_note_elapsed("later", (uint64_t)i, 1.0);
    }
    return 0;
}
"""

# The header's own open, fcntl and fdopen calls go through these wrappers, so each one can be made to fail. Exit 0 = as
# expected; any other code names the check that failed.
FAULTS_DRIVER = r"""
#include <errno.h>
#include <fcntl.h>
#include <omp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char * g_fail = "";
static int g_fd = -1;

static int test_open(const char * path, int flags, int mode)
{
    g_fd = open(path, flags, mode);
    return g_fd;
}
static int test_fcntl(int fd, int command, ...)
{
    va_list arguments;
    va_start(arguments, command);
    const int value = command == F_SETFL ? va_arg(arguments, int) : 0;
    va_end(arguments);
    if (strcmp(g_fail, command == F_SETFL ? "setfl" : "getfl") == 0) { errno = EINVAL; return -1; }
    return command == F_SETFL ? fcntl(fd, command, value) : fcntl(fd, command);
}
static FILE * test_fdopen(int fd, const char * mode)
{
    if (strcmp(g_fail, "fdopen") == 0) { errno = ENOMEM; return NULL; }
    return fdopen(fd, mode);
}
#define open(path, flags, mode) test_open(path, flags, mode)
#define fcntl(...) test_fcntl(__VA_ARGS__)
#define fdopen(fd, mode) test_fdopen(fd, mode)
#include "debug/StageTiming.h"
#undef open
#undef fcntl
#undef fdopen

int main(int argc, char ** argv)
{
    if (argc != 3) return 10;
    g_fail = argv[2];
    FILE * log = mlv_stage_timing_open_log(argv[1]);
    if (g_fd < 0) return 11;                                  /* the wrapped open was not reached */
    const int flags = fcntl(g_fd, F_GETFL);
    if (strcmp(g_fail, "none") != 0)
    {
        if (log) return 12;
        return flags == -1 && errno == EBADF ? 0 : 13;        /* 13: the descriptor leaked */
    }
    if (!log) return 14;
    if (flags == -1 || (flags & O_NONBLOCK)) return 15;       /* writes must wait, as fopen's do */
    if (!(flags & O_APPEND) || (flags & O_ACCMODE) != O_WRONLY) return 16;
    return fclose(log) == 0 ? 0 : 17;
}
"""


@unittest.skipUnless(hasattr(os, "mkfifo"), "needs POSIX FIFOs; the hosted ubuntu shards run this")
class StageTimingLateFifoTests(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = Path(scratch.name)
        self.folder = self.scratch / "not-there-yet"
        self.log = self.folder / "stage.log"
        self.make_fifo = "mkdir %s && mkfifo %s" % (shlex.quote(str(self.folder)), shlex.quote(str(self.log)))

    def _build(self, source: str, mode: str, include: Path = ROOT / "src") -> Path:
        compiler = shutil.which("gcc") or shutil.which("cc")
        if compiler is None:
            if os.environ.get("CI") or os.environ.get("GITHUB_ACTIONS"):
                self.fail("no C compiler on PATH (gcc, cc): a CI job must run this test, not skip it")
            self.skipTest("no C compiler on PATH")
        driver = self.scratch / "driver.c"
        driver.write_text(source, encoding="utf-8")
        exe = self.scratch / "driver"
        built = subprocess.run(
            [compiler, *MODES[mode], "-Wall", "-Werror", "-fopenmp", "-I", str(include), str(driver), "-o", str(exe)],
            capture_output=True, text=True, timeout=240, check=False)
        self.assertEqual(0, built.returncode, built.stderr)
        return exe

    def _run(self, exe: Path, *steps: str, seconds: float = KILL_AFTER_SECONDS) -> "tuple[int | None, str]":
        """Exit code (None when the child was killed at the limit) and everything it wrote to stderr."""
        environ = dict(os.environ, MLVAPP_STAGE_TIMING="1", MLVAPP_STAGE_TIMING_FILE=str(self.log))
        errors = self.scratch / "stderr.txt"
        with errors.open("wb") as sink:
            try:
                code = subprocess.run([str(exe), *steps], env=environ, stdin=subprocess.DEVNULL, stdout=sink, stderr=sink,
                                      umask=0o027, timeout=seconds, check=False).returncode
            except subprocess.TimeoutExpired:
                code = None
        return code, errors.read_text(encoding="utf-8")

    def test_a_log_that_becomes_a_fifo_without_a_reader_does_not_hold_the_writer(self) -> None:
        """The folder is missing at record 0. At record 1 the name is a FIFO nobody reads: the record goes to stderr. At
        record 2 the name is a file that already has a line: the record is appended to it."""
        make_file = "rm %s && echo kept > %s" % ((shlex.quote(str(self.log)),) * 2)
        for mode in MODES:
            with self.subTest(mode=mode):
                exe = self._build(RECORDS_DRIVER, mode)
                code, errors = self._run(exe, self.make_fifo, make_file)
                self.assertEqual(0, code, "None = still waiting after %d s. stderr:\n%s" % (KILL_AFTER_SECONDS, errors))
                self.assertEqual(RECORD % (0, "first") + "step 1 done\n" + RECORD % (1, "later") + "step 2 done\n", errors)
                self.assertEqual("kept\n" + RECORD % (2, "later"), self.log.read_text(encoding="utf-8"))
                shutil.rmtree(self.folder)

    def _reader_steps(self) -> "tuple[str, str]":
        """Step 1 makes the FIFO with a reader that is open before the step ends (3<> opens without waiting, and the sleep
        keeps that descriptor). Step 2 ends the reader. The sleep outlives the child, which is killed at its limit."""
        pid = shlex.quote(str(self.scratch / "reader.pid"))
        return ("%s && { sleep %d & echo $! > %s; } 3<> %s" % (self.make_fifo, 2 * KILL_AFTER_SECONDS, pid,
                                                               shlex.quote(str(self.log))),
                "kill $(cat %s)" % pid)

    def test_a_log_that_becomes_a_fifo_with_a_reader_is_not_taken(self) -> None:
        """(adversary 4f1544b4:A1) After a failed open the retry must not take a FIFO: when its reader leaves, the next
        record ends the process with SIGPIPE, and a reader that stops reading holds the writer."""
        for mode in MODES:
            with self.subTest(mode=mode):
                exe = self._build(RECORDS_DRIVER, mode)
                code, errors = self._run(exe, *self._reader_steps())
                self.assertEqual(0, code, errors)
                self.assertEqual(RECORD % (0, "first") + "step 1 done\n" + RECORD % (1, "later") + "step 2 done\n"
                                 + RECORD % (2, "later"), errors)
                shutil.rmtree(self.folder)

    def _build_mutant(self, old: str, new: str) -> Path:
        text = HEADER.read_text(encoding="utf-8")
        self.assertEqual(1, text.count(old))
        (self.scratch / "debug").mkdir()
        (self.scratch / "debug/StageTiming.h").write_text(text.replace(old, new), encoding="utf-8")
        return self._build(RECORDS_DRIVER, "gnu99", include=self.scratch)

    def test_control_the_plain_fopen_of_59b8e282_waits_on_that_fifo(self) -> None:
        """The same program with the header's open put back to fopen(path, "a") is still inside record 1 when it is killed,
        so the first test does create the state that blocks."""
        exe = self._build_mutant("? mlv_stage_timing_open_log(path) : stderr;", '? fopen(path, "a") : stderr;')
        code, errors = self._run(exe, self.make_fifo, seconds=CONTROL_KILL_AFTER_SECONDS)
        self.assertIsNone(code, errors)
        self.assertEqual(RECORD % (0, "first") + "step 1 done\n", errors)

    def test_control_a_retry_that_takes_any_file_takes_the_fifo(self) -> None:
        """The same for the second test: without the regular-file rule, record 1 goes into the FIFO and not to stderr."""
        exe = self._build_mutant("S_ISREG(info.st_mode)", "1")
        make_fifo_with_reader, end_reader = self._reader_steps()
        code, errors = self._run(exe, make_fifo_with_reader)
        subprocess.run(["sh", "-c", end_reader], timeout=KILL_AFTER_SECONDS, check=True)
        self.assertEqual(0, code, errors)
        self.assertEqual(RECORD % (0, "first") + "step 1 done\n", errors)

    def test_a_log_the_header_creates_has_the_mode_of_any_new_file(self) -> None:
        self.folder.mkdir()
        other = self.folder / "other"
        code, errors = self._run(self._build(RECORDS_DRIVER, "c99"), "echo > %s" % shlex.quote(str(other)))
        self.assertEqual((0, "step 1 done\n"), (code, errors))
        self.assertEqual(RECORD % (0, "first") + RECORD % (1, "later"), self.log.read_text(encoding="utf-8"))
        # the shell creates its file with 0666 too, under the same umask and folder
        self.assertEqual(oct(stat.S_IMODE(other.stat().st_mode)), oct(stat.S_IMODE(self.log.stat().st_mode)))

    def test_a_failed_step_closes_the_descriptor_and_a_good_open_waits_on_writes(self) -> None:
        for mode in ("gnu99", "c++17"):
            exe = self._build(FAULTS_DRIVER, mode)
            for fail in ("none", "getfl", "setfl", "fdopen"):
                with self.subTest(mode=mode, fail=fail):
                    done = subprocess.run([str(exe), str(self.scratch / "faults.log"), fail], stdin=subprocess.DEVNULL,
                                          capture_output=True, text=True, timeout=KILL_AFTER_SECONDS, check=False)
                    self.assertEqual(0, done.returncode, done.stderr)


if __name__ == "__main__":
    unittest.main()
