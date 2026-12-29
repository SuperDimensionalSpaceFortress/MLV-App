"""CI-FLAKE-STAGE-TIMING-RECORD-INTERLEAVE-1 (sol key r1 blocker): a log that did not open does not hold a later record.

src/debug/StageTiming.h tries a named log once per translation unit, as fopen(path, "a"). A header that tries it again on the
next record can wait there: when the name has become a FIFO that no process reads, that open waits for a reader, and the
thread that makes the frame waits with it. These tests compile the real header into a small program and run it. They need
POSIX FIFOs, so they run in the hosted ubuntu shards (Repo Hygiene Python) and skip on Windows. No hosted job runs the
pipeline or console suite on Linux or macOS, so a test there would never run.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "src/debug/StageTiming.h"

# The language modes the header is compiled in: lj92's standalone tools (-std=c99), the app's C files on Linux (-std=gnu99)
# and every C++ file.
MODES = {"c99": ["-std=c99"], "gnu99": ["-std=gnu99"], "c++17": ["-x", "c++", "-std=c++17"]}

# A child that blocks is killed after this long: a regression fails, it does not hang the shard.
KILL_AFTER_SECONDS = 60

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


@unittest.skipUnless(hasattr(os, "mkfifo"), "needs POSIX FIFOs; the hosted ubuntu shards run this")
class StageTimingLateFifoTests(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = Path(scratch.name)
        self.folder = self.scratch / "not-there-yet"
        self.log = self.folder / "stage.log"

    def _build(self, mode: str, include: Path = ROOT / "src") -> Path:
        compiler = shutil.which("gcc") or shutil.which("cc")
        if compiler is None:
            if os.environ.get("CI") or os.environ.get("GITHUB_ACTIONS"):
                self.fail("no C compiler on PATH (gcc, cc): a CI job must run this test, not skip it")
            self.skipTest("no C compiler on PATH")
        driver = self.scratch / "driver.c"
        driver.write_text(RECORDS_DRIVER, encoding="utf-8")
        exe = self.scratch / "driver"
        built = subprocess.run(
            [compiler, *MODES[mode], "-Wall", "-Werror", "-fopenmp", "-I", str(include), str(driver), "-o", str(exe)],
            capture_output=True, text=True, timeout=240, check=False)
        self.assertEqual(0, built.returncode, built.stderr)
        return exe

    def _run(self, exe: Path, *steps: str) -> "tuple[int | None, str]":
        """Exit code (None when the child was killed at the limit) and everything it wrote to stderr."""
        environ = dict(os.environ, MLVAPP_STAGE_TIMING="1", MLVAPP_STAGE_TIMING_FILE=str(self.log))
        errors = self.scratch / "stderr.txt"
        with errors.open("wb") as sink:
            try:
                code = subprocess.run([str(exe), *steps], env=environ, stdin=subprocess.DEVNULL, stdout=sink, stderr=sink,
                                      timeout=KILL_AFTER_SECONDS, check=False).returncode
            except subprocess.TimeoutExpired:
                code = None
        return code, errors.read_text(encoding="utf-8")

    def test_a_fifo_that_appears_after_the_failed_open_does_not_hold_the_writer(self) -> None:
        """The folder is missing at record 0. At record 1 the name is a FIFO nobody reads, and at record 2 a file. The unit
        settled on stderr at record 0, so all three records go there and the file keeps its own text."""
        folder, log = shlex.quote(str(self.folder)), shlex.quote(str(self.log))
        for mode in MODES:
            with self.subTest(mode=mode):
                code, errors = self._run(self._build(mode), f"mkdir {folder} && mkfifo {log}", f"rm {log} && echo kept > {log}")
                self.assertEqual(0, code, "None = still waiting after %d s. stderr:\n%s" % (KILL_AFTER_SECONDS, errors))
                self.assertEqual(RECORD % (0, "first") + "step 1 done\n" + RECORD % (1, "later") + "step 2 done\n"
                                 + RECORD % (2, "later"), errors)
                self.assertEqual("kept\n", self.log.read_text(encoding="utf-8"))
                shutil.rmtree(self.folder)

    def test_control_a_unit_that_does_not_settle_opens_that_fifo(self) -> None:
        """The same program with a header that forgets its settled stream tries the log again at record 1, so the test above
        does put a FIFO where such a header opens it. This test holds the FIFO's read end, so that open returns and the
        record is in the FIFO; with no reader it would wait."""
        text = HEADER.read_text(encoding="utf-8")
        settled = "static FILE * settled = NULL;"
        self.assertEqual(1, text.count(settled))
        (self.scratch / "debug").mkdir()
        (self.scratch / "debug/StageTiming.h").write_text(text.replace(settled, "FILE * settled = NULL;"), encoding="utf-8")
        ready = self.scratch / "ready"
        ready.mkdir()
        os.mkfifo(ready / self.log.name)
        reader = os.open(ready / self.log.name, os.O_RDONLY | os.O_NONBLOCK)
        self.addCleanup(os.close, reader)
        code, errors = self._run(self._build("gnu99", include=self.scratch),
                                 "mv %s %s" % (shlex.quote(str(ready)), shlex.quote(str(self.folder))))
        self.assertEqual((0, RECORD % (0, "first") + "step 1 done\n"), (code, errors))
        self.assertEqual((RECORD % (1, "later")).encode(), os.read(reader, 4096))


if __name__ == "__main__":
    unittest.main()
