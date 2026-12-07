"""Tests for BENCH-CLOCKS-POWER-LOG-1: the opt-in per-leg CPU clocks / power sampler for venue legs (generatorArgs.clocksPower -> -ClocksPower).

WHAT IS PINNED
  * C1 byte identity, from this tree only: a copy of the generator with its one seam ($clocksPowerEmit) turned off emits, given -ClocksPower, the job
    without it, and a job without -ClocksPower carries no sampler text; stripping the bracketed regions gives the plain job back, with or without -UtilSample;
  * C2 presence: the five bracketed regions are there exactly once each, start ONE typeperf process per leg (never a process per sample: the only
    Process.Start calls are Start-ClocksPowerCpu and the bounded pre-launch read, outside any loop), and start after the pre-launch PresentMon stop sites;
    r10: no GPU (nvidia-smi) collection at all, and the block says `gpu: not collected (BENCH-GPU-CLOCKS-FLUSH-1)`;
  * C3 anchors: a template that lost the measured launch line (or its done line) is the typed DUAL_VENUE_CLOCKS_POWER_ANCHOR_MISSING refusal;
  * C4 the pure parser and summary ([N/A] never zero, a torn last row, rows outside the Play window, host-local time to UTC, a
    typeperf header read by counter name, a blank counter read), lifted from the generator by AST;
  * C5 fail open: a missing typeperf, a source that is not on the host and a platform read that throws each give a typed
    UNAVAILABLE(reason) and never throw, never zero;
  * C6 forwarding: Invoke-VenueLeg passes ClocksPower only for a JSON true, never for "true", false or absent, and the interval only as an integer;
  * C7 schema: generatorArgs.clocksPower is a boolean and clocksPowerIntervalMs a bounded integer; the boolean list the runner guards matches the schema.
No test launches MLVApp (owner rule 2026-10-11): the generator only writes job text, and the runner runs against stubs.
"""

from __future__ import annotations

import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.synthetic_mlv import FRAMES_30S_AT_23976, write_synthetic_mlv
from tools.repo_hygiene.test_dual_venue_evidence import (
    DV,
    FIXTURE_IDS,
    GENERATOR,
    MLV_EXT,
    ROOT,
    RunnerHarness,
    git,
    lf,
    requires_windows_pwsh,
    run_pwsh,
    run_pwsh_many,
)

SEAM_ON = re.compile(r"(?m)^\$clocksPowerEmit = \[bool\]\$ClocksPower(?=\r?$)")
SEAM_OFF = "$clocksPowerEmit = $false"
OPEN = "# BENCH-CLOCKS-POWER-LOG-1 >>>"
CLOSE = "# BENCH-CLOCKS-POWER-LOG-1 <<<"
UTIL_OPEN = "# CUDA-HEADROOM-UTIL-SAMPLER-1 >>>"
UTIL_CLOSE = "# CUDA-HEADROOM-UTIL-SAMPLER-1 <<<"
REGIONS = 5
# r2 pass 2 (adversary 55568951 A3/A7): the start region sits before the FIRST keep-alive checkpoint, which precedes PresentMon's start
GUARD_LINE = "$keepAliveHealthAtMeasurementStart = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $displayWakeKeepAlive -RequireSuccessSoFar"
BEFORE_LAUNCH_GUARD_LINE = "$keepAliveHealthBeforeSmokeLaunch = Get-AttrCudaDisplayWakeKeepAliveHealth -Handle $displayWakeKeepAlive"
PRESENTMON_START_LINE = "$presentMonProc = Start-PresentMonCapture $presentMonPath"
STAMP_LINE = "$smokeLaunchedAtUtc = (Get-Date).ToUniversalTime()"
LAUNCH_LINE = "Write-JobTrace 'step smoke-launch start (app launch + load + playback)'"
DONE_LINE = 'Write-JobTrace "step smoke-launch done rc=$smokeRc"'
CUDA_SHAPE = ["-Backend", "cuda", "-ScaleFactor", "1", "-ExpectedScaleRequest", "1", "-DisplayMode", "windowed", "-TelemetryArm", "LIGHT",
              "-CpuQuiescenceThresholdPercent", "95", "-ForceLookAssist", "-LookPaceLeg", "-LookFlavor", "cinematic", "-SwapInterval", "0",
              "-Unpaced", "-PresentTrace"]
CPU_SHAPE = ["-Backend", "cpu", *CUDA_SHAPE[2:]]


def region_re(open_: str, close: str) -> re.Pattern[str]:
    return re.compile(r"(?ms)^[ \t]*" + re.escape(open_) + r"\n.*?^[ \t]*" + re.escape(close) + r"\n")


def strip_regions(text: str, *pairs: tuple[str, str]) -> str:
    out = lf(text)
    for o, c in pairs:
        out = region_re(o, c).sub("", out)
    return out


@requires_windows_pwsh
class ClocksPowerGeneratorTests(unittest.TestCase):
    """Runs the generator for real against a sparse clone with header-only ~30 s fixtures (the device test_dual_venue_evidence uses)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-")
        cls.tmp = Path(cls._tmp.name)
        cls.head = git("rev-parse", "HEAD")
        cls.repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(cls.repo)], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(cls.repo), "checkout", "-q", cls.head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(cls.repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        source = GENERATOR.read_bytes().decode("utf-8")
        cls.seam_sites = len(SEAM_ON.findall(source))

        def tree_copy(name: str, text: str) -> Path:
            root = cls.tmp / name
            for part in ("profiling", "gates"):
                shutil.copytree(ROOT / "tools" / part, root / "tools" / part, ignore=shutil.ignore_patterns("__pycache__"))
            out = root / GENERATOR.relative_to(ROOT)
            out.write_bytes(text.encode("utf-8"))
            return out

        cls.off_generator = tree_copy("seam-off", SEAM_ON.sub(lambda _m: SEAM_OFF, source))
        # r3 (advisory aac4c53a A9): the copy that lost the start region's anchor, the FIRST keep-alive checkpoint line (no longer the launch line)
        cls.no_guard = tree_copy("no-guard", source.replace(GUARD_LINE, GUARD_LINE.replace("$keepAliveHealthAtMeasurementStart =", "$keepAliveHealthAtMeasurementStart  ="), 1))
        cls.no_done = tree_copy("no-done", source.replace(DONE_LINE, 'Write-JobTrace "step smoke-launch finished rc=$smokeRc"', 1))
        requests: list[tuple[str, Path, list[str]]] = [
            ("default", GENERATOR, []), ("cuda", GENERATOR, CUDA_SHAPE), ("cpu", GENERATOR, CPU_SHAPE),
            ("cp-default", GENERATOR, ["-ClocksPower"]), ("cp-cuda", GENERATOR, [*CUDA_SHAPE, "-ClocksPower"]),
            ("cp-cpu", GENERATOR, [*CPU_SHAPE, "-ClocksPower"]),
            ("cp-cuda-warm", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerWarmup", "-ClocksPowerIntervalMs", "2000"]),
            ("us-cuda", GENERATOR, [*CUDA_SHAPE, "-UtilSample"]), ("us-cp-cuda", GENERATOR, [*CUDA_SHAPE, "-UtilSample", "-ClocksPower"]),
            ("off-cuda", cls.off_generator, CUDA_SHAPE), ("off-cp-cuda", cls.off_generator, [*CUDA_SHAPE, "-ClocksPower"]),
            ("no-guard", cls.no_guard, [*CUDA_SHAPE, "-ClocksPower"]), ("no-done", cls.no_done, [*CUDA_SHAPE, "-ClocksPower"]),
            ("no-guard-plain", cls.no_guard, CUDA_SHAPE),
            ("bad-interval", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerIntervalMs", "100"]),
            # r2 (adversary 0ee76eb4 A8): the adversary's three fractional intervals, and a whole double that binds as itself
            ("frac-low", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerIntervalMs", "249.6"]),
            ("frac-mid", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerIntervalMs", "1000.4"]),
            ("frac-high", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerIntervalMs", "5000.4"]),
            ("whole-double", GENERATOR, [*CUDA_SHAPE, "-ClocksPower", "-ClocksPowerIntervalMs", "250.0"]),
        ]
        commands = []
        cls.out = {}
        for key, script, extra in requests:
            out = cls.tmp / f"{key}.job.ps1"
            cls.out[key] = out
            commands.append(["-File", str(script), "-SourceCommit", cls.head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0],
                             "-FixtureSha256", "cd" * 32, "-RepoRoot", str(cls.repo), "-OutFile", str(out), *extra])
        cls.proc = dict(zip([k for k, _s, _e in requests], run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_text(encoding="utf-8")

    def test_c1_the_seam_carries_every_emission_and_a_plain_job_has_no_sampler_text(self) -> None:
        self.assertEqual(self.seam_sites, 1, "the one seam $clocksPowerEmit = [bool]$ClocksPower")
        for shape in ("cuda",):
            on, off, plain = self.job(f"cp-{shape}"), self.job(f"off-cp-{shape}"), self.job(shape)
            self.assertNotEqual(on, plain)
            self.assertEqual(lf(off), lf(plain), "with the seam off, -ClocksPower emits the job without it")
        for key in ("default", "cuda", "cpu", "us-cuda"):
            text = self.job(key).lower()
            for token in ("clocks-power", "clocks_power", "bench-clocks", "typeperf", "gpu-clocks.csv", "cpu-clocks.csv", "clockspower"):
                self.assertNotIn(token, text, f"{key} carries {token} without -ClocksPower")

    def test_c1_stripping_the_regions_gives_the_plain_job(self) -> None:
        self.assertEqual(strip_regions(self.job("cp-cuda"), (OPEN, CLOSE)), lf(self.job("cuda")))
        self.assertEqual(strip_regions(self.job("cp-cpu"), (OPEN, CLOSE)), lf(self.job("cpu")))

    def test_r2_a3_clocks_power_and_util_sample_are_refused_together(self) -> None:
        """adversary 0ee76eb4 A3 (design call): the util samplers start right before the launch line, beside a surviving clocks preflight child; the two
        switches are refused together (here and in the runner's shape check), and the util-only job carries no clocks text."""
        proc = self.proc["us-cp-cuda"]
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("DUAL_VENUE_CLOCKS_POWER_WITH_UTIL_SAMPLE", proc.stdout + proc.stderr)
        self.assertFalse(self.out["us-cp-cuda"].exists(), "no job is written for the refused pair")
        self.assertNotIn(OPEN, self.job("us-cuda"))

    def test_r2_a8_a_fractional_interval_is_refused_never_rounded(self) -> None:
        for key in ("frac-low", "frac-mid", "frac-high"):
            with self.subTest(key=key):
                proc = self.proc[key]
                self.assertNotEqual(proc.returncode, 0, f"{key} bound as a rounded whole number")
                self.assertIn("ClocksPowerIntervalMs", proc.stdout + proc.stderr)
                self.assertFalse(self.out[key].exists())
        self.assertIn("DUAL_VENUE_CLOCKS_POWER_INTERVAL", self.proc["frac-mid"].stdout + self.proc["frac-mid"].stderr, "1000.4 is in range, so the whole-number check refuses it")
        self.assertIn("$clocksPowerIntervalMs = [int]250\n", lf(self.job("whole-double")), "a whole double is that whole number")

    def test_r2_a2_the_start_region_runs_before_both_keep_alive_checkpoints_presentmon_and_the_launch_stamp(self) -> None:
        """adversary 0ee76eb4 A2: up to 20 s of preflight sat after the keep-alive guard and the launch stamp. Pass 2 (adversary 55568951 A3/A7): the typeperf
        start sat there too (a lock recorded while it started went unseen), and the preflight ran after PresentMon started (spending its capture ceiling). The
        ONE start region (preflight, first clock capture, typeperf start) now ends right before the FIRST keep-alive checkpoint, before PresentMon's start,
        the before-launch checkpoint and the launch stamp."""
        text = lf(self.job("cp-cuda"))
        regions = [(m.start(), m.end(), m.group(0)) for m in region_re(OPEN, CLOSE).finditer(text)]
        guard = text.index(GUARD_LINE)
        self.assertEqual(text.count(GUARD_LINE), 1)
        start = [r for r in regions if "step clocks-power start gpu=not-collected" in r[2]]
        self.assertEqual(len(start), 1)
        self.assertIn("Invoke-ClocksPowerPreflight $clocksPowerPreWatch", start[0][2])
        self.assertEqual(start[0][1], guard, "the start region ends right before the first keep-alive checkpoint")
        for later in (PRESENTMON_START_LINE, BEFORE_LAUNCH_GUARD_LINE, STAMP_LINE, LAUNCH_LINE):
            self.assertEqual(text.count(later), 1, later)
            self.assertLess(guard, text.index(later), f"before {later}")
        # every exit between the start and the launch (session locked, keep-alive failed, PresentMon refused) leaves through the outer finally, whose region
        # stops typeperf and releases the published file's hold
        fin = [r for r in regions if "variable:clocksPowerStopped" in r[2]]
        self.assertEqual(len(fin), 1)
        self.assertIn("$clocksPowerPubHold.Dispose()", fin[0][2])

    def test_c2_five_regions_one_process_and_no_gpu_sampler(self) -> None:
        text = lf(self.job("cp-cuda"))
        self.assertEqual(len(region_re(OPEN, CLOSE).findall(text)), REGIONS)
        self.assertEqual(text.count(OPEN), REGIONS)
        self.assertEqual(text.count(CLOSE), REGIONS)
        for token in ("nvidia-smi", "--query-gpu", "gpu-clocks.csv", "Start-UtilSampleGpu", "Start-ClocksPowerGpu", "clocksPowerGpu"):
            self.assertNotIn(token, text, f"the -ClocksPower job starts no GPU sampler and carries no GPU text: {token}")
        self.assertGreaterEqual(text.count("cpu-clocks.csv"), 1)
        # one sampler process per leg: Process.Start only inside Start-ClocksPowerCpu (called once) and the bounded pre-launch read, never in a loop
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        self.assertEqual(len(re.findall(r"\[Diagnostics\.Process\]::Start\(", body)), 2, "Start-ClocksPowerCpu's typeperf and Invoke-ClocksPowerBounded's one short read (adversary de9ca8e7 A2), nothing else")
        self.assertEqual(len(re.findall(r"Start-ClocksPowerCpu ", body)), 1)
        self.assertNotRegex(body, r"(?is)\b(?:foreach|while|for)\b[^{]*\{[^}]*Start-ClocksPowerCpu")
        self.assertIn("step clocks-power start gpu=not-collected", text)
        # starts before the measured launch and after the keep-alive / session-locked PresentMon stop sites, stops right after the done line
        launch = text.index(LAUNCH_LINE)
        first_open = text.index(OPEN)
        self.assertLess(first_open, launch)
        self.assertLess(text.index(DONE_LINE), text.index(OPEN, launch))
        self.assertIn("step clocks-power start", text)
        self.assertIn("step clocks-power stop", text)

    def test_c2_the_warm_up_mark_and_the_interval_reach_the_job(self) -> None:
        text = lf(self.job("cp-cuda-warm"))
        self.assertIn("$clocksPowerWarmup = $true", text)
        self.assertIn("$clocksPowerIntervalMs = [int]2000", text)
        plain = lf(self.job("cp-cuda"))
        self.assertIn("$clocksPowerWarmup = $false", plain)
        self.assertIn("$clocksPowerIntervalMs = [int]1000", plain)

    def test_c2_the_summary_gains_the_block_and_the_status_scalar(self) -> None:
        text = lf(self.job("cp-cuda"))
        self.assertRegex(text, r"(?m)^    clocksPowerStatus = \$clocksPowerBlock\['status'\]$")
        self.assertRegex(text, r"(?m)^    clocksPower = \$clocksPowerBlock$")

    def test_a1_the_job_carries_the_clock_witness_and_hands_it_to_both_summaries(self) -> None:
        text = lf(self.job("cp-cuda"))
        for name in ("Get-ClocksPowerClockWhy", "Get-ClocksPowerNetStepMs"):
            self.assertEqual(len(re.findall(r"(?m)^function " + re.escape(name) + r"\b", text)), 1, f"{name} is spliced into the job once")
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        # the (UtcNow, monotonic) pair is read at the end of the start region and again at the start of the stop region
        self.assertGreaterEqual(len(re.findall(r"\[(?:System\.)?Diagnostics\.Stopwatch\]::GetTimestamp\(\)", body)), 2, "two (wall, monotonic) captures bracket the window")
        self.assertIn("Get-ClocksPowerNetStepMs", body)
        for summary, parsed in (("Get-ClocksPowerCpuSummary", "$clocksPowerCpuParsed"),):
            calls = [ln for ln in body.splitlines() if re.search(r"\b" + summary + r"\b", ln) and parsed in ln]
            self.assertEqual(len(calls), 1, f"{summary} is called once with the parsed rows")
            self.assertTrue(calls[0].rstrip().endswith("$clocksPowerClockCheck"), f"{summary} gets the clock check as its 5th argument: {calls[0].strip()}")

    def test_a2_no_pre_launch_read_is_unbounded(self) -> None:
        text = lf(self.job("cp-cuda"))
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        self.assertNotRegex(body, r"&\s*powercfg", "powercfg is read through Invoke-ClocksPowerBounded")
        self.assertNotRegex(body, r"&\s*\$TypeperfPath", "typeperf -qx is read through Invoke-ClocksPowerBounded")
        cim = [ln for ln in body.splitlines() if "Get-CimInstance" in ln]
        self.assertTrue(cim, "the platform read queries CIM")
        for ln in cim:
            self.assertIn("-OperationTimeoutSec", ln, f"a CIM query that can wait forever: {ln.strip()}")
        self.assertGreaterEqual(len(re.findall(r"Invoke-ClocksPowerBounded [\$']", body)), 2, "powercfg and the Energy Meter listing each go through it")

    def test_r6_a1_the_job_takes_bracketed_captures_and_builds_the_check_from_them(self) -> None:
        text = lf(self.job("cp-cuda"))
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        self.assertEqual(len(re.findall(r"(?m)^function Get-ClocksPowerClockCapture\b", text)), 1)
        self.assertEqual(len(re.findall(r"(?m)^function Get-ClocksPowerClockCheck\b", text)), 1)
        self.assertEqual(len(re.findall(r"\$clocksPowerClk1 = Get-ClocksPowerClockCapture\b", body)), 1)
        self.assertEqual(len(re.findall(r"\$clocksPowerClk2 = Get-ClocksPowerClockCapture\b", body)), 1)
        self.assertEqual(len(re.findall(r"Get-ClocksPowerClockCheck \$clocksPowerClk1 \$clocksPowerClk2 ", body)), 1)
        self.assertNotRegex(body, r"@\(\[DateTime\]::UtcNow\.Ticks, \[Diagnostics\.Stopwatch\]::GetTimestamp\(\)\)", "an unbracketed (wall, monotonic) pair: a deschedule between the two reads skews the capture")

    def test_r6b_a2_the_clock_captures_span_every_row_either_sampler_can_write(self) -> None:
        """adversary 16901aea A2: capture 1 was read AFTER the samplers started, so a wall step between a sampler's first row and that capture was in
        neither capture's span (net 0) while the pre-Play rows it shifted were selected as Play. Capture 1 now precedes the first sampler start and
        capture 2 follows both stops, so the net step covers every row a sampler can have written."""
        text = lf(self.job("cp-cuda"))
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        c1 = body.index("$clocksPowerClk1 = Get-ClocksPowerClockCapture")
        self.assertLess(c1, body.index("Start-ClocksPowerCpu $clocksPowerTypeperf"), "before typeperf starts")
        c2 = body.index("$clocksPowerClk2 = Get-ClocksPowerClockCapture")
        self.assertGreater(c2, body.index("Stop-ClocksPowerAll $clocksPowerCpuStart"), "after the sampler is stopped")
        self.assertLess(c2, body.index("Get-UtilSamplePlayWindow $rawLog"), "and before the metrics region reads anything")

    def test_r6b_a3_the_job_reads_each_csv_once_parses_that_read_and_proves_the_copy(self) -> None:
        text = lf(self.job("cp-cuda"))
        metrics = [r for r in region_re(OPEN, CLOSE).findall(text) if "step clocks-power summary" in r][0]
        self.assertLess(metrics.index("Read-ClocksPowerSource"), metrics.index("Publish-ClocksPowerFiles"), "read first, then publish")
        self.assertLess(metrics.index("Publish-ClocksPowerFiles"), metrics.index("ConvertFrom-ClocksPowerCpuCsv"))
        self.assertNotIn("Read-UtilSampleText", metrics, "the summary parses the one read, never a second read of the path")
        self.assertIn("ConvertFrom-ClocksPowerCpuCsv $clocksPowerCpuText", metrics)
        publish = re.search(r"(?ms)^function Publish-ClocksPowerFiles\b.*?^}", text)
        self.assertIsNotNone(publish)
        # r2 (adversary 0ee76eb4 A4/A5): the read itself is published (staged, proved, renamed), never a copy of the source path
        self.assertEqual(publish.group(0).count("Publish-ClocksPowerReadCopy $script:clocksPowerCpuRead $Work (Join-Path $Pub 'cpu-clocks.csv')"), 1)
        self.assertNotIn("Publish-AttrCudaFileCopy", publish.group(0))
        self.assertNotIn("Copy-Item", publish.group(0))
        self.assertIn("-not $script:clocksPowerPublishClosed", publish.group(0))
        stage = re.search(r"(?ms)^function Publish-ClocksPowerReadCopy\b.*?^}", text)
        self.assertIsNotNone(stage)
        fn = stage.group(0)
        # r2 pass 2 (adversary 55568951 A4): proved on a READ-ONLY handle that shares no write, and renamed while that handle is held
        self.assertIn("$rd = [IO.File]::Open($stage, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::Read -bor [IO.FileShare]::Delete))", fn)
        self.assertLess(fn.index("(Get-ClocksPowerStreamSha256 $rd)"), fn.index("[IO.File]::Move($stage, $Dest, $true)"), "proved before it is renamed in")
        # r3 (adversary aac4c53a A1): the published name is re-opened sharing ONLY read, and that handle must carry the stage's creator-recorded identity
        self.assertLess(fn.index("[IO.File]::Move($stage, $Dest, $true)"), fn.index("$pin = [IO.File]::Open($Dest, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)"))
        self.assertIn("Test-ClocksPowerSameFileId $stageId $pinId", fn)
        self.assertIn("$o.hold = $pin", fn)
        self.assertNotIn("[IO.File]::Delete(", fn, "a stage is removed only by its creator-recorded identity")
        self.assertNotIn("Test-ClocksPowerPublishedCopy", fn, "no second open of the path between the proof and the rename")
        self.assertLess(metrics.index("Publish-ClocksPowerFiles"), metrics.index("$clocksPowerPublishClosed = $true"))
        self.assertLess(metrics.index("$clocksPowerPublishClosed = $true"), metrics.index("Get-ClocksPowerRawFileName"), "closed before the block names what was published")
        stop = re.search(r"(?ms)^function Stop-ClocksPowerAll\b.*?^}", text)
        self.assertIsNotNone(stop)
        self.assertNotIn("Dispose", stop.group(0), "the names stay held past the stop; Close-ClocksPowerHold releases them after the one read")

    def test_r7_a2_the_job_decides_on_a_surviving_pre_launch_child_before_either_sampler_starts(self) -> None:
        text = lf(self.job("cp-cuda"))
        body = "\n".join(region_re(OPEN, CLOSE).findall(text))
        pre = re.search(r"(?ms)^function Invoke-ClocksPowerPreflight\b.*?^}", text)
        self.assertIsNotNone(pre)
        fn = pre.group(0)
        guard = fn.index("Test-ClocksPowerPreflightSurvivor $o.platform $o.list")
        self.assertEqual(len(re.findall(r"(?m)^function Test-ClocksPowerPreflightSurvivor\b", text)), 1)
        self.assertEqual(len(re.findall(r"(?m)^function Get-ClocksPowerRowGapStats\b", text)), 1)
        self.assertIn("preflight-child-survived", body)
        self.assertLess(fn.index("$o.list = Get-ClocksPowerPreLaunchList"), guard, "the Energy Meter listing is a pre-launch child too")
        self.assertLess(fn.index("$o.platform = Get-ClocksPowerPlatform"), guard)
        # r2 (adversary 0ee76eb4 A1): the deadline is read once more AFTER every read and the survivor check, and the decision is the last step
        last_check = fn.rindex("Get-ClocksPowerPreLaunchLeftMs $Watch $BudgetMs")
        self.assertLess(guard, last_check)
        self.assertLess(last_check, fn.index("$o.start = (-not $o.pastDeadline -and -not $o.survivor -and $o.listRead)"))
        decided = body.index("Invoke-ClocksPowerPreflight $clocksPowerPreWatch")
        self.assertLess(decided, body.index("$clocksPowerClk1 = Get-ClocksPowerClockCapture"), "decided before the first capture")
        self.assertLess(decided, body.index("$clocksPowerCpuStart = Start-ClocksPowerCpu"), "and before typeperf starts")

    def test_r6_a3_the_files_are_published_before_the_block_names_them(self) -> None:
        text = lf(self.job("cp-cuda"))
        regions = [r for r in region_re(OPEN, CLOSE).findall(text) if "step clocks-power summary" in r]
        self.assertEqual(len(regions), 1)
        metrics = regions[0]
        self.assertLess(metrics.index("Publish-ClocksPowerFiles"), metrics.index("Get-ClocksPowerBlock"), "publish first, then name what was published")
        calls = [ln for ln in metrics.splitlines() if "= Get-ClocksPowerBlock" in ln]
        self.assertEqual(len(calls), 2)
        for ln in calls:
            self.assertTrue(ln.rstrip().endswith("$clocksPowerIntervalMs $clocksPowerCpuFile"), ln.strip())
            self.assertNotIn("'cpu-clocks.csv'", ln)
        self.assertIn("Get-ClocksPowerRawFileName $clocksPowerCpuPublished 'cpu-clocks.csv'", metrics)

    def test_c3_a_template_without_the_launch_or_done_line_is_a_typed_refusal(self) -> None:
        # r3 (advisory aac4c53a A9): "no-guard" is the copy whose FIRST keep-alive checkpoint line (the start region's anchor) is gone
        for key in ("no-guard", "no-done"):
            self.assertNotEqual(self.proc[key].returncode, 0, key)
            self.assertIn("DUAL_VENUE_CLOCKS_POWER_ANCHOR_MISSING", self.proc[key].stdout + self.proc[key].stderr)
        self.assertEqual(self.proc["no-guard-plain"].returncode, 0, "without -ClocksPower the missing anchor is not this feature's business")

    def test_c3_an_interval_below_the_floor_is_refused(self) -> None:
        self.assertNotEqual(self.proc["bad-interval"].returncode, 0)
        self.assertIn("ClocksPowerIntervalMs", self.proc["bad-interval"].stdout + self.proc["bad-interval"].stderr)

    def test_the_jobs_parse(self) -> None:
        script = self.tmp / "parse.ps1"
        script.write_text("$bad = 0\nforeach ($p in $args) { $e = $null; [void][System.Management.Automation.Language.Parser]::ParseFile($p, [ref]$null, [ref]$e); "
                          "if ($e.Count -gt 0) { $bad++; Write-Output ($p + ': ' + $e[0].Message) } }\nWrite-Output \"BAD=$bad\"\n", encoding="utf-8")
        paths = [str(self.out[k]) for k in ("cp-cuda", "cp-cpu", "cp-cuda-warm", "whole-double") if self.proc[k].returncode == 0]
        self.assertEqual(len(paths), 4, "every -ClocksPower generator run succeeded")
        proc = run_pwsh(["-File", str(script), *paths])
        self.assertIn("BAD=0", proc.stdout, proc.stdout + proc.stderr)


LIFT = r"""
$ErrorActionPreference = 'Stop'
# r3 (adversary aac4c53a A1/A8): the read and the publish compare file identities through the job's embedded Get-AttrCudaFileId / Remove-AttrCudaFileById
Import-Module '""" + str(GENERATOR.parent / "AttrCudaArtifacts.psm1") + r"""' -Force
$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:CP_GEN, [ref]$null, [ref]$null)
foreach ($f in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and ($n.Name -like '*ClocksPower*' -or $n.Name -like '*UtilSample*') }, $false)) {
    . ([scriptblock]::Create($f.Extent.Text))
}
"""

DRIVER = r"""
$r = [ordered]@{}
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
$ws = [DateTime]::new(2026, 11, 1, 14, 0, 0, 0, [DateTimeKind]::Utc); $we = $ws.AddMilliseconds(800)
$win = [ordered]@{ startUtc = $ws; endUtc = $we; clockWhy = $null }
$running = [ordered]@{ status = 'running'; reason = $null }
$ckCpu = [ordered]@{ intervalMs = 1000; netStepMs = 0 }
$cpuText = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\BACHELOR\Processor Information(_Total)\% Processor Performance`",`"\\BACHELOR\Processor Information(_Total)\Processor Frequency`",`"\\BACHELOR\Energy Meter(RAPL_Package0_PKG)\Power`"`n" +
           "`"11/01/2026 08:00:00.000`",`"100.000000`",`"2000.000000`",`"15000.000000`"`n`"11/01/2026 08:00:01.000`",`"150.000000`",`"2000.000000`",`"30000.000000`"`n" +
           "`"11/01/2026 08:00:02.000`",`"200.000000`",`"2000.000000`",`"45000.000000`"`n`"11/01/2026 08:00:03.000`",`" `",`"2000.000000`",`"45000.000000`"`n" +
           "`"11/01/2026 08:00:04.000`",`"50.000000`",`"2000.000000`",`"5000.000000`"`n`"11/01/2026 08:00:05.0"
$c = ConvertFrom-ClocksPowerCpuCsv $cpuText $cst
$r['cpuParse'] = @{ rows = $c.rows.Count; torn = $c.tornTail; why = $c.why; hasPkg = $c.hasPkgPower; firstUtc = $c.rows[0].utc.ToString('o'); blank = ($null -eq $c.rows[3].perfPct); eff1 = $c.rows[1].effectiveMhz; eff3 = $c.rows[3].effectiveMhz; pkg1 = $c.rows[1].pkgPowerW }
# adversary de9ca8e7 A1: typeperf rows are INTERVAL values (the row stamped T describes the second before T), so a row counts only when its whole interval
# lies inside the window: the window opens half a second before the first interval row's start here, so rows 1..3 count and row 0 (no known start) does not
$cw = [ordered]@{ startUtc = $ws.AddMilliseconds(-500); endUtc = $ws.AddMilliseconds(3500); clockWhy = $null }
$cs = Get-ClocksPowerCpuSummary $c $running $cw $null $ckCpu
$r['cpuWin'] = $cs
$noPkgText = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n`"11/01/2026 08:00:01.000`",`"150.0`",`"2000.0`"`n`"11/01/2026 08:00:02.000`",`"150.0`",`"2000.0`"`n"
$np = Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv $noPkgText $cst) $running $cw $null $ckCpu
$r['cpuNoPkg'] = @{ status = $np.status; pkg = $np.pkgPowerW; eff = $np.effectiveMhz }
$r['cpuEmpty'] = (Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv '' $cst) $running $cw).status
$r['cpuNoHeader'] = (Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv "`"11/01/2026 08:00:01.000`",`"1`"`n" $cst) $running $cw).status
$r['cpuStartFailed'] = (Get-ClocksPowerCpuSummary $c ([ordered]@{ status = 'unavailable'; reason = 'typeperf-missing' }) $cw).status
$r['cpuNoWindow'] = (Get-ClocksPowerCpuSummary $c $running $null).status
$ser = Get-ClocksPowerSeries @(3, 1, 2, 4) 'no-rows'
$r['seriesEven'] = $ser
$r['seriesEmpty'] = Get-ClocksPowerSeries @($null, $null) 'all-not-supported'
$r['seriesBig'] = Get-ClocksPowerSeries @(1e308, 1e308) 'x'
$r['seriesOne'] = Get-ClocksPowerSeries @(7) 'x'
$blk = Get-ClocksPowerBlock $cs ([ordered]@{ powerPlan = 'UNAVAILABLE(powercfg-failed)'; acState = 'ac'; display = 'UNAVAILABLE(cim-failed)' }) $win $true 1000 'cpu-clocks.csv'
$r['block'] = $blk
$r['blockNone'] = Get-ClocksPowerBlock $null $null $null $false 1000 'cpu-clocks.csv'
$r['blockNoWindow'] = (Get-ClocksPowerBlock $np $null $null $false 1000 'cpu-clocks.csv').status
$cnt = Resolve-ClocksPowerCounters @('Energy Meter(RAPL_Package0_CORE)\Power', 'Energy Meter(RAPL_Package0_PKG)\Power', 'Energy Meter(RAPL_Package0_PKG)\Energy', 'Energy Meter(RAPL_Package0_DRAM)\Power')
$r['counters'] = $cnt
$r['countersNone'] = Resolve-ClocksPowerCounters @()
$r['countersMulti'] = Resolve-ClocksPowerCounters @('Energy Meter(RAPL_Package0_PKG)\Power', 'Energy Meter(RAPL_Package1_PKG)\Power')
$r['planOk'] = ConvertFrom-ClocksPowerPowerCfg "Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)`n"
$r['planBad'] = ConvertFrom-ClocksPowerPowerCfg "nonsense"
$r['acOn'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 2 })
$r['acOff'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 1 })
$r['acNoBattery'] = Get-ClocksPowerAcState @()
$r['acUnknown'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 99 })
$r['acCharging'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 6 })
$r['acPartial11'] = Get-ClocksPowerAcState @(@{ BatteryStatus = [uint16]11 })
$r['acFull3'] = Get-ClocksPowerAcState @(@{ BatteryStatus = [uint16]3 })
$r['acLow4'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 4 })
$r['acChargeLevelPlusDischarging'] = Get-ClocksPowerAcState @(@{ BatteryStatus = 11 }, @{ BatteryStatus = 1 })
$r['display'] = ConvertFrom-ClocksPowerDisplay @(@{ Name = 'NVIDIA GeForce RTX 3060 Laptop GPU'; CurrentHorizontalResolution = 2560; CurrentVerticalResolution = 1440; CurrentRefreshRate = 165 }, @{ Name = 'Intel(R) UHD'; CurrentHorizontalResolution = $null; CurrentVerticalResolution = $null; CurrentRefreshRate = $null })
$r['displayNone'] = ConvertFrom-ClocksPowerDisplay @()
$plat = Get-ClocksPowerPlatform
$r['platformKeys'] = @($plat.Keys)
$sc = Start-ClocksPowerCpu (Join-Path $env:CP_TMP 'no-such-typeperf.exe') (Join-Path $env:CP_TMP 'c.csv') 1000 @('\Processor Information(_Total)\% Processor Performance')
$r['startCpuMissing'] = @{ status = $sc.status; reason = $sc.reason; proc = ($null -eq $sc.proc) }
$sc2 = Start-ClocksPowerCpu 'typeperf.exe' (Join-Path $env:CP_TMP 'c2.csv') 1000 @()
$r['startCpuNoCounters'] = @{ status = $sc2.status; reason = $sc2.reason; proc = ($null -eq $sc2.proc) }
J $r
"""


@requires_windows_pwsh
class ClocksPowerPureHelperTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-pure-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_c4_cpu_rows_header_mapping_effective_clock_and_package_power(self) -> None:
        p = self.r["cpuParse"]
        self.assertEqual((p["rows"], p["torn"], p["why"], p["hasPkg"], p["firstUtc"], p["blank"]), (5, True, None, True, "2026-11-01T14:00:00.0000000Z", True))
        self.assertEqual((p["eff1"], p["eff3"], p["pkg1"]), (3000.0, None, 30.0), "effective = Processor Frequency x % Processor Performance / 100; mW read as W")
        c = self.r["cpuWin"]
        self.assertEqual((c["status"], c["samples"], c["samplesTotal"]), ("ok", 3, 5))
        self.assertEqual(c["effectiveMhz"], {"n": 2, "min": 3000.0, "median": 3500.0, "max": 4000.0})
        self.assertEqual(c["perfPct"], {"n": 2, "min": 150.0, "median": 175.0, "max": 200.0})
        self.assertEqual(c["pkgPowerW"], {"n": 3, "min": 30.0, "median": 45.0, "max": 45.0})

    def test_c4_a_missing_cpu_source_is_unavailable_text_never_zero(self) -> None:
        np_ = self.r["cpuNoPkg"]
        self.assertEqual(np_["status"], "ok", "the clock is there even though the package-power counter is not")
        self.assertEqual(np_["pkg"], "UNAVAILABLE(energy-meter-counter-absent)")
        self.assertEqual(np_["eff"]["n"], 1)
        self.assertEqual(self.r["cpuEmpty"], "unavailable(typeperf-no-rows)")
        self.assertEqual(self.r["cpuNoHeader"], "unavailable(typeperf-unparseable)")
        self.assertEqual(self.r["cpuStartFailed"], "unavailable(typeperf-missing)")
        self.assertEqual(self.r["cpuNoWindow"], "partial(no_window)")

    def test_c4_series_statistics(self) -> None:
        self.assertEqual(self.r["seriesEven"], {"n": 4, "min": 1.0, "median": 2.5, "max": 4.0})
        self.assertEqual(self.r["seriesOne"], {"n": 1, "min": 7.0, "median": 7.0, "max": 7.0})
        self.assertEqual(self.r["seriesEmpty"], "UNAVAILABLE(all-not-supported)")
        self.assertEqual(self.r["seriesBig"], {"n": 2, "min": 1e308, "median": 1e308, "max": 1e308}, "adversary de9ca8e7 A5: the median of two huge finite values is not their overflowed sum")

    def test_c4_the_block_carries_window_warm_up_platform_and_files(self) -> None:
        b = self.r["block"]
        self.assertEqual(b["status"], "ok")
        self.assertEqual((b["warmup"], b["intervalMs"], b["windowStatus"]), (True, 1000, "ok"))
        self.assertEqual(b["window"]["startUtc"], "2026-11-01T14:00:00.0000000Z")
        self.assertEqual(b["platform"]["acState"], "ac")
        self.assertEqual(b["platform"]["powerPlan"], "UNAVAILABLE(powercfg-failed)")
        self.assertEqual(b["cpu"]["rawFile"], "cpu-clocks.csv")
        self.assertEqual(b["gpu"], "not collected (BENCH-GPU-CLOCKS-FLUSH-1)")
        self.assertEqual(b["cpu"]["effectiveMhz"]["median"], 3500.0)
        none = self.r["blockNone"]
        self.assertEqual(none["status"], "unavailable")
        self.assertTrue(none["reason"], "a typed reason")
        self.assertEqual(none["warmup"], False)
        self.assertEqual(self.r["blockNoWindow"], "partial")

    def test_c4_package_power_counter_selection(self) -> None:
        self.assertEqual(self.r["counters"], {"pkgPath": "Energy Meter(RAPL_Package0_PKG)\\Power", "reason": None})
        self.assertEqual(self.r["countersNone"], {"pkgPath": None, "reason": "energy-meter-counter-absent"})
        self.assertEqual(self.r["countersMulti"], {"pkgPath": None, "reason": "energy-meter-ambiguous"}, "two packages: no one counter is the CPU's package power")

    def test_c5_platform_power_plan_ac_state_and_display_mode(self) -> None:
        self.assertEqual(self.r["planOk"], {"name": "Balanced", "guid": "381b4222-f694-41f0-9685-ff5bb260df2e"})
        self.assertEqual(self.r["planBad"], "UNAVAILABLE(powercfg-unparseable)")
        self.assertEqual((self.r["acOn"], self.r["acOff"]), ("ac", "battery"))
        self.assertEqual(self.r["acNoBattery"], "UNAVAILABLE(no-battery-record)")
        self.assertEqual(self.r["acUnknown"], "UNAVAILABLE(battery-status-99)")
        # adversary de9ca8e7 A3: only 2 (AC) and 6-9 (charging) are AC-line evidence, only 1 (discharging) is battery evidence; a charge LEVEL (fully charged 3,
        # low 4, critical 5, partly charged 11) says nothing about the line, so it is named, never guessed
        self.assertEqual(self.r["acCharging"], "ac")
        for key, status in (("acPartial11", 11), ("acFull3", 3), ("acLow4", 4)):
            self.assertEqual(self.r[key], f"UNAVAILABLE(battery-status-{status})", key)
        self.assertEqual(self.r["acChargeLevelPlusDischarging"], "battery", "a discharging record is battery evidence even beside a charge-level record")
        self.assertEqual(self.r["display"], [{"adapter": "NVIDIA GeForce RTX 3060 Laptop GPU", "width": 2560, "height": 1440, "refreshHz": 165}])
        self.assertEqual(self.r["displayNone"], "UNAVAILABLE(no-active-display-mode)")
        self.assertEqual(sorted(self.r["platformKeys"]), ["acState", "display", "powerPlan"])

    def test_c5_a_missing_typeperf_starts_nothing_and_is_typed(self) -> None:
        self.assertEqual(self.r["startCpuMissing"], {"status": "unavailable", "reason": "typeperf-missing", "proc": True})
        self.assertEqual(self.r["startCpuNoCounters"], {"status": "unavailable", "reason": "no-counters", "proc": True})


# adversary ebfb3c2b A1 (major, introduced): the clocks summaries used Test-UtilSampleClockSteady alone (stamps rise, no gap over 10 s), but this sampler has
# no monotonic witness (the util sampler's is its pwsh CPU child; nvidia-smi / typeperf are native). Rows whose stamps a host clock excursion bent
# (here 1000 ms nominal, stamped 18.100 / 19.100 / 19.600 / 21.100) passed as ok. The settled design: the summaries take a 5th argument $ClockCheck =
# @{ intervalMs; netStepMs }; a window with no usable check is sample-clock-unwitnessed; a net wall-vs-monotonic step over 250 ms, or any adjacent gap off
# the nominal interval by more than max(200, 0.4 x nominal) (the CPU nominal is the interval rounded UP to whole seconds: typeperf -si is in seconds),
# is sample-clock-unverified. Residual, disclosed in the code: an excursion shorter than the tolerance.
DRIVER_CLOCK = r"""
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
function T($sb) { try { & $sb } catch { 'ERR: ' + $_.Exception.Message } }
function St($o) { if ($o -is [string]) { $o } else { [string]$o.status } }
$r = [ordered]@{}
$running = [ordered]@{ status = 'running'; reason = $null }
$ws = [DateTime]::new(2026, 11, 1, 14, 0, 17, 0, [DateTimeKind]::Utc)
$win = [ordered]@{ startUtc = $ws; endUtc = $ws.AddSeconds(6); clockWhy = $null }
function Cpu([string[]]$stamps) {
    $t = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`",`"\\B\Energy Meter(RAPL_Package0_PKG)\Power`"`n"
    foreach ($s in $stamps) { $t += "`"11/01/2026 08:00:$s`",`"150.0`",`"2000.0`",`"30000.0`"`n" }
    ConvertFrom-ClocksPowerCpuCsv $t $cst
}
function Chk($interval, $net) { [ordered]@{ intervalMs = $interval; netStepMs = $net } }
$adv = @('18.100', '19.100', '19.600', '21.100')
$steady = @('18.100', '19.110', '20.090', '21.100')
$r['cpuAdv'] = St (T { Get-ClocksPowerCpuSummary (Cpu $adv) $running $win $null (Chk 1000 0) })
# adversary de9ca8e7 A1: performance 50 % at second 0, 75 % at second 1, 100 % from second 2 on, frequency 2000 throughout, a row at every second 0..21,
# the Play window 0.5 s .. 20.5 s. Row 1 is the interval (0 s, 1 s] that straddles the window start, so it is not Play and must not pull the minimum to 1500
$t = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n"
for ($k = 0; $k -le 21; $k++) {
    $perfV = $(if ($k -eq 0) { '50.0' } elseif ($k -eq 1) { '75.0' } else { '100.0' })
    $t += ("`"11/01/2026 08:00:{0:00}.000`",`"{1}`",`"2000.0`"`n" -f $k, $perfV)
}
$straddleWin = [ordered]@{ startUtc = [DateTime]::new(2026, 11, 1, 14, 0, 0, 500, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 11, 1, 14, 0, 20, 500, [DateTimeKind]::Utc); clockWhy = $null }
$r['cpuStraddle'] = T { $s = Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv $t $cst) $running $straddleWin $null (Chk 1000 0); @{ status = St $s; samples = $s.samples; effMin = $s.effectiveMhz.min; perfMin = $s.perfPct.min } }
$r['cpuRowFrom'] = T { $p = ConvertFrom-ClocksPowerCpuCsv $t $cst; @{ first = ($null -eq $p.rows[0].fromUtc); second = $p.rows[1].fromUtc.ToString('o'); secondUtc = $p.rows[1].utc.ToString('o') } }
$r['cpuSteady'] = T { $s = Get-ClocksPowerCpuSummary (Cpu $steady) $running $win $null (Chk 1000 0); @{ status = St $s; samples = $s.samples } }
$r['cpuNet600'] = St (T { Get-ClocksPowerCpuSummary (Cpu $steady) $running $win $null (Chk 1000 600) })
$r['cpuNullCheck'] = St (T { Get-ClocksPowerCpuSummary (Cpu $steady) $running $win $null $null })
$r['cpuNoWindowNullCheck'] = St (T { Get-ClocksPowerCpuSummary (Cpu $steady) $running $null $null $null })
$r['cpuInterval250OneSecondRows'] = St (T { Get-ClocksPowerCpuSummary (Cpu $steady) $running $win $null (Chk 250 0) })
$r['cpuInterval500HalfSecondGaps'] = St (T { Get-ClocksPowerCpuSummary (Cpu @('18.000', '18.500', '19.000', '19.500')) $running $win $null (Chk 500 0) })
$r['whyOk'] = T { Get-ClocksPowerClockWhy (Cpu $steady).rows (Chk 1000 0) }
$r['whyAdv'] = T { Get-ClocksPowerClockWhy (Cpu $adv).rows (Chk 1000 0) }
$r['whyNull'] = T { Get-ClocksPowerClockWhy (Cpu $steady).rows $null }
$r['whyBadInterval'] = T { Get-ClocksPowerClockWhy (Cpu $steady).rows (Chk 0 0) }
$r['whyOneRow'] = T { Get-ClocksPowerClockWhy (Cpu @('18.100')).rows (Chk 1000 0) }
$r['whyBackwards'] = T { Get-ClocksPowerClockWhy (Cpu @('19.100', '18.100')).rows (Chk 1000 0) }
$r['netStep0'] = T { Get-ClocksPowerNetStepMs 0 0 100000000 10000 1000 }
$r['netStepFwd'] = T { Get-ClocksPowerNetStepMs 0 0 106000000 10000 1000 }
$r['netStepBack'] = T { Get-ClocksPowerNetStepMs 0 0 97000000 10000 1000 }
J $r
"""


@requires_windows_pwsh
class ClocksPowerClockWitnessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-clock-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_CLOCK, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a1_cpu_rows_a_clock_excursion_bent_are_unverified_not_ok(self) -> None:
        self.assertEqual(self.r["cpuAdv"], "unavailable(sample-clock-unverified)", "the CPU analog")

    def test_a1b_cpu_rows_are_interval_rows_and_a_row_straddling_the_window_start_is_not_play(self) -> None:
        self.assertEqual(self.r["cpuStraddle"], {"status": "ok", "samples": 19, "effMin": 2000.0, "perfMin": 100.0},
                         "the adversary input: the 50 % / 75 % intervals before Play must not reach the statistics (rows 2..20 are the 19 whole intervals inside 0.5 s..20.5 s)")
        self.assertEqual(self.r["cpuRowFrom"], {"first": True, "second": "2026-11-01T14:00:00.0000000Z", "secondUtc": "2026-11-01T14:00:01.0000000Z"},
                         "a row's interval starts at the previous row's stamp; the first row has no known start")

    def test_a1_a_net_wall_vs_monotonic_step_over_250_ms_is_unverified_either_way(self) -> None:
        self.assertEqual(self.r["cpuNet600"], "unavailable(sample-clock-unverified)")

    def test_a1_a_window_with_no_usable_check_is_unwitnessed(self) -> None:
        self.assertEqual(self.r["cpuNullCheck"], "unavailable(sample-clock-unwitnessed)")
        self.assertEqual(self.r["cpuNoWindowNullCheck"], "partial(no_window)", "with no window nothing is cut by stamp, so no witness is asked for")

    def test_a1_a_steady_stream_with_a_clock_check_stays_ok(self) -> None:
        self.assertEqual(self.r["cpuSteady"], {"status": "ok", "samples": 3}, "typeperf rows are interval rows: the first row (no known start) is not counted")
        self.assertEqual(self.r["cpuInterval250OneSecondRows"], "ok", "typeperf -si is whole seconds: the CPU nominal is the interval rounded UP, so 250 ms means 1 s")
        self.assertEqual(self.r["cpuInterval500HalfSecondGaps"], "unavailable(sample-clock-unverified)", "typeperf cannot sample at 500 ms: half-second gaps are not its cadence")

    def test_a1_the_clock_why_helper_and_the_net_step(self) -> None:
        self.assertIsNone(self.r["whyOk"])
        self.assertEqual(self.r["whyAdv"], "sample-clock-unverified")
        self.assertEqual(self.r["whyNull"], "sample-clock-unwitnessed")
        self.assertEqual(self.r["whyBadInterval"], "sample-clock-unwitnessed", "an interval that is not a positive number is no check")
        self.assertEqual(self.r["whyBackwards"], "sample-clock-unverified")
        self.assertIsNone(self.r["whyOneRow"], "one row has no gap to test; the window rule already needs a row inside it")
        self.assertAlmostEqual(self.r["netStep0"], 0.0)
        self.assertAlmostEqual(self.r["netStepFwd"], 600.0, msg="wall advanced 10.6 s while the monotonic clock advanced 10.0 s")
        self.assertAlmostEqual(self.r["netStepBack"], -300.0)


# adversary de9ca8e7 A2: the pre-launch reads (powercfg, the two CIM queries, `typeperf -qx "Energy Meter"`) ran synchronously with no bound, so a provider that
# never answers held the job before the measured launch and the "+45 s" job-timeout allowance bounded nothing. Each is now bounded and typed.
DRIVER_BOUNDED = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
function T($sb) { try { & $sb } catch { 'ERR: ' + $_.Exception.Message } }
$r = [ordered]@{}
$ping = Join-Path $env:SystemRoot 'System32\ping.exe'
$sw = [Diagnostics.Stopwatch]::StartNew()
$h = T { Invoke-ClocksPowerBounded $ping '-n 30 127.0.0.1' 800 }
$r['hangMs'] = $sw.ElapsedMilliseconds
$r['hang'] = @{ ok = $h.ok; timedOut = $h.timedOut; lines = @($h.lines).Count }
$ok = T { Invoke-ClocksPowerBounded $ping '-n 1 127.0.0.1' 15000 }
$r['quick'] = @{ ok = $ok.ok; timedOut = $ok.timedOut; hasLines = (@($ok.lines).Count -gt 0) }
$missing = T { Invoke-ClocksPowerBounded (Join-Path $env:CP_TMP 'no-such-tool.exe') '-x' 800 }
$r['missing'] = @{ ok = $missing.ok; timedOut = $missing.timedOut; lines = @($missing.lines).Count }
$sw.Restart()
$l = T { Get-ClocksPowerCounterList $ping 800 '-n 30 127.0.0.1' }
$r['listHangMs'] = $sw.ElapsedMilliseconds
$r['listHang'] = @{ lines = @($l.lines).Count; why = $l.why }
$r['listNone'] = T { $x = Get-ClocksPowerCounterList ''; @{ lines = @($x.lines).Count; why = $x.why } }
$r['listMissing'] = T { $x = Get-ClocksPowerCounterList (Join-Path $env:CP_TMP 'no-such-tool.exe'); @{ lines = @($x.lines).Count; why = $x.why } }
$r['listOk'] = T { $x = Get-ClocksPowerCounterList $ping 15000 '-n 1 127.0.0.1'; @{ hasLines = (@($x.lines).Count -gt 0); why = $x.why } }
J $r
"""


@requires_windows_pwsh
class ClocksPowerBoundedCallTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-bounded-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_BOUNDED, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a2_a_tool_that_never_returns_is_killed_and_reported_not_waited_for(self) -> None:
        self.assertEqual(self.r["hang"], {"ok": False, "timedOut": True, "lines": 0})
        self.assertLess(self.r["hangMs"], 8000, "an 800 ms bound on a 29 s tool returns in seconds, not at the tool's pace")
        self.assertEqual(self.r["quick"], {"ok": True, "timedOut": False, "hasLines": True})
        self.assertEqual(self.r["missing"], {"ok": False, "timedOut": False, "lines": 0}, "a tool that cannot start is a failure, not a hang")

    def test_a2_the_energy_meter_listing_is_bounded_and_typed(self) -> None:
        self.assertEqual(self.r["listHang"], {"lines": 0, "why": "energy-meter-enumeration-timeout"})
        self.assertLess(self.r["listHangMs"], 8000)
        self.assertEqual(self.r["listNone"], {"lines": 0, "why": None}, "no typeperf path: nothing to list, and the start has its own typed reason")
        self.assertEqual(self.r["listMissing"], {"lines": 0, "why": "energy-meter-enumeration-failed"})
        self.assertEqual(self.r["listOk"], {"hasLines": True, "why": None})


# adversary 841c00e1 (pass 3; each finding is introduced, major):
#   A1  the (wall, monotonic) capture pair was read as two separate statements, so a deschedule between them skews that capture and can cancel a persistent
#       wall step: netStepMs came out 0 while the host clock had stepped -600 ms, and a row sampled after Play was counted in the Play window. Each capture is
#       now BRACKETED (monotonic, wall, monotonic): its monotonic stamp is the midpoint and its width is the bracket; a width over 25 ms is no witness.
#   A2  (the dGPU PnP read; r10 removed the GPU collection, and its tests, with it)
#   A3  the block named cpu-clocks.csv (and, before r10, gpu-clocks.csv) as rawFile whether or not the copy happened (a Pub name that is an empty directory refuses the copy):
#       the files are published BEFORE the block is built, and rawFile names a file only when its copy succeeded (UNAVAILABLE(not-published) otherwise).
DRIVER_R6 = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
function T($sb) { try { & $sb } catch { 'ERR: ' + $_.Exception.Message } }
function St($o) { if ($o -is [string]) { $o } else { [string]$o.status } }
$r = [ordered]@{}
$utc = [TimeZoneInfo]::Utc
$running = [ordered]@{ status = 'running'; reason = $null }
# the adversary's rows (r10: typeperf rows, the CPU half is all there is): a 5 s interval, UTC stamps, the rows at 21.700 and 26.700 reach past Play
$t = "`"(PDH-CSV 4.0) (UTC)(0)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n"
foreach ($s in @('02.300', '06.700', '11.700', '16.700', '21.700', '26.700')) { $t += "`"11/01/2026 12:00:$s`",`"100.0`",`"2000.0`"`n" }
$parsed = ConvertFrom-ClocksPowerCpuCsv $t $utc
$win = [ordered]@{ startUtc = [DateTime]::new(2026, 11, 1, 12, 0, 2, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 11, 1, 12, 0, 22, 0, [DateTimeKind]::Utc); clockWhy = $null }
$f = [int64]10000000
$wall1 = [int64]639307512000000000
# A1: the first capture's wall read came 600 ms after its monotonic read (a deschedule); the wall clock then stepped -600 ms and stayed there
$descheduled = Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 600.0) @([int64]639307512294000000, [int64]300000000, 0.0) 5000 $f
$r['a1Descheduled'] = St (T { Get-ClocksPowerCpuSummary $parsed $running $win $null $descheduled })
$r['a1DescheduledCheckNull'] = ($null -eq $descheduled)
$stepped = Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 0.0) @([int64]639307512288000000, [int64]300000000, 0.0) 5000 $f
$r['a1TightStep'] = St (T { Get-ClocksPowerCpuSummary $parsed $running $win $null $stepped })
$steady = Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 5.0) @([int64]639307512294000000, [int64]300000000, 5.0) 5000 $f
$r['a1TightSteady'] = St (T { Get-ClocksPowerCpuSummary $parsed $running $win $null $steady })
$r['a1SteadyShape'] = @{ interval = $steady.intervalMs; net = $steady.netStepMs; width = $steady.captureWidthMs }
$r['a1Wide25'] = ($null -ne (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 25.0) @([int64]639307512294000000, [int64]300000000, 25.0) 5000 $f))
$r['a1Wide25p1'] = ($null -ne (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 25.1) @([int64]639307512294000000, [int64]300000000, 0.0) 5000 $f))
$r['a1SecondWide'] = ($null -ne (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 0.0) @([int64]639307512294000000, [int64]300000000, 600.0) 5000 $f))
$r['a1Missing'] = @(($null -eq (Get-ClocksPowerClockCheck $null $null 5000 $f)), ($null -eq (Get-ClocksPowerClockCheck @($wall1, [int64]6000000) @($wall1, [int64]6000000) 5000 $f)), ($null -eq (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 0.0) @($wall1, [int64]6000000, 0.0) 5000 0)))
$s0 = [Diagnostics.Stopwatch]::GetTimestamp()
$c = T { Get-ClocksPowerClockCapture }
$s1 = [Diagnostics.Stopwatch]::GetTimestamp()
$r['a1Capture'] = T { @{ n = @($c).Count; inBracket = ($c[1] -ge $s0 -and $c[1] -le $s1); wallNear = ([Math]::Abs([DateTime]::UtcNow.Ticks - [int64]$c[0]) -lt 100000000); width = ($c[2] -ge 0 -and $c[2] -lt 1000) } }
# A3: a file is named only when its copy succeeded
$r['a3Names'] = @{ published = (Get-ClocksPowerRawFileName $true 'cpu-clocks.csv'); notPublished = (Get-ClocksPowerRawFileName $false 'cpu-clocks.csv') }
$blk = Get-ClocksPowerBlock $null $null $null $false 1000 (Get-ClocksPowerRawFileName $false 'cpu-clocks.csv')
$r['a3Block'] = @{ cpu = $blk.cpu.rawFile }
# A3 (pass 4, adversary 16901aea): the ONE read of a sampler CSV, and the proof that a published copy is those bytes
$srcPath = Join-Path $env:CP_TMP 'src.csv'
[IO.File]::WriteAllText($srcPath, "a,b`r`n1,2`r`n", [Text.UTF8Encoding]::new($true))
$srcHold = [IO.File]::Open($srcPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
$owned = @{ owned = $true; hold = $srcHold }; $stopped = @{ stopped = $true }
$rd = Read-ClocksPowerSource $srcPath $owned $stopped
$r['a3Read'] = T { @{ text = $rd.text; shaIsFile = ($rd.sha256 -ceq (Get-FileHash -LiteralPath $srcPath -Algorithm SHA256).Hash.ToLowerInvariant()); bytesIsFile = ($rd.bytes -eq (Get-Item -LiteralPath $srcPath).Length) } }
$r['a3ReadRefused'] = @(($null -eq (Read-ClocksPowerSource $srcPath @{ owned = $false; hold = $srcHold } $stopped)), ($null -eq (Read-ClocksPowerSource $srcPath $owned @{ stopped = $false })),
    ($null -eq (Read-ClocksPowerSource $srcPath $owned $null)), ($null -eq (Read-ClocksPowerSource $srcPath $null $stopped)), ($null -eq (Read-ClocksPowerSource $srcPath @{ owned = $true } $stopped)))
$dstPath = Join-Path $env:CP_TMP 'dst.csv'
Copy-Item -LiteralPath $srcPath -Destination $dstPath -Force
$same = Test-ClocksPowerPublishedCopy $dstPath $rd
[IO.File]::WriteAllText($dstPath, "a,b`r`n1,3`r`n", [Text.UTF8Encoding]::new($true))
$differs = Test-ClocksPowerPublishedCopy $dstPath $rd
$r['a3Copy'] = @{ same = $same; differs = $differs; noRead = (Test-ClocksPowerPublishedCopy $dstPath $null); missing = (Test-ClocksPowerPublishedCopy (Join-Path $env:CP_TMP 'no-such.csv') $rd) }
# the name stays held until the caller releases it, and only for a stopped (or never started) writer
$h1 = [IO.File]::Open($srcPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
Close-ClocksPowerHold @{ hold = $h1 } @{ stopped = $false }
$heldWhileRunning = $h1.CanRead
Close-ClocksPowerHold @{ hold = $h1 } @{ stopped = $true }
$r['a3Hold'] = @{ heldWhileRunning = $heldWhileRunning; releasedWhenStopped = (-not $h1.CanRead) }
$h2 = [IO.File]::Open($srcPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
Close-ClocksPowerHold @{ hold = $h2 } @{ stopped = $false; why = 'not-started' }
$r['a3HoldNotStarted'] = (-not $h2.CanRead)
# A4 (pass 4 advisory): a plan name with its own parentheses keeps them; A6: a capture of nulls (or strings) is no capture
$r['a4Plan'] = @{ nested = (ConvertFrom-ClocksPowerPowerCfg "Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced (Work))`n").name; crlf = (ConvertFrom-ClocksPowerPowerCfg "Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)`r`n").name;
    guid = (ConvertFrom-ClocksPowerPowerCfg "Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced (Work))").guid }
$r['a6Nulls'] = @(($null -eq (Get-ClocksPowerClockCheck @($null, $null, $null) @($null, $null, $null) 1000 $f)), ($null -eq (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, '0') @($wall1, [int64]6000000, 0.0) 1000 $f)),
    ($null -eq (Get-ClocksPowerClockCheck @($wall1, $null, 0.0) @($wall1, [int64]6000000, 0.0) 1000 $f)), ($null -ne (Get-ClocksPowerClockCheck @($wall1, [int64]6000000, 0.0) @($wall1, [int64]6000000, 0.0) 1000 $f)))
J $r
"""


@requires_windows_pwsh
class ClocksPowerPassThreeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r6-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R6, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a1_a_wide_capture_bracket_is_no_witness_so_a_descheduled_capture_cannot_hide_a_step(self) -> None:
        self.assertTrue(self.r["a1DescheduledCheckNull"], "the adversary input: a 600 ms bracket on the first capture")
        self.assertEqual(self.r["a1Descheduled"], "unavailable(sample-clock-unwitnessed)", "the post-Play 21.700 row (a limit bit) must not reach an ok Play union")
        self.assertEqual(self.r["a1SecondWide"], False, "either capture")
        self.assertEqual(self.r["a1Wide25"], True, "25 ms is the bound itself, the util sampler's step limit")
        self.assertEqual(self.r["a1Wide25p1"], False)
        self.assertEqual(self.r["a1Missing"], [True, True, True], "no capture, a capture with no width, a non-positive frequency: no check")

    def test_a1_tight_brackets_still_see_a_step_and_a_steady_host_stays_ok(self) -> None:
        self.assertEqual(self.r["a1TightStep"], "unavailable(sample-clock-unverified)", "a -600 ms step with tight captures is the net-step rule")
        self.assertEqual(self.r["a1TightSteady"], "ok")
        self.assertEqual(self.r["a1SteadyShape"], {"interval": 5000, "net": 0.0, "width": 5.0})

    def test_a1_the_capture_is_bracketed_by_two_monotonic_reads(self) -> None:
        self.assertEqual(self.r["a1Capture"], {"n": 3, "inBracket": True, "wallNear": True, "width": True})

    def test_a3_rawfile_names_a_file_only_when_its_copy_succeeded(self) -> None:
        self.assertEqual(self.r["a3Names"], {"published": "cpu-clocks.csv", "notPublished": "UNAVAILABLE(not-published)"})
        self.assertEqual(self.r["a3Block"], {"cpu": "UNAVAILABLE(not-published)"})

    def test_r6b_a3_one_read_of_a_sampler_csv_feeds_both_the_summary_and_the_published_copy_check(self) -> None:
        self.assertEqual(self.r["a3Read"], {"text": "a,b\r\n1,2\r\n", "shaIsFile": True, "bytesIsFile": True}, "UTF-8 decoded with the BOM dropped; the hash and the length are the file's")
        self.assertEqual(self.r["a3ReadRefused"], [True] * 5, "not owned, writer not stopped, no stop record, no start record, no hold: nothing is read")
        self.assertEqual(self.r["a3Copy"], {"same": True, "differs": False, "noRead": False, "missing": False},
                         "a copy that hashes differently from the bytes the summary was parsed from is not published")

    def test_r6b_a4_a_power_plan_name_keeps_its_own_parentheses(self) -> None:
        self.assertEqual(self.r["a4Plan"], {"nested": "Balanced (Work)", "crlf": "Balanced", "guid": "381b4222-f694-41f0-9685-ff5bb260df2e"})

    def test_r6b_a6_a_capture_of_nulls_or_strings_is_no_witness(self) -> None:
        self.assertEqual(self.r["a6Nulls"], [True, True, True, True], "null elements and a string width give no check; a well-formed pair still does")

    def test_r6b_a3_the_names_stay_held_until_the_caller_has_read_them(self) -> None:
        self.assertEqual(self.r["a3Hold"], {"heldWhileRunning": True, "releasedWhenStopped": True})
        self.assertTrue(self.r["a3HoldNotStarted"])


# r7 (hub ruling 2026-11-20): the summary discloses the observed gaps (rowGapMs) so the cause is provable from summary.json on every run, a refused
# window included (r10: the GPU cadence tests left with the GPU collection). Three cheap fixes of adversary pass 5:
#   A1  the net-step bound adds the capture width (a capture's monotonic stamp is the midpoint of its bracket): |net| + width > 250 refuses;
#   A2  a pre-launch child that survives the kill is reported (survived), typed (powercfg-survivor / energy-meter-enumeration-survivor), and the job starts
#       neither sampler beside it (unavailable(preflight-child-survived)); the kill waits are in the job-time budget (60 s);
#   A3  a CSV is read from the job's own held handle (no second path-based open), and the hold is closed only after a read that worked.
DRIVER_R7 = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
function T($sb) { try { & $sb } catch { 'ERR: ' + $_.Exception.Message } }
function St($o) { if ($o -is [string]) { $o } else { [string]$o.status } }
$r = [ordered]@{}
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
$running = [ordered]@{ status = 'running'; reason = $null }
$inv = [Globalization.CultureInfo]::InvariantCulture
function CpuAt([double[]]$secs) {
    $t = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n"
    foreach ($s in $secs) { $t += ("`"11/01/2026 08:00:{0}`",`"100.0`",`"2000.0`"`n" -f $s.ToString('00.000', $inv)) }
    ConvertFrom-ClocksPowerCpuCsv $t $cst
}
function Chk($interval, $net, $width) { $c = [ordered]@{ intervalMs = $interval; netStepMs = $net }; if ($null -ne $width) { $c['captureWidthMs'] = $width }; $c }
$win = [ordered]@{ startUtc = [DateTime]::new(2026, 11, 1, 14, 0, 3, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 11, 1, 14, 0, 50, 0, [DateTimeKind]::Utc); clockWhy = $null }
$c1 = T { $s = Get-ClocksPowerCpuSummary (CpuAt @(10, 11, 12, 13, 14)) $running $win $null (Chk 1000 0 5); @{ status = St $s; gaps = $s.rowGapMs } }
$r['cpuGaps'] = $c1
$r['gapsOneRow'] = T { (Get-ClocksPowerCpuSummary (CpuAt @(10)) $running $win $null (Chk 1000 0 5)).rowGapMs }
$r['gapsNotStarted'] = T { (Get-ClocksPowerCpuSummary $null $null $win).rowGapMs }
$r['gapStats'] = T { Get-ClocksPowerRowGapStats (CpuAt @(10, 11, 13, 16)).rows }
# A1: a persistent +260 ms step read as 240 by the midpoints, with 20 ms brackets
$f = [int64]10000000
$w1 = [int64]639307728000200000
$steady5 = (CpuAt @(18.1, 23.1, 28.1, 33.1)).rows
function Clk([int64]$wallDeltaTicks, [double]$width) { Get-ClocksPowerClockCheck @($w1, [int64]100000, $width) @(($w1 + $wallDeltaTicks), [int64]300100000, $width) 5000 $f }
$r['a1Adv'] = T { Get-ClocksPowerClockWhy $steady5 (Clk 302400000 20.0) }
$r['a1AdvNeg'] = T { Get-ClocksPowerClockWhy $steady5 (Clk 297600000 20.0) }
$r['a1Boundary'] = T { Get-ClocksPowerClockWhy $steady5 (Clk 302450000 5.0) }
$r['a1Over'] = T { Get-ClocksPowerClockWhy $steady5 (Clk 302460000 5.0) }
$r['a1NoWidth250'] = T { Get-ClocksPowerClockWhy $steady5 (Chk 5000 250 $null) }
$r['a1NoWidth251'] = T { Get-ClocksPowerClockWhy $steady5 (Chk 5000 251 $null) }
$r['a1ShapeAdv'] = T { $c = Clk 302400000 20.0; @{ net = $c.netStepMs; width = $c.captureWidthMs } }
# A2: a tool that survives its kill
$ping = Join-Path $env:SystemRoot 'System32\ping.exe'
$sv = T { Invoke-ClocksPowerBounded $ping '-n 30 127.0.0.1' 800 { param($p) throw 'kill refused' } }
$r['a2Survivor'] = T { @{ timedOut = $sv.timedOut; survived = $sv.survived; hasPid = ([int]$sv.pid -gt 0) } }
try { if ([int]$sv.pid -gt 0) { Stop-Process -Id ([int]$sv.pid) -Force -ErrorAction SilentlyContinue } } catch { }
$kd = T { Invoke-ClocksPowerBounded $ping '-n 30 127.0.0.1' 800 }
$r['a2Killed'] = T { @{ timedOut = $kd.timedOut; survived = $kd.survived } }
$qk = T { Invoke-ClocksPowerBounded $ping '-n 1 127.0.0.1' 15000 }
$r['a2Quick'] = T { @{ ok = $qk.ok; timedOut = $qk.timedOut; survived = $qk.survived } }
$cl = T { Get-ClocksPowerCounterList $ping 800 '-n 30 127.0.0.1' { param($p) throw 'kill refused' } }
$r['a2List'] = T { @{ lines = @($cl.lines).Count; why = $cl.why } }
$r['a2Preflight'] = T { @((Test-ClocksPowerPreflightSurvivor @{ powerPlan = 'UNAVAILABLE(powercfg-survivor)' } @{ why = $null }), (Test-ClocksPowerPreflightSurvivor @{ powerPlan = 'UNAVAILABLE(powercfg-timeout)' } @{ why = 'energy-meter-enumeration-survivor' }),
    (Test-ClocksPowerPreflightSurvivor @{ powerPlan = 'UNAVAILABLE(powercfg-timeout)' } @{ why = 'energy-meter-enumeration-timeout' }), (Test-ClocksPowerPreflightSurvivor $null $null), (Test-ClocksPowerPreflightSurvivor @{ powerPlan = [ordered]@{ name = 'Balanced'; guid = 'x' } } @{ why = $null })) }
# A3: the bytes come from the held handle, never from the path
$p3 = Join-Path $env:CP_TMP 'a3-held.csv'
$foreign = Join-Path $env:CP_TMP 'a3-foreign.csv'
[IO.File]::WriteAllText($p3, "orig,1`r`n", [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText($foreign, "foreign,9`r`n", [Text.UTF8Encoding]::new($false))
$hold = [IO.File]::Open($p3, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
$st = [ordered]@{ owned = $true; hold = $hold }; $stopped = @{ stopped = $true }
$rd = Read-ClocksPowerSource $foreign $st $stopped
$r['a3FromHold'] = T { @{ text = $rd.text; bytes = $rd.bytes; shaIsOrig = ($rd.sha256 -ceq (Get-FileHash -LiteralPath $p3 -Algorithm SHA256).Hash.ToLowerInvariant()) } }
$r['a3NoHold'] = ($null -eq (Read-ClocksPowerSource $foreign ([ordered]@{ owned = $true; hold = $null }) $stopped))
$closed = [IO.File]::Open($p3, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite); $closed.Dispose()
$r['a3ClosedHold'] = ($null -eq (Read-ClocksPowerSource $foreign ([ordered]@{ owned = $true; hold = $closed }) $stopped))
# a failed first read leaves the hold open, the path cannot be replaced meanwhile, and the retry reads the same handle
$lk = [IO.File]::Open($p3, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::ReadWrite)
$lk.Lock(0, 4)
$first = Read-ClocksPowerSource $p3 $st $stopped
$r['a3First'] = ($null -eq $first)
$r['a3HoldCanReadAfterFail'] = $hold.CanRead
$replaced = $true
try { Move-Item -LiteralPath $foreign -Destination $p3 -Force -ErrorAction Stop } catch { $replaced = $false }
$r['a3Replaced'] = $replaced
$lk.Unlock(0, 4); $lk.Dispose()
$second = Read-ClocksPowerSource $p3 $st $stopped
$r['a3Second'] = T { @{ text = $second.text } }
$hold.Dispose()
J $r
"""


@requires_windows_pwsh
class ClocksPowerRoundSevenTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r7-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R7, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None
        cls.text = lf(GENERATOR.read_text(encoding="utf-8"))

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_r7_the_cpu_summary_discloses_the_observed_row_gaps(self) -> None:
        self.assertEqual(self.r["cpuGaps"], {"status": "ok", "gaps": {"n": 4, "minMs": 1000.0, "medianMs": 1000.0, "maxMs": 1000.0}})
        self.assertEqual(self.r["gapsOneRow"], "UNAVAILABLE(fewer-than-two-rows)")
        self.assertEqual(self.r["gapsNotStarted"], "UNAVAILABLE(start-not-reached)")
        self.assertEqual(self.r["gapStats"], {"n": 3, "minMs": 1000.0, "medianMs": 2000.0, "maxMs": 3000.0})

    def test_r7_a1_the_net_step_bound_includes_the_capture_width(self) -> None:
        self.assertEqual(self.r["a1ShapeAdv"], {"net": 240.0, "width": 20.0})
        self.assertEqual(self.r["a1Adv"], "sample-clock-unverified", "the adversary input: net 240 with 20 ms brackets reads as 260 against a real +260 ms step")
        self.assertEqual(self.r["a1AdvNeg"], "sample-clock-unverified", "either sign")
        self.assertIsNone(self.r["a1Boundary"], "net 245 + width 5 is 250, the bound itself")
        self.assertEqual(self.r["a1Over"], "sample-clock-unverified")
        self.assertIsNone(self.r["a1NoWidth250"], "no width is width 0: the older 250 stays ok")
        self.assertEqual(self.r["a1NoWidth251"], "sample-clock-unverified")

    def test_r7_a2_a_tool_that_survives_the_kill_is_reported_and_typed(self) -> None:
        self.assertEqual(self.r["a2Survivor"], {"timedOut": True, "survived": True, "hasPid": True})
        self.assertEqual(self.r["a2Killed"], {"timedOut": True, "survived": False}, "an ordinary kill leaves no survivor")
        self.assertEqual(self.r["a2Quick"], {"ok": True, "timedOut": False, "survived": False})
        self.assertEqual(self.r["a2List"], {"lines": 0, "why": "energy-meter-enumeration-survivor"})
        self.assertEqual(self.r["a2Preflight"], [True, True, False, False, False])

    def test_r7_a2_the_job_starts_neither_sampler_beside_a_survivor_and_budgets_the_kill_waits(self) -> None:
        bounded = re.search(r"(?ms)^function Invoke-ClocksPowerBounded\b.*?^}", self.text)
        self.assertIsNotNone(bounded)
        self.assertIn("Kill($true)", bounded.group(0), "the tree is killed, then the process")
        platform = re.search(r"(?ms)^function Get-ClocksPowerPlatform\b.*?^}", self.text)
        self.assertIsNotNone(platform)
        self.assertIn("UNAVAILABLE(powercfg-survivor)", platform.group(0))
        self.assertEqual(len(re.findall(r"(?m)^function Test-ClocksPowerPreflightSurvivor\b", self.text)), 1)
        self.assertEqual(self.text.count("${function:Test-ClocksPowerPreflightSurvivor}"), 1, "the job carries the helper")
        self.assertEqual(self.text.count("${function:Get-ClocksPowerRowGapStats}"), 1, "the job carries the gap helper")
        self.assertIn("$timeBudget['clocksPowerSec'] = 60", self.text)

    def test_r7_the_generator_names_no_engine_type_the_publish_write_scan_reads_as_a_session_carrier(self) -> None:
        """r6 added an in-process runspace for the dGPU read, and a powershell or scriptblock type token anywhere in the generator makes the splice scan
        (attr3_publish_write_scan.ps1, Test-TreeNamesSessionCarrier) treat every unfoldable member name as a session-state reach: five tests of
        test_attr3_spliced_body_scan.py went red (110 passed on the base). The scan's own pattern is mirrored here."""
        hits = re.findall(r"(?i)\[(?:[a-z_][a-z0-9_]*\.)*(?:runspace|runspacefactory|powershell|sessionstate|sessionstateproxy|psvariable|psvariableintrinsics|engineintrinsics|psmoduleinfo|commandinfo|functioninfo|scriptblock|pshost|pscmdlet)\]", self.text)
        self.assertEqual(hits, [], "an engine type token in the generator trips the splice scan's unproven-binding")

    def test_r7_a3_a_csv_is_read_from_the_held_handle_never_from_the_path(self) -> None:
        # r3 (adversary aac4c53a A8): the bytes are read through a second, writer-excluding handle on the path that must carry the hold's file identity, so a
        # path naming a foreign file is refused outright (never its bytes, never a read that pretends to be the hold's)
        self.assertEqual(self.r["a3FromHold"], {"text": None, "bytes": None, "shaIsOrig": False}, "the path argument names a foreign file: no read")
        self.assertTrue(self.r["a3NoHold"], "no hold: nothing is read, whatever the path holds")
        self.assertTrue(self.r["a3ClosedHold"], "a released hold is not a source")
        self.assertTrue(self.r["a3First"], "a byte-range lock makes the first read fail")
        self.assertTrue(self.r["a3HoldCanReadAfterFail"], "a failed read leaves the hold open")
        self.assertFalse(self.r["a3Replaced"], "the held name cannot be replaced while the hold is open")
        self.assertEqual(self.r["a3Second"], {"text": "orig,1\r\n"}, "the retry reads the same handle and gets the original bytes")

    def test_r7_a3_the_hold_is_closed_only_after_a_read_that_worked(self) -> None:
        sites = [ln.strip() for ln in self.text.splitlines() if "Close-ClocksPowerHold $clocksPower" in ln]
        self.assertGreaterEqual(len(sites), 2, "one in the metrics region, one in Publish-ClocksPowerFiles")
        for ln in sites:
            self.assertRegex(ln, r"if \(\$null -ne \$(?:script:)?clocksPowerCpuRead\) \{ Close-ClocksPowerHold ", ln)


# Round 10 (SCOPE CUT, hub ruling 2026-11-20T18:25Z): the GPU (nvidia-smi) clocks/power collection LEAVES this PR (card BENCH-GPU-CLOCKS-FLUSH-1 owns it:
# the venue never produced an accepted GPU sample, 0 of 51, and 5 of the 13 adversary majors of passes 3-8 were GPU-only). The block says
# `gpu: not collected (BENCH-GPU-CLOCKS-FLUSH-1)` in one field; Start-UtilSampleGpu is master's bytes again; no gpu sampler process is started. And ONE
# pre-launch deadline for the CPU half (adversary 0fe206f2 A1): past it the CPU half records `skipped: pre-launch deadline` and the leg runs unchanged.
GPU_NOT_COLLECTED = "not collected (BENCH-GPU-CLOCKS-FLUSH-1)"

DRIVER_R10 = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
function T($sb) { try { & $sb } catch { 'ERR: ' + $_.Exception.Message } }
$r = [ordered]@{}
$cst = [TimeZoneInfo]::FindSystemTimeZoneById('Central Standard Time')
$running = [ordered]@{ status = 'running'; reason = $null }
$win = [ordered]@{ startUtc = [DateTime]::new(2026, 11, 1, 14, 0, 3, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 11, 1, 14, 0, 50, 0, [DateTimeKind]::Utc); clockWhy = $null }
$plat = [ordered]@{ powerPlan = 'Balanced'; acState = 'ac'; display = 'x' }
$inv = [Globalization.CultureInfo]::InvariantCulture
$t = "`"(PDH-CSV 4.0) (Central Standard Time)(360)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n"
foreach ($s in @(10, 11, 12, 13, 14)) { $t += ("`"11/01/2026 08:00:{0}.000`",`"100.0`",`"2000.0`"`n" -f $s) }
$cpuOk = T { Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv $t $cst) $running $win $null ([ordered]@{ intervalMs = 1000; netStepMs = 0; captureWidthMs = 5 }) }
$b = T { Get-ClocksPowerBlock $cpuOk $plat $win $false 1000 'cpu-clocks.csv' }
$r['block'] = T { @{ status = $b.status; reason = $b.reason; gpu = $b.gpu; keys = @($b.Keys); cpuRaw = $b.cpu.rawFile } }
$bn = T { Get-ClocksPowerBlock $null $null $null $false 1000 'UNAVAILABLE(not-published)' }
$r['blockNone'] = T { @{ status = $bn.status; gpu = $bn.gpu } }
$skipped = T { Get-ClocksPowerCpuSummary $null ([ordered]@{ status = 'unavailable'; reason = 'skipped: pre-launch deadline' }) $win }
$bs = T { Get-ClocksPowerBlock $skipped $plat $win $false 1000 'UNAVAILABLE(not-published)' }
$r['blockSkipped'] = T { @{ status = $bs.status; reason = [string]$bs.reason; gpu = $bs.gpu; cpuStatus = $bs.cpu.status } }
$cpuNoWin = T { Get-ClocksPowerCpuSummary (ConvertFrom-ClocksPowerCpuCsv $t $cst) $running $null }
$bw = T { Get-ClocksPowerBlock $cpuNoWin $plat $null $false 1000 'cpu-clocks.csv' }
$r['blockNoWindow'] = T { @{ status = $bw.status; reason = [string]$bw.reason } }
# the pre-launch deadline: ONE stopwatch at entry, every step reads what is left of it
$w = [Diagnostics.Stopwatch]::StartNew()
$r['leftFresh'] = T { [int](Get-ClocksPowerPreLaunchLeftMs $w 20000) }
$r['leftPast'] = T { [int](Get-ClocksPowerPreLaunchLeftMs $w 0) }
$ping = Join-Path ([Environment]::SystemDirectory) 'ping.exe'
$w2 = [Diagnostics.Stopwatch]::StartNew()
$sw = [Diagnostics.Stopwatch]::StartNew()
$stalled = T { Get-ClocksPowerPreLaunchList $ping $w2 900 '-n 30 127.0.0.1' }
$r['stalledMs'] = $sw.ElapsedMilliseconds
$r['stalled'] = T { @{ lines = @($stalled.lines).Count; why = $stalled.why; past = $stalled.pastDeadline } }
$w3 = [Diagnostics.Stopwatch]::StartNew(); Start-Sleep -Milliseconds 60
$sw.Restart()
$past = T { Get-ClocksPowerPreLaunchList $ping $w3 10 '-n 30 127.0.0.1' }
$r['pastMs'] = $sw.ElapsedMilliseconds
$r['past'] = T { @{ lines = @($past.lines).Count; why = $past.why; past = $past.pastDeadline } }
# the system directory comes from the OS, never from an inherited environment variable (a SystemRoot on a slow share was the adversary's input)
$oldSys = $env:SystemRoot
try {
    $env:SystemRoot = '\\slow-share-a\win'
    $sw.Restart()
    $r['typeperfUncEnv'] = T { Resolve-ClocksPowerTypeperf }
    $r['typeperfUncEnvMs'] = $sw.ElapsedMilliseconds
} finally { $env:SystemRoot = $oldSys }
$r['typeperfExpected'] = (Join-Path ([Environment]::SystemDirectory) 'typeperf.exe')
J $r
"""


@requires_windows_pwsh
class ClocksPowerRoundTenTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r10-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R10, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None
        cls.text = lf(GENERATOR.read_text(encoding="utf-8"))

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_r10_the_output_says_gpu_not_collected_in_one_field(self) -> None:
        b = self.r["block"]
        self.assertEqual(b["gpu"], GPU_NOT_COLLECTED)
        self.assertEqual((b["status"], b["reason"]), ("ok", None), "the CPU half alone decides the status")
        self.assertEqual(b["cpuRaw"], "cpu-clocks.csv")
        self.assertEqual(self.r["blockNone"]["gpu"], GPU_NOT_COLLECTED, "a block with nothing else still says it")
        self.assertNotIn("gpu-clocks", json.dumps(b), "no raw GPU file is named")

    def test_r10_the_status_is_the_cpu_halfs_and_a_skipped_cpu_half_is_typed(self) -> None:
        self.assertEqual(self.r["blockSkipped"], {"status": "unavailable", "reason": "cpu=unavailable(skipped: pre-launch deadline)", "gpu": GPU_NOT_COLLECTED,
                                                  "cpuStatus": "unavailable(skipped: pre-launch deadline)"})
        self.assertEqual(self.r["blockNoWindow"], {"status": "partial", "reason": "cpu=partial(no_window)+window=no_window"})

    def test_r10_no_gpu_sampler_is_started_and_the_job_carries_no_gpu_collection(self) -> None:
        for name in ("Resolve-ClocksPowerNvidiaSmi", "Start-ClocksPowerGpu", "Invoke-ClocksPowerDStateBounded", "Get-ClocksPowerGpuSummary", "ConvertFrom-ClocksPowerGpuCsv",
                     "ConvertFrom-ClocksPowerGpuRow", "Get-ClocksPowerThrottleNames"):
            self.assertNotIn(name, self.text, f"{name} left this PR (BENCH-GPU-CLOCKS-FLUSH-1 owns it)")
        self.assertNotIn("gpu-clocks.csv", self.text)
        self.assertNotIn("clocks_throttle_reasons", self.text)
        self.assertNotIn("--query-gpu=timestamp,clocks.gr", self.text)
        self.assertNotIn("QueryArgs", self.text, "Start-UtilSampleGpu has no caller-supplied query any more")
        spliced = re.search(r"(?ms)\$cwFunctions = Get-CorePartitionFunctionSource @\((.*?)\) \"`n\"", self.text)
        self.assertIsNotNone(spliced)
        for name in ("Start-UtilSampleGpu", "Resolve-UtilSampleNvidiaSmi", "Get-UtilSampleDgpuState"):
            self.assertNotIn("${function:" + name + "}", spliced.group(1), f"the clocks job does not carry {name}")

    def test_r10_start_util_sample_gpu_carries_no_clocks_collection(self) -> None:
        """r2 (adversary 0ee76eb4 A9): a sha256 pin of the whole function broke on any unrelated comment; what matters is that the util sampler's GPU starter
        carries no clocks/power query (the GPU half left this PR), so its CODE (comments dropped) is checked for that, by name."""
        fn = re.search(r"(?ms)^function Start-UtilSampleGpu\b.*?^}", self.text)
        self.assertIsNotNone(fn)
        code = "\n".join(ln for ln in fn.group(0).splitlines() if not ln.lstrip().startswith("#"))
        for token in ("QueryArgs", "ClocksPower", "clocksPower", "clocks_throttle", "clocks.gr", "clocks.mem", "power.limit", "gpu-clocks"):
            self.assertNotIn(token, code, f"Start-UtilSampleGpu carries {token}")
        params = re.search(r"^function Start-UtilSampleGpu\s*\(([^)]*)\)", fn.group(0))
        self.assertIsNotNone(params, "Start-UtilSampleGpu declares its parameters")
        self.assertNotRegex(params.group(1), r"(?i)\$(?:query|clocks)", "no caller-supplied query or clocks parameter")

    def test_r2_a9_a_comment_in_start_util_sample_gpu_does_not_break_the_check(self) -> None:
        fn = re.search(r"(?ms)^function Start-UtilSampleGpu\b.*?^}", self.text)
        self.assertIsNotNone(fn)
        commented = fn.group(0).replace("\n", "\n    # Comment only.\n", 1)
        code = "\n".join(ln for ln in commented.splitlines() if not ln.lstrip().startswith("#"))
        original = "\n".join(ln for ln in fn.group(0).splitlines() if not ln.lstrip().startswith("#"))
        self.assertEqual(code, original, "the adversary's comment-only edit leaves the checked code unchanged")

    def test_r10_one_pre_launch_deadline_cuts_a_stalled_probe(self) -> None:
        self.assertGreater(self.r["leftFresh"], 15000)
        self.assertEqual(self.r["leftPast"], 0)
        s = self.r["stalled"]
        self.assertEqual((s["lines"], s["why"], s["past"]), (0, "energy-meter-enumeration-timeout", False), "a 30 s probe is cut at what is left of the deadline")
        self.assertLess(self.r["stalledMs"], 8000)
        p = self.r["past"]
        self.assertEqual((p["lines"], p["why"], p["past"]), (0, "pre-launch-deadline", True), "past the deadline nothing is started")
        self.assertLess(self.r["pastMs"], 1500, "no process is started once the deadline has passed")

    def test_r10_the_cpu_half_is_skipped_past_the_deadline_and_the_job_reads_one_stopwatch(self) -> None:
        self.assertIn("'skipped: pre-launch deadline'", self.text)
        job = re.search(r"(?ms)\$cwPre = \$cwOpen.*?'@ \+ \"`n\" \+ \$cwClose", self.text)
        self.assertIsNotNone(job)
        self.assertEqual(len(re.findall(r"\[Diagnostics\.Stopwatch\]::StartNew\(\)", job.group(0))), 1, "ONE deadline stopwatch at the entry of the clocks-power preflight")
        self.assertLess(job.group(0).index("[Diagnostics.Stopwatch]::StartNew()"), job.group(0).index("Invoke-ClocksPowerPreflight $clocksPowerPreWatch $clocksPowerPreBudgetMs"), "taken before the first pre-launch read")
        self.assertLess(job.group(0).index("Invoke-ClocksPowerPreflight $clocksPowerPreWatch"), job.group(0).index("Start-ClocksPowerCpu $clocksPowerTypeperf $clocksPowerCpuCsv $clocksPowerIntervalMs $clocksPowerCounters $clocksPowerPreWatch $clocksPowerPreBudgetMs"),
                        "the start reads the same deadline once more right before Process.Start (adversary 55568951 A2)")
        self.assertNotIn("$cwStart", self.text, "one start region")

    def test_r10_the_system_directory_comes_from_the_os_not_from_an_environment_variable(self) -> None:
        self.assertEqual(self.r["typeperfUncEnv"], self.r["typeperfExpected"], "an inherited SystemRoot on a share is not consulted")
        self.assertLess(self.r["typeperfUncEnvMs"], 2000)
        for fname in ("Resolve-ClocksPowerTypeperf", "Get-ClocksPowerPlatform"):
            fn = re.search(r"(?ms)^function " + fname + r"\b.*?^}", self.text)
            self.assertIsNotNone(fn, fname)
            self.assertNotIn("env:SystemRoot", fn.group(0), fname)
            self.assertIn("[Environment]::SystemDirectory", fn.group(0), fname)


# BENCH-CLOCKS-POWER-LOG-CPU-1 r1 (TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): the pre-launch deadline swept across both of its bounds (what is left reaching 0,
# and the listing's own 4 s cap), deterministically: the deadline stopwatch is STOPPED, so its elapsed E is frozen, and the budget is E + d for d from
# -1000 to 6000 ms in 250 ms steps (29 points). The Energy Meter listing is replaced by a recorder, so no process runs and the sweep reads the exact
# timeout each point hands the bounded call (the work inside the deadline).
DRIVER_DEADLINE_SWEEP = r"""
function Get-ClocksPowerCounterList([string]$TypeperfPath, [int]$TimeoutMs = 4000, [string]$Arguments = '-qx "Energy Meter"', $KillAction = $null, $Watch = $null, [int]$BudgetMs = 0, $Starter = $null) {
    $script:calls.Add($TimeoutMs)
    [ordered]@{ lines = @('\Energy Meter(RAPL_Package0_PKG)\Power'); why = $null }
}
$sw = [Diagnostics.Stopwatch]::StartNew()
$sw.Stop()
$e = [int]$sw.ElapsedMilliseconds
$points = [Collections.Generic.List[object]]::new()
for ($d = -1000; $d -le 6000; $d += 250) {
    $script:calls = [Collections.Generic.List[int]]::new()
    $left = Get-ClocksPowerPreLaunchLeftMs $sw ($e + $d)
    $list = Get-ClocksPowerPreLaunchList 'C:\fake\typeperf.exe' $sw ($e + $d)
    $points.Add([ordered]@{ d = $d; left = $left; past = [bool]$list.pastDeadline; why = $list.why; calls = @($script:calls) })
}
$o = [ordered]@{ elapsed = $e; points = @($points); leftNoWatch = (Get-ClocksPowerPreLaunchLeftMs $null 20000) }
$o | ConvertTo-Json -Depth 6 -Compress
"""


@requires_windows_pwsh
class ClocksPowerPreLaunchDeadlineSweepTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-sweep-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_DEADLINE_SWEEP, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_sweep_the_deadline_across_zero_left_and_the_listing_cap(self) -> None:
        points = self.r["points"]
        self.assertEqual(len(points), 29, "d = -1000 .. 6000 ms in 250 ms steps")
        for p in points:
            d = p["d"]
            calls = p["calls"] if isinstance(p["calls"], list) else [p["calls"]]
            with self.subTest(d=d):
                self.assertEqual(p["left"], max(0, d), "what is left is the budget minus the frozen elapsed, never below 0")
                if d <= 0:
                    self.assertEqual((p["past"], p["why"], calls), (True, "pre-launch-deadline", []), "at or past the deadline nothing is started")
                else:
                    self.assertFalse(p["past"])
                    self.assertEqual(calls, [min(4000, d)], "the listing gets what is left, capped at its own 4 s")
        self.assertIn(0, [p["d"] for p in points])
        self.assertIn(4000, [p["d"] for p in points])

    def test_a_missing_stopwatch_reads_as_no_time_left(self) -> None:
        self.assertEqual(self.r["leftNoWatch"], 0, "no deadline stopwatch fails toward skipping the CPU half, never toward an unbounded read")


# BENCH-CLOCKS-POWER-LOG-CPU-1 r1, adversary 0ee76eb4 A6: a short backward row is dropped by the parser; the next kept row must not borrow the row before it
# as its interval start, and a window over a stream with a dropped row is unverified. The adversary's exact input, plus every position of one dropped row in a
# five-row stream (each kept row after the drop starts unknown).
DRIVER_R1_A6 = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
$utcZ = [TimeZoneInfo]::Utc
$hdr = "`"(PDH-CSV 4.0) (UTC)(0)`",`"\\B\Processor Information(_Total)\% Processor Performance`",`"\\B\Processor Information(_Total)\Processor Frequency`"`n"
$t = $hdr + "`"12/07/2026 12:00:10.000`",`"100`",`"3000`"`n" + "`"12/07/2026 12:00:09.000`",`"100`"`n" + "`"12/07/2026 12:00:11.000`",`"100`",`"3000`"`n"
$p = ConvertFrom-ClocksPowerCpuCsv $t $utcZ
$win = [ordered]@{ startUtc = [DateTime]::new(2026, 12, 7, 12, 0, 10, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 12, 7, 12, 0, 12, 0, [DateTimeKind]::Utc); clockWhy = $null }
$stop = [ordered]@{ stopped = $true; exitedBeforeStop = $false; why = $null }
$cpu = Get-ClocksPowerCpuSummary $p ([ordered]@{ status = 'running'; reason = $null }) $win $stop ([ordered]@{ intervalMs = 1000; netStepMs = 0; captureWidthMs = 0 })
$positions = [Collections.Generic.List[object]]::new()
for ($drop = 1; $drop -le 3; $drop++) {
    $s = $hdr
    for ($i = 0; $i -lt 5; $i++) {
        if ($i -eq $drop) { $s += ("`"12/07/2026 12:00:{0:00}.000`",`"100`"`n" -f (10 + $i)) } else { $s += ("`"12/07/2026 12:00:{0:00}.000`",`"100`",`"3000`"`n" -f (10 + $i)) }
    }
    $q = ConvertFrom-ClocksPowerCpuCsv $s $utcZ
    $positions.Add([ordered]@{ drop = $drop; unparseable = $q.unparseable; from = @($q.rows | ForEach-Object { if ($null -eq $_.fromUtc) { 'null' } else { $_.fromUtc.ToString('HH:mm:ss') } }) })
}
# r2 pass 2 (adversary 55568951 A6): a torn last row, a malformed interior row (three quoted tokens, not a typeperf row) and a blank interior line each leave
# the window unverified; the adversary's exact inputs, against the same stream without them (ok)
$w2 = [ordered]@{ startUtc = [DateTime]::new(2026, 12, 7, 14, 0, 0, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 12, 7, 14, 0, 3, 0, [DateTimeKind]::Utc); clockWhy = $null }
$h2 = "`"(PDH-CSV 4.0)`",`"\\HOST\Processor Information(_Total)\% Processor Performance`",`"\\HOST\Processor Information(_Total)\Processor Frequency`"`n"
$r0 = "`"12/07/2026 14:00:00.000`",`"100`",`"3000`"`n"; $r1 = "`"12/07/2026 14:00:01.000`",`"100`",`"3000`"`n"; $r2 = "`"12/07/2026 14:00:02.000`",`"100`",`"3000`"`n"
$chk = [ordered]@{ intervalMs = 1000; netStepMs = 0; captureWidthMs = 0 }
$run = [ordered]@{ status = 'running'; reason = $null }
function S2($text) { $q = ConvertFrom-ClocksPowerCpuCsv $text $utcZ; [ordered]@{ status = (Get-ClocksPowerCpuSummary $q $run $w2 $stop $chk).status; torn = [bool]$q.tornTail; unparseable = $q.unparseable; blank = $q.blankLines } }
$pass2 = [ordered]@{
    clean = (S2 ($h2 + $r0 + $r1 + $r2))
    torn = (S2 ($h2 + $r0 + $r1 + $r2 + "`"12/07/2026 13:59:59.000`",`"100"))
    malformed = (S2 ($h2 + $r0 + "`"12/07/2026 14:00:01.000`";`"100`"/`"9000`"`n" + $r2))
    blank = (S2 ($h2 + $r0 + "   `n" + $r1 + $r2))
    tornInStamp = (S2 ($h2 + $r0 + $r1 + $r2 + "`"12/07/2026 14:00:0"))
    tornRising = (S2 ($h2 + $r0 + $r1 + $r2 + "`"12/07/2026 14:00:03.000`",`"10"))
    # r2 pass 3 (adversary aac4c53a A5): a whole torn stamp nine seconds on (a gap off the cadence ending inside Play)
    tornGap = (S2 ($h2 + $r0 + $r1 + $r2 + "`"12/07/2026 14:00:11.000`","))
    # r2 pass 3 (adversary aac4c53a A6): a malformed header (';', a garbage PDH marker, core 0's percentage), and a header naming one counter twice
    badHeader = (S2 ("`"(PDH-CSV garbage`";`"\\VENUE\Processor Information(0,0)\% Processor Performance`",`"\\VENUE\Processor Information(_Total)\Processor Frequency`"`n" + $r0 + $r1 + $r2))
    coreZero = (S2 ("`"(PDH-CSV 4.0)`",`"\\VENUE\Processor Information(0,0)\% Processor Performance`",`"\\VENUE\Processor Information(_Total)\Processor Frequency`"`n" + $r0 + $r1 + $r2))
    twice = (S2 ("`"(PDH-CSV 4.0)`",`"\\H\Processor Information(_Total)\% Processor Performance`",`"\\H\Processor Information(_Total)\% Processor Performance`"`n" + $r0 + $r1 + $r2))
}
$est = [TimeZoneInfo]::FindSystemTimeZoneById('Eastern Standard Time')
$hE = "`"(PDH-CSV 4.0) (Eastern Standard Time)(300)`",`"\\H\Processor Information(_Total)\% Processor Performance`",`"\\H\Processor Information(_Total)\Processor Frequency`"`n"
$qE = ConvertFrom-ClocksPowerCpuCsv ($hE + "`"11/01/2026 00:59:58.000`",`"100`",`"3000`"`n`"11/01/2026 00:59:59.000`",`"100`",`"3000`"`n`"11/01/2026 01:00:00.000`",") $est
$wE = [ordered]@{ startUtc = [DateTime]::new(2026, 11, 1, 4, 59, 57, 0, [DateTimeKind]::Utc); endUtc = [DateTime]::new(2026, 11, 1, 5, 30, 0, 0, [DateTimeKind]::Utc); clockWhy = $null }
$pass2['tornAmbiguous'] = [ordered]@{ status = (Get-ClocksPowerCpuSummary $qE $run $wE $stop $chk).status; torn = [bool]$qE.tornTail }
J ([ordered]@{ unparseable = $p.unparseable; kept = $p.rows.Count; lastFromNull = ($null -eq $p.rows[$p.rows.Count - 1].fromUtc); status = $cpu.status; samples = $cpu.samples; positions = @($positions); pass2 = $pass2 })
"""


@requires_windows_pwsh
class ClocksPowerAdversaryR1Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r1-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R1_A6, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a6_a_dropped_backward_row_leaves_the_next_interval_start_unknown_and_the_window_unverified(self) -> None:
        self.assertEqual((self.r["unparseable"], self.r["kept"]), (1, 2))
        self.assertTrue(self.r["lastFromNull"], "the row after a dropped row does not borrow 12:00:10 as its start")
        self.assertEqual(self.r["status"], "unavailable(sample-clock-unverified)", "a reversal the parser dropped is never an ok window")
        self.assertEqual(self.r["samples"], 0)

    def test_pass2_a6_a_torn_tail_a_malformed_row_or_a_blank_line_leaves_the_window_unverified(self) -> None:
        p = self.r["pass2"]
        self.assertEqual(p["clean"]["status"], "ok", "the same stream without the defect is ok")
        self.assertEqual((p["torn"]["status"], p["torn"]["torn"]), ("unavailable(sample-clock-unverified)", True))
        self.assertEqual((p["malformed"]["status"], p["malformed"]["unparseable"]), ("unavailable(sample-clock-unverified)", 1), "9000 MHz from a non-row is never admitted")
        self.assertEqual((p["blank"]["status"], p["blank"]["blank"]), ("unavailable(sample-clock-unverified)", 1))
        # a torn row cut inside its stamp is the stop's kill landing mid-write, and a torn row whose whole stamp rises is no reversal: both stay ok
        self.assertEqual((p["tornInStamp"]["status"], p["tornInStamp"]["torn"]), ("ok", True))
        self.assertEqual((p["tornRising"]["status"], p["tornRising"]["torn"]), ("ok", True))

    def test_pass3_a5_a_whole_torn_stamp_off_the_cadence_or_ambiguous_is_unverified(self) -> None:
        p = self.r["pass2"]
        self.assertEqual((p["tornGap"]["status"], p["tornGap"]["torn"]), ("unavailable(sample-clock-unverified)", True))
        self.assertEqual((p["tornAmbiguous"]["status"], p["tornAmbiguous"]["torn"]), ("unavailable(sample-clock-unverified)", True))

    def test_pass3_a6_the_header_binds_only_the_total_counters_once(self) -> None:
        p = self.r["pass2"]
        self.assertEqual(p["badHeader"]["status"], "unavailable(typeperf-unparseable)")
        self.assertEqual(p["twice"]["status"], "unavailable(typeperf-unparseable)")
        self.assertNotEqual(p["coreZero"]["status"], "ok", "core 0's percentage is never bound as the _Total one")

    def test_a6_every_position_of_a_dropped_row_breaks_the_chain_once(self) -> None:
        for p in self.r["positions"]:
            with self.subTest(drop=p["drop"]):
                expected = ["null"] + [f"12:00:{10 + i - 1:02d}" if (i - 1) != p["drop"] else "null" for i in range(1, 5) if i != p["drop"]]
                self.assertEqual(p["unparseable"], 1)
                self.assertEqual(p["from"], expected)


# BENCH-CLOCKS-POWER-LOG-CPU-1 r1, adversary 0ee76eb4 A7: a criterion that names a clocks/power scalar is refused by the shared shape check (the leg and the lease
# batch's preflight), wherever it sits; the adversary's two criteria, a nested backend array, another set and a case variant; a criterion on any other metric
# is not refused by it.
@requires_windows_pwsh
class ClocksPowerCriteriaRefusalTests(unittest.TestCase):
    SCRIPT = ("$spec = $env:DVE_SPEC_JSON | ConvertFrom-Json -NoEnumerate\n"
              "$r = Get-DvLegSpecShapeRefusal -Spec $spec\n"
              "Write-Output ('REFUSAL=' + $r)")

    def refusal(self, criteria: dict) -> str:
        spec = json.loads((DV / "legs" / "m16-1243-headroom-stage-fullscreen-s1-clocks.json").read_text(encoding="utf-8"))
        spec["criteria"] = criteria
        proc = run_pwsh(["-Command", f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n" + self.SCRIPT], env_extra={"DVE_SPEC_JSON": json.dumps(spec)})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return next(l for l in proc.stdout.splitlines() if l.startswith("REFUSAL="))[len("REFUSAL="):]

    def test_a7_a_criterion_on_a_clocks_power_scalar_is_refused_wherever_it_sits(self) -> None:
        cases = {
            "eq ok (adversary)": {"acceptance": {"cpu": [{"metric": "clocksPowerStatus", "op": "eq", "value": "ok"}]}},
            "ge 0 (adversary)": {"acceptance": {"cpu": [{"metric": "clocksPowerStatus", "op": "ge", "value": 0}]}},
            "supplementary set": {"acceptance": {"cpu": []}, "supplementary": {"cuda": [{"metric": "clocksPower", "op": "eq", "value": "x"}]}},
            "case variant": {"acceptance": {"cpu": [{"metric": "ClocksPowerStatus", "op": "eq", "value": "ok"}]}},
            "after another row": {"acceptance": {"cpu": [{"metric": "cpuFrames", "op": "ge", "value": 1}, {"metric": "clocksPowerStatus", "op": "ne", "value": "x"}]}},
            # r2 pass 2 (adversary 55568951 A1): Test-DvCriteria reads [string]$c.metric, so an array metric is the same name
            "array metric (adversary)": {"acceptance": {"cpu": [{"metric": ["clocksPowerStatus"], "op": "eq", "value": "ok"}]}},
            "array metric ge 0": {"acceptance": {"cpu": [{"metric": ["clocksPowerStatus"], "op": "ge", "value": 0}]}},
            "padded name": {"acceptance": {"cpu": [{"metric": " clocksPowerStatus", "op": "eq", "value": "ok"}]}},
        }
        for label, criteria in cases.items():
            with self.subTest(case=label):
                self.assertIn("clocks/power telemetry scalar", self.refusal(criteria))

    def test_a7_a_criterion_on_another_metric_is_not_refused_by_it(self) -> None:
        self.assertNotIn("clocks/power telemetry scalar", self.refusal({"acceptance": {"cpu": [{"metric": "cpuFrames", "op": "ge", "value": 1}]}}))

    def args_refusal(self, extra: dict) -> str:
        spec = json.loads((DV / "legs" / "m16-1243-headroom-stage-fullscreen-s1-clocks.json").read_text(encoding="utf-8"))
        spec["generatorArgs"] = {**spec["generatorArgs"], **extra}
        proc = run_pwsh(["-Command", f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n" + self.SCRIPT], env_extra={"DVE_SPEC_JSON": json.dumps(spec)})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return next(l for l in proc.stdout.splitlines() if l.startswith("REFUSAL="))[len("REFUSAL="):]

    def test_r2_a3_clocks_power_with_util_sample_is_refused_before_a_lease(self) -> None:
        """adversary 0ee76eb4 A3 (design call): the runner's shape check refuses the pair the generator refuses (the leg and the lease batch's preflight)."""
        self.assertIn("clocksPower and generatorArgs.utilSample are not set together", self.args_refusal({"clocksPower": True, "utilSample": True}))
        self.assertNotIn("utilSample are not set together", self.args_refusal({"clocksPower": True, "utilSample": False}))
        self.assertNotIn("utilSample are not set together", self.args_refusal({"clocksPower": False, "utilSample": True}))
        self.assertEqual(self.args_refusal({}), "", "the checked-in clocks leg is not refused")

    def test_r2_a8_a_json_interval_is_a_json_int_never_rounded(self) -> None:
        """adversary 0ee76eb4 A8: 250.0 parses as a double; it is refused before a lease opens (the team keys' convention), never rounded to 250."""
        for value in (250.0, 1000.4, 249, 5001, "1000", None):
            with self.subTest(value=value):
                self.assertIn("clocksPowerIntervalMs must be a whole number", self.args_refusal({"clocksPowerIntervalMs": value}))
        for value in (250, 1000, 5000):
            with self.subTest(value=value):
                self.assertNotIn("clocksPowerIntervalMs", self.args_refusal({"clocksPowerIntervalMs": value}))


# BENCH-CLOCKS-POWER-LOG-CPU-1 r2, adversary 0ee76eb4 A1 (TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1): the WHOLE preflight (powercfg, the two CIM reads, the Energy
# Meter listing, the decision) on a FAKE clock, through the bounded call's process seam and the platform read's CIM seam, so every wait it makes is measured
# against the deadline deterministically. Swept: the elapsed time at entry (0..21000 ms, both sides of the 20 s deadline and the r1 adversary's 17500/19990),
# powercfg's and the listing's natural exit time and post-kill exit time (fast, just under the 4 s cap, never with a kill that lands at once / after 1.8 s /
# after 2.5 s / never), and the CIM provider's answer time (fast, just under its 4 s cap, past it). 10 x 6 x 3 x 6 = 1080 points.
DRIVER_R2_PREFLIGHT_SWEEP = r"""
$script:clock = [ordered]@{ now = [int64]0 }
$watch = [pscustomobject]@{ tag = 'fake' }
$watch | Add-Member -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [int64]$script:clock.now }
$never = [int64]1000000000
function New-FakeStream([string]$Text) {
    $s = [pscustomobject]@{ text = $Text }
    $s | Add-Member -MemberType ScriptMethod -Name ReadToEndAsync -Value { [Threading.Tasks.Task]::FromResult([string]$this.text) }
    $s
}
function New-FakeProc([int64]$ExitAfter, [int64]$KillDelay, [string]$Out) {
    $o = [pscustomobject]@{ Id = 4242; ExitCode = 0; exitAt = [int64]($script:clock.now + $ExitAfter); killDelay = $KillDelay; StandardOutput = (New-FakeStream $Out); StandardError = (New-FakeStream '') }
    $o | Add-Member -MemberType ScriptProperty -Name HasExited -Value { [int64]$script:clock.now -ge [int64]$this.exitAt }
    $o | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {
        param([int]$ms)
        if ($ms -lt 0) { $script:negative++ }
        $script:waits.Add([int64]$ms)
        if ([int64]$this.exitAt -le [int64]$script:clock.now + $ms) { if ([int64]$this.exitAt -gt [int64]$script:clock.now) { $script:clock.now = [int64]$this.exitAt }; return $true }
        $script:clock.now = [int64]($script:clock.now + $ms); return $false
    }
    $o | Add-Member -MemberType ScriptMethod -Name Kill -Value { param($tree) if ([int64]$this.killDelay -ge 0) { $this.exitAt = [int64][Math]::Min([int64]$this.exitAt, [int64]$script:clock.now + [int64]$this.killDelay) } }
    $o | Add-Member -MemberType ScriptMethod -Name Dispose -Value { }
    $o
}
$starter = {
    param($psi)
    $script:starts.Add([int64]$script:clock.now)
    $isPc = ([string]$psi.FileName).EndsWith('powercfg.exe')
    $plan = $(if ($isPc) { $script:pcPlan } else { $script:listPlan })
    $out = $(if ($isPc) { 'Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)' } else { '\Energy Meter(RAPL_Package0_PKG)\Power' })
    New-FakeProc ([int64]$plan[0]) ([int64]$plan[1]) $out
}
$cim = {
    param($Class, $Sec)
    $script:cimCalls.Add([ordered]@{ sec = [int]$Sec; left = [int64]($script:budget - $script:clock.now) })
    $cap = [int64]$Sec * 1000
    if ($script:cimMs -gt $cap) { $script:clock.now = [int64]($script:clock.now + $cap); throw 'cim-timeout' }
    # no instances, as Get-CimInstance on a desktop with no battery: nothing is emitted
    $script:clock.now = [int64]($script:clock.now + $script:cimMs)
}
$script:budget = 20000
$script:negative = 0
$points = [Collections.Generic.List[object]]::new()
$plans = @(@(50, 0), @(3990, 0), @($never, 0), @($never, 1800), @($never, 2500), @($never, -1))
foreach ($pre in @(0, 5000, 10000, 12000, 15000, 17500, 19000, 19990, 20000, 21000)) {
    foreach ($pc in $plans) {
        foreach ($cimMs in @(10, 3999, 4500)) {
            foreach ($lp in $plans) {
                $script:clock.now = [int64]$pre
                $script:starts = [Collections.Generic.List[int64]]::new(); $script:waits = [Collections.Generic.List[int64]]::new(); $script:cimCalls = [Collections.Generic.List[object]]::new()
                $script:pcPlan = $pc; $script:listPlan = $lp; $script:cimMs = [int64]$cimMs
                $o = Invoke-ClocksPowerPreflight $watch $script:budget 'C:\fake\typeperf.exe' $starter $cim
                $points.Add([ordered]@{ pre = $pre; pc = "$($pc[0])/$($pc[1])"; cim = $cimMs; list = "$($lp[0])/$($lp[1])"; end = [int64]$script:clock.now; starts = @($script:starts); cimCalls = @($script:cimCalls);
                    start = [bool]$o.start; past = [bool]$o.pastDeadline; survivor = [bool]$o.survivor; listRead = [bool]$o.listRead
                    plan = $(if ($o.platform.powerPlan -is [string]) { $o.platform.powerPlan } else { 'name=' + $o.platform.powerPlan.name }); ac = [string]$o.platform.acState; why = [string]$o.list.why })
            }
        }
    }
}
# no deadline object at all: no time left, so nothing is started
$script:starts = [Collections.Generic.List[int64]]::new(); $script:cimCalls = [Collections.Generic.List[object]]::new()
$none = Invoke-ClocksPowerPreflight $null 20000 'C:\fake\typeperf.exe' $starter $cim
$noWatch = [ordered]@{ start = [bool]$none.start; past = [bool]$none.pastDeadline; starts = $script:starts.Count; cim = $script:cimCalls.Count }
# r2 pass 2 (adversary 55568951 A12): a tool that exits non-zero, or whose output is not read to its end, is a failed read, never evidence
$script:clock.now = [int64]0
$one = { param($psi) $script:nextProc }
$script:nextProc = New-FakeProc 50 0 'Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)'; $script:nextProc.ExitCode = 1
$pcExit1 = Get-ClocksPowerPlatform $watch 20000 $one $cim
$script:clock.now = [int64]0
$script:nextProc = New-FakeProc 50 0 '\Energy Meter(RAPL_Package0_PKG)\Power'; $script:nextProc.ExitCode = 1
$listExit1 = Get-ClocksPowerCounterList 'C:\fake\typeperf.exe' 4000 '-qx "Energy Meter"' $null $watch 20000 $one
$script:clock.now = [int64]0
$script:nextProc = New-FakeProc 50 0 'x'
$script:nextProc.StandardOutput = ([pscustomobject]@{ t = 1 } | Add-Member -MemberType ScriptMethod -Name ReadToEndAsync -Value { [Threading.Tasks.TaskCompletionSource[string]]::new().Task } -PassThru)
$undrained = Invoke-ClocksPowerBounded 'C:\fake\typeperf.exe' '-qx' 4000 $null $watch 19800 $one
$script:clock.now = [int64]0
$script:nextProc = New-FakeProc 50 0 'Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)'
$exit0 = Invoke-ClocksPowerBounded 'C:\fake\powercfg.exe' '/getactivescheme' 4000 $null $watch 20000 $one
# r2 pass 2 (adversary 55568951 A2): the typeperf start reads the deadline right before Process.Start
$tp = Join-Path ([Environment]::SystemDirectory) 'typeperf.exe'
$past = [pscustomobject]@{ ElapsedMilliseconds = [int64]20000 }
$skip = Start-ClocksPowerCpu $tp (Join-Path $env:CP_TMP 'skip-clocks.csv') 1000 @('\Processor Information(_Total)\Processor Frequency') $past 20000
try { if ($null -ne $skip.hold) { $skip.hold.Dispose() } } catch { }
# r2 pass 3 (adversary aac4c53a A3): a read that completes after the deadline is not accepted; A4: a wait that throws after the start kills the child and
# reports a survivor when it is still running
$script:clock.now = [int64]0
$late = New-FakeProc 20001 0 'Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)'
$late | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param([int]$ms) $script:clock.now = [int64]20001; return $true } -Force
$script:nextProc = $late
$lateRead = Invoke-ClocksPowerBounded 'C:\fake\powercfg.exe' '/getactivescheme' 4000 $null $watch 20000 $one
$script:clock.now = [int64]0
$throws = New-FakeProc $never -1 ''
$throws | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param([int]$ms) throw [IO.IOException]::new('wait failed') } -Force
$script:nextProc = $throws
$thrown = Invoke-ClocksPowerBounded 'C:\fake\powercfg.exe' '/getactivescheme' 4000 $null $watch 20000 $one
$script:clock.now = [int64]0
$script:cimMs = [int64]10
$lateCim = { param($Class, $Sec) $script:clock.now = [int64]20001; [pscustomobject]@{ BatteryStatus = 2 } }
$script:nextProc = New-FakeProc 50 0 'Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)'
$platLate = Get-ClocksPowerPlatform $watch 20000 $one $lateCim
$a12 = [ordered]@{ lateRead = [ordered]@{ ok = [bool]$lateRead.ok; past = [bool]$lateRead.pastDeadline }; thrown = [ordered]@{ ok = [bool]$thrown.ok; survived = [bool]$thrown.survived }; lateAc = [string]$platLate.acState; pcExit1 = [string]$pcExit1.powerPlan; listExit1 = [string]$listExit1.why; listExit1Lines = @($listExit1.lines).Count; undrained = [ordered]@{ ok = [bool]$undrained.ok; lines = @($undrained.lines).Count }; exit0 = [ordered]@{ ok = [bool]$exit0.ok; lines = @($exit0.lines).Count };
    startPast = [ordered]@{ status = [string]$skip.status; reason = [string]$skip.reason; pid = $skip.pid } }
[ordered]@{ negative = $script:negative; points = @($points); noWatch = $noWatch; a12 = $a12 } | ConvertTo-Json -Depth 8 -Compress
"""


@requires_windows_pwsh
class ClocksPowerPreflightDeadlineSweepTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r2-sweep-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R2_PREFLIGHT_SWEEP, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    @staticmethod
    def as_list(v):
        return v if isinstance(v, list) else ([] if v is None else [v])

    def test_sweep_every_read_ends_by_the_deadline_and_nothing_starts_at_or_after_it(self) -> None:
        budget = 20000
        points = self.r["points"]
        self.assertEqual(len(points), 1080)
        self.assertEqual(self.r["negative"], 0, "no wait is ever negative")
        for p in points:
            label = f"pre={p['pre']} pc={p['pc']} cim={p['cim']} list={p['list']}"
            with self.subTest(label):
                starts = self.as_list(p["starts"])
                for s in starts:
                    self.assertLess(s, budget, "a child is never started at or after the deadline")
                if p["pre"] >= budget:
                    self.assertEqual((p["end"], starts, self.as_list(p["cimCalls"])), (p["pre"], [], []), "past the deadline at entry: nothing runs")
                    self.assertTrue(p["past"])
                else:
                    self.assertLessEqual(p["end"], budget, "every exit, kill, output and CIM wait is cut at what is left: the preflight ends by the deadline")
                for c in self.as_list(p["cimCalls"]):
                    self.assertGreaterEqual(c["left"], 1000, "a CIM read is issued only with a whole second left")
                    self.assertLessEqual(c["sec"] * 1000, min(4000, c["left"]), "its timeout is the whole seconds left, at most 4")
                if not p["past"]:
                    self.assertLess(p["end"], budget, "not past the deadline means the decision was taken before it")
                if p["start"]:
                    self.assertFalse(p["past"] or p["survivor"])
                    self.assertTrue(p["listRead"])

    def test_sweep_a_surviving_child_never_starts_the_sampler(self) -> None:
        for p in self.r["points"]:
            if p["pc"].endswith("/-1") and p["plan"] == "UNAVAILABLE(powercfg-survivor)":
                self.assertFalse(p["start"], p)
            if p["why"] == "energy-meter-enumeration-survivor":
                self.assertFalse(p["start"], p)
        survivors = [p for p in self.r["points"] if p["survivor"]]
        self.assertTrue(survivors, "the sweep reaches the survivor case")

    def test_sweep_the_r1_adversary_points(self) -> None:
        pts = {(p["pre"], p["pc"], p["cim"], p["list"]): p for p in self.r["points"]}
        # the listing reached at 17500 with a kill that lands after 1.8 s: the r1 code returned at 21800 ms
        p = pts[(17500, "50/0", 10, "1000000000/1800")]
        self.assertLessEqual(p["end"], 20000)
        self.assertFalse(p["start"], "the listing timed out: no sampler")
        # a healthy preflight entered at 19990 ms: the decision reads the deadline after every read, so it is past it, never a stale pass
        q = pts[(19990, "50/0", 10, "50/0")]
        self.assertFalse(q["start"])
        self.assertTrue(q["past"])
        # a healthy, fast preflight starts the sampler
        h = pts[(0, "50/0", 10, "50/0")]
        self.assertEqual((h["start"], h["past"], h["survivor"], h["plan"], h["ac"]), (True, False, False, "name=Balanced", "UNAVAILABLE(no-battery-record)"))

    def test_no_deadline_object_is_no_time_left(self) -> None:
        self.assertEqual(self.r["noWatch"], {"start": False, "past": True, "starts": 0, "cim": 0})

    def test_pass2_a12_a_non_zero_exit_or_an_unfinished_output_read_is_a_failed_read(self) -> None:
        a = self.r["a12"]
        self.assertEqual(a["pcExit1"], "UNAVAILABLE(powercfg-failed)", "a powercfg that exits 1 names no plan, whatever it printed")
        self.assertEqual((a["listExit1"], a["listExit1Lines"]), ("energy-meter-enumeration-failed", 0), "a listing that exits 1 installs no package counter")
        self.assertEqual(a["undrained"], {"ok": False, "lines": 0}, "an output read that did not finish is no evidence")
        self.assertEqual(a["exit0"], {"ok": True, "lines": 1})

    def test_pass3_a3_a_late_answer_is_not_accepted_and_a4_a_thrown_wait_reports_the_survivor(self) -> None:
        a = self.r["a12"]
        self.assertEqual(a["lateRead"], {"ok": False, "past": True}, "a powercfg that answers at 20001 ms is past the deadline, not a plan")
        self.assertEqual(a["lateAc"], "UNAVAILABLE(pre-launch-deadline)", "a CIM answer after the deadline is not accepted")
        self.assertEqual(a["thrown"], {"ok": False, "survived": True}, "a child left running after a thrown wait is a survivor, never a plain failure")

    def test_pass2_a2_the_typeperf_start_reads_the_deadline_right_before_process_start(self) -> None:
        self.assertEqual(self.r["a12"]["startPast"], {"status": "unavailable", "reason": "skipped: pre-launch deadline", "pid": None})


# BENCH-CLOCKS-POWER-LOG-CPU-1 r2, adversary 0ee76eb4 A4/A5: the published CSV is the ONE read itself, staged in the work folder, proved, then renamed in; a
# source replaced after the read is never published, a name already there is never replaced, and an unproved stage never reaches the published folder.
DRIVER_R2_PUBLISH = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
$r = [ordered]@{}
$root = $env:CP_TMP
$work = Join-Path $root 'work'; $pub = Join-Path $root 'pub'
[void](New-Item -ItemType Directory -Path $work -Force); [void](New-Item -ItemType Directory -Path $pub -Force)
function Stages { @(Get-ChildItem -LiteralPath $work -Filter 'cpu-clocks.publish-*' -File).Count }
$src = Join-Path $work 'cpu-clocks.csv'
[IO.File]::WriteAllText($src, "a,b`r`n1,2`r`n", [Text.UTF8Encoding]::new($false))
$hold = [IO.File]::Open($src, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
$read = Read-ClocksPowerSource $src @{ owned = $true; hold = $hold } @{ stopped = $true }
$hold.Dispose()
[IO.File]::WriteAllText($src, 'replacement')
$dest = Join-Path $pub 'cpu-clocks.csv'
$res = Publish-ClocksPowerReadCopy $read $work $dest
$sha = { param($p) $s = [IO.FileStream]::new($p, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read); try { $h = [Security.Cryptography.SHA256]::Create(); ([BitConverter]::ToString($h.ComputeHash($s)) -replace '-', '').ToLowerInvariant() } finally { $s.Dispose() } }
$r['a5Replaced'] = @{ ok = $res.ok; same = ((& $sha $dest) -ceq $read.sha256); text = [IO.File]::ReadAllText($dest); stages = (Stages) }
# A5 (pass 2): while the hold is open, the artifact index's own read (Get-Sha: Read, FileShare.Read) works and an exclusive lock does not
$exclusive = $false
try { $x = [IO.File]::Open($dest, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None); $x.Dispose(); $exclusive = $true } catch { }
$r['a5Hold'] = @{ held = ($null -ne $res.hold); indexRead = ((& $sha $dest) -ceq $read.sha256); exclusiveRefused = (-not $exclusive) }
$res.hold.Dispose()
# A8 (pass 2): a stale file already at the name (a reused artifact folder) is replaced by this job's proved read
[IO.File]::WriteAllText($dest, 'old sample')
$again = Publish-ClocksPowerReadCopy $read $work $dest
$r['staleReplaced'] = @{ ok = $again.ok; isRead = ((& $sha $dest) -ceq $read.sha256); stages = (Stages) }
if ($null -ne $again.hold) { $again.hold.Dispose() }
Remove-Item -LiteralPath $dest
$forged = [ordered]@{ text = $read.text; sha256 = ('0' * 64); bytes = $read.bytes; data = $read.data }
$bad = Publish-ClocksPowerReadCopy $forged $work $dest
$r['a4Unproved'] = @{ ok = $bad.ok; hold = ($null -ne $bad.hold); pubFiles = @(Get-ChildItem -LiteralPath $pub -File).Count; stages = (Stages) }
$r['a4NoStage'] = @{ ok = (Publish-ClocksPowerReadCopy $read (Join-Path $root 'no-such-dir') $dest).ok; pubFiles = @(Get-ChildItem -LiteralPath $pub -File).Count }
$lock = [IO.File]::Open($dest, [IO.FileMode]::CreateNew, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
$lr = Publish-ClocksPowerReadCopy $read $work $dest
$r['a4Locked'] = @{ ok = $lr.ok; hold = ($null -ne $lr.hold); stages = (Stages) }
$lock.Dispose(); Remove-Item -LiteralPath $dest
$r['refused'] = @((Publish-ClocksPowerReadCopy $null $work $dest).ok, (Publish-ClocksPowerReadCopy ([ordered]@{ sha256 = $read.sha256 }) $work $dest).ok, (Publish-ClocksPowerReadCopy ([ordered]@{ sha256 = $read.sha256; data = 'abc' }) $work $dest).ok, (Test-Path -LiteralPath $dest))
J $r
"""


@requires_windows_pwsh
class ClocksPowerPublishFromReadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r2-publish-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R2_PUBLISH, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_a5_a_source_replaced_after_the_read_is_never_published(self) -> None:
        self.assertEqual(self.r["a5Replaced"], {"ok": True, "same": True, "text": "a,b\r\n1,2\r\n", "stages": 0})

    def test_pass2_a5_the_published_file_is_held_against_an_exclusive_lock_through_the_index(self) -> None:
        self.assertEqual(self.r["a5Hold"], {"held": True, "indexRead": True, "exclusiveRefused": True})

    def test_pass2_a8_a_stale_file_at_the_name_is_replaced_by_the_proved_read(self) -> None:
        self.assertEqual(self.r["staleReplaced"], {"ok": True, "isRead": True, "stages": 0})

    def test_a4_an_unproved_or_unwritable_stage_never_reaches_the_published_folder(self) -> None:
        self.assertEqual(self.r["a4Unproved"], {"ok": False, "hold": False, "pubFiles": 0, "stages": 0})
        self.assertEqual(self.r["a4NoStage"], {"ok": False, "pubFiles": 0})
        self.assertEqual(self.r["a4Locked"], {"ok": False, "hold": False, "stages": 0}, "a name somebody holds is refused and leaves no stage")
        self.assertEqual(self.r["refused"], [False, False, False, False])


# BENCH-CLOCKS-POWER-LOG-CPU-1 r3 (adversary aac4c53a A1, A2, A8): identity-bound publish and read, and no stale CSV left for the artifact index.
DRIVER_R3 = r"""
function J($v) { $v | ConvertTo-Json -Depth 8 -Compress }
$r = [ordered]@{}
$root = $env:CP_TMP
$work = Join-Path $root 'work3'; $pub = Join-Path $root 'pub3'
[void](New-Item -ItemType Directory -Path $work -Force); [void](New-Item -ItemType Directory -Path $pub -Force)
function Stages { @(Get-ChildItem -LiteralPath $work -Filter 'cpu-clocks.publish-*' -File).Count }
$src = Join-Path $work 'cpu-clocks.csv'
[IO.File]::WriteAllText($src, "a,b`r`n1,2`r`n", [Text.UTF8Encoding]::new($false))
# A8: the job's hold (New-UtilSampleOwnedFile's shape: read, sharing read/write) and a SECOND writer still open after the sampler stopped
$hold = [IO.File]::Open($src, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
$writer = [IO.File]::Open($src, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
$r['a8WriterOpen'] = ($null -eq (Read-ClocksPowerSource $src @{ owned = $true; hold = $hold } @{ stopped = $true }))
$writer.Dispose()
$read = Read-ClocksPowerSource $src @{ owned = $true; hold = $hold } @{ stopped = $true }
$r['a8WriterClosed'] = @{ read = ($null -ne $read); text = $(if ($null -ne $read) { $read.text } else { $null }) }
# while the read's own handle was open no writer could get in: a writer opened during a read is refused (proved on a second handle pair)
$hold.Dispose()
$dest = Join-Path $pub 'cpu-clocks.csv'
# A1 (case 2): after a publish, the published name can be neither renamed aside nor deleted nor written while the hold is open
$res = Publish-ClocksPowerReadCopy $read $work $dest
$aside = $false; $del = $false; $wr = $false
try { [IO.File]::Move($dest, (Join-Path $root 'aside.csv')); $aside = $true } catch { }
try { [IO.File]::Delete($dest); if (-not (Test-Path -LiteralPath $dest)) { $del = $true } } catch { }
try { $w = [IO.File]::Open($dest, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite); $w.Dispose(); $wr = $true } catch { }
$indexSha = (Get-AttrCudaFileSha256Blocks -Path $dest).sha256
$r['a1Pinned'] = @{ ok = $res.ok; renamedAside = $aside; deleted = $del; writable = $wr; indexIsRead = ($indexSha -ceq $read.sha256); stages = (Stages) }
if ($null -ne $res.hold) { $res.hold.Dispose() }
if (Test-Path -LiteralPath (Join-Path $root 'aside.csv')) { [void](Remove-AttrCudaFileByProof -Path (Join-Path $root 'aside.csv') -ExpectedSha256 $read.sha256) }
# A1 (case 1): the stage is renamed aside and other bytes are put at its name after the proof and before the move: the published name then carries another
# identity, so nothing is published (ok false, no hold); the stage seam is Get-ClocksPowerStreamSha256's first call (the proof on the delete-sharing handle)
[void](Remove-AttrCudaFileByProof -Path $dest -ExpectedSha256 $read.sha256)
$script:swapDone = $false
$realSha = ${function:Get-ClocksPowerStreamSha256}
function Get-ClocksPowerStreamSha256($Stream) {
    if (-not $script:swapDone) {
        $script:swapDone = $true
        $st = @(Get-ChildItem -LiteralPath $work -Filter 'cpu-clocks.publish-*' -File)[0].FullName
        [IO.File]::Move($st, (Join-Path $root 'stage-aside.tmp'))
        [IO.File]::WriteAllText($st, "a,b`r`n9,9`r`n")
    }
    & $realSha $Stream
}
$swap = Publish-ClocksPowerReadCopy $read $work $dest
$r['a1StageSwapped'] = @{ ok = $swap.ok; hold = ($null -ne $swap.hold); destText = $(if (Test-Path -LiteralPath $dest) { [IO.File]::ReadAllText($dest) } else { $null }) }
${function:Get-ClocksPowerStreamSha256} = $realSha
# A2: nothing published = the name the refused publish left (or a reused folder's stale file) is renamed aside, never indexed as this job's
$r['a2Aside'] = @{ first = (Move-ClocksPowerStaleAside $dest $work); left = (Test-Path -LiteralPath $dest); again = (Move-ClocksPowerStaleAside $dest $work); staleInWork = @(Get-ChildItem -LiteralPath $work -Filter 'cpu-clocks.stale-*' -File).Count }
[IO.File]::WriteAllText($dest, 'old sample')
$held = [IO.File]::Open($dest, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
$r['a2Held'] = (Move-ClocksPowerStaleAside $dest $work)
$held.Dispose()
# pass 779edeb5 A5: an Energy Meter listing whose Process.Start throws (a file that is not an executable) did not run: no sampler start
$notExe = Join-Path $root 'not-an-exe.txt'; [IO.File]::WriteAllText($notExe, 'x')
$pf = Invoke-ClocksPowerPreflight ([Diagnostics.Stopwatch]::StartNew()) 20000 $notExe
$r['a5ListFailed'] = @{ why = $pf.list.why; listRead = $pf.listRead; start = $pf.start }
# pass 779edeb5 A4: a torn last piece is allowed only as a PREFIX of a valid quoted row; the adversary's semicolon row is a malformed row
$hdrLine = '"(PDH-CSV 4.0) (UTC)(0)","\\H\Processor Information(_Total)\% Processor Performance","\\H\Processor Information(_Total)\Processor Frequency"'
$body = $hdrLine + "`n" + '"12/07/2026 12:00:01.000","100","3000"' + "`n" + '"12/07/2026 12:00:02.000","100","3000"' + "`n"
$tails = [ordered]@{ semicolon = '"12/07/2026 12:00:03.000";"100";"3000"'; junk = 'garbage'; cutInStamp = '"12/07/2026 12:0'; cutAfterStamp = '"12/07/2026 12:00:03.000"'; cutInField = '"12/07/2026 12:00:03.000","10'; cutAtComma = '"12/07/2026 12:00:03.000","100",' }
$tr = [ordered]@{}
foreach ($k in $tails.Keys) { $pp = ConvertFrom-ClocksPowerCpuCsv ($body + $tails[$k]) ([TimeZoneInfo]::Utc); $tr[$k] = @{ torn = $pp.tornTail; unparseable = $pp.unparseable } }
$r['a4Torn'] = $tr
J $r
"""


@requires_windows_pwsh
class ClocksPowerIdentityBoundPublishTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="clocks-power-r3-")
        cls.addClassCleanup(cls._tmp.cleanup)
        script = Path(cls._tmp.name) / "driver.ps1"
        script.write_text(LIFT + DRIVER_R3, encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], env_extra={"CP_GEN": str(GENERATOR), "CP_TMP": cls._tmp.name})
        cls.raw = proc
        cls.r = json.loads(proc.stdout.strip().splitlines()[-1]) if proc.returncode == 0 and proc.stdout.strip() else None

    def setUp(self) -> None:
        self.assertIsNotNone(self.r, f"the lifted helpers did not run: {self.raw.stdout[-3000:]}{self.raw.stderr[-3000:]}")

    def test_r3_a8_a_second_writer_still_open_after_the_stop_refuses_the_read(self) -> None:
        self.assertTrue(self.r["a8WriterOpen"], "a writer that still holds the CSV open could change it under the read: no read")
        self.assertEqual(self.r["a8WriterClosed"], {"read": True, "text": "a,b\r\n1,2\r\n"})

    def test_r3_a1_the_published_name_is_pinned_against_rename_delete_and_write(self) -> None:
        self.assertEqual(self.r["a1Pinned"], {"ok": True, "renamedAside": False, "deleted": False, "writable": False, "indexIsRead": True, "stages": 0})

    def test_r3_a1_a_stage_swapped_by_name_after_the_proof_is_never_published(self) -> None:
        self.assertEqual(self.r["a1StageSwapped"], {"ok": False, "hold": False, "destText": "a,b\r\n9,9\r\n"},
                         "the other bytes reached the name, so the publish is refused (the stale-aside step then moves them out)")

    def test_r3_a2_nothing_published_leaves_no_cpu_clocks_csv_for_the_index(self) -> None:
        self.assertEqual(self.r["a2Aside"], {"first": "moved", "left": False, "again": "absent", "staleInWork": 1})
        self.assertEqual(self.r["a2Held"], "left", "a holder that does not share delete keeps the name (typed, traced; never a throw)")

    def test_r3_pass_779edeb5_a5_a_listing_that_could_not_start_admits_no_sampler(self) -> None:
        self.assertEqual(self.r["a5ListFailed"], {"why": "energy-meter-enumeration-failed", "listRead": False, "start": False})

    def test_r3_pass_779edeb5_a4_a_torn_tail_that_is_no_row_prefix_is_a_malformed_row(self) -> None:
        t = self.r["a4Torn"]
        for key in ("semicolon", "junk"):
            with self.subTest(tail=key):
                self.assertEqual(t[key], {"torn": True, "unparseable": 1}, "not a prefix of a quoted comma row: counted as malformed (window unverified)")
        for key in ("cutInStamp", "cutAfterStamp", "cutInField", "cutAtComma"):
            with self.subTest(tail=key):
                self.assertEqual(t[key]["unparseable"], 0, "a write cut short keeps the torn-tail allowance")


@requires_windows_pwsh
class ClocksPowerEvaluatorRefusalTests(unittest.TestCase):
    # r3 (adversary aac4c53a A7): the evaluator itself and the playback receipt re-derivation refuse a clocks/power criterion, not only the pre-lease shape check
    SCRIPT = (
        "$m = [pscustomobject]@{ clocksPowerStatus = 'ok'; cpuFrames = 5 }\n"
        "$u = [pscustomobject]@{ clocksPowerStatus = 'unavailable'; cpuFrames = 5 }\n"
        "$a = Test-DvCriteria -Criteria @([pscustomobject]@{ metric = 'clocksPowerStatus'; op = 'eq'; value = 'ok' }) -Metrics $m\n"
        "$b = Test-DvCriteria -Criteria @([pscustomobject]@{ metric = 'clocksPowerStatus'; op = 'ge'; value = 0 }) -Metrics $u\n"
        "$c = Test-DvCriteria -Criteria @(@{ metric = @('clocksPowerStatus'); op = 'eq'; value = 'ok' }) -Metrics $m\n"
        "$d = Test-DvCriteria -Criteria @([pscustomobject]@{ metric = 'cpuFrames'; op = 'ge'; value = 1 }) -Metrics $m\n"
        "$OFS = ''\n"
        "$e = Test-DvCriteria -Criteria @(@{ metric = @('clocks', 'PowerStatus'); op = 'eq'; value = 'ok' }) -Metrics $m\n"
        "Remove-Variable OFS\n"
        "[ordered]@{ a = @($a.pass, ($a.failures -join '|')); b = @($b.pass, ($b.failures -join '|')); c = @($c.pass, ($c.failures -join '|')); d = @($d.pass, ($d.failures -join '|')); e = @($e.pass, ($e.failures -join '|')) } | ConvertTo-Json -Compress\n"
    )

    def test_r3_a7_the_evaluator_fails_a_clocks_power_criterion_whatever_the_value_and_never_throws(self) -> None:
        proc = run_pwsh(["-Command", f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n" + self.SCRIPT])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        r = json.loads(proc.stdout.strip().splitlines()[-1])
        # e: pass 779edeb5 A6, a dictionary criterion whose array metric joins (empty OFS) to clocksPowerStatus
        for key in ("a", "b", "c", "e"):
            with self.subTest(case=key):
                self.assertFalse(r[key][0], f"{key}: a clocks/power criterion never passes")
                self.assertIn("CRITERION_REFUSED", r[key][1])
                self.assertIn("clocks/power telemetry scalar", r[key][1])
        self.assertEqual(r["d"], [True, ""], "another metric is evaluated as before")

    def test_r3_a7_the_playback_receipt_rederivation_applies_the_same_predicate(self) -> None:
        src = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        reader = src[src.index("$leg = Find-DvCommittedLegSpec -RepoRoot $RepoRoot -Commit $headCommit"):]
        reader = reader[:reader.index("elseif ($mode -ceq 'offline-test')")]
        self.assertIn("Get-DvClocksPowerCriteriaRefusal -Criteria", reader)
        self.assertIn("LEG_SPEC_SHAPE_REFUSED", reader)
        shape = src[src.index("function Get-DvLegSpecShapeRefusal"):]
        self.assertIn("Get-DvClocksPowerCriteriaRefusal -Criteria", shape[:shape.index("DUAL-VENUE-RUNNER-BOOL-ARGS-STRICT-1")])


@requires_windows_pwsh
class ClocksPowerRunnerMappingTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        from tools.repo_hygiene.test_util_sample_leg import UTIL_STUB_GENERATOR
        stub = UTIL_STUB_GENERATOR.replace("[switch]$UtilSample", "[switch]$UtilSample, [switch]$ClocksPower, [int]$ClocksPowerIntervalMs = 0, [switch]$ClocksPowerWarmup", 1)
        self.assertIn("[switch]$ClocksPower", stub, "the stub generator's param list moved")
        self.make_harness()
        self.gen.write_text(stub, encoding="utf-8")

    def spec_with(self, args: dict | None, leg_id: str) -> Path:
        path = self.write_spec(card="BENCH-CLOCKS-POWER-LOG-1", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        if args is not None:
            spec["generatorArgs"] = args
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def fields(self, args: dict | None, leg_id: str) -> dict[str, str]:
        if self.gen_log.exists():
            self.gen_log.unlink()
        proc, _receipt, _submitted = self.run_leg("bachelor", self.spec_with(args, leg_id))
        calls = self.generator_calls()
        self.assertTrue(calls, proc.stdout[-2000:] + proc.stderr[-2000:])
        return dict(kv.split("=", 1) for kv in calls[-1].split(";") if "=" in kv)

    def test_c6_only_a_json_true_passes_clocks_power(self) -> None:
        for name, args, want in (("true", {"clocksPower": True}, "True"), ("false", {"clocksPower": False}, None), ("absent", {}, None), ("none", None, None)):
            with self.subTest(case=name):
                self.assertEqual(self.fields(args, f"cp-{name}").get("ClocksPower"), want)

    def test_c6_the_interval_and_the_warm_up_mark_pass_only_with_the_sampler(self) -> None:
        got = self.fields({"clocksPower": True, "clocksPowerIntervalMs": 2000, "clocksPowerWarmup": True}, "cp-opts")
        self.assertEqual((got.get("ClocksPower"), got.get("ClocksPowerIntervalMs"), got.get("ClocksPowerWarmup")), ("True", "2000", "True"))
        got = self.fields({"clocksPowerIntervalMs": 2000, "clocksPowerWarmup": True}, "cp-opts-off")
        self.assertIsNone(got.get("ClocksPower"))
        self.assertIsNone(got.get("ClocksPowerIntervalMs"), "an interval with no sampler is nothing")

    def test_c6_a_string_clocks_power_is_refused_before_the_generator_runs(self) -> None:
        self.gen_log.write_text("", encoding="utf-8")
        proc, _receipt, _submitted = self.run_leg("bachelor", self.spec_with({"clocksPower": "true"}, "cp-string"))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("DVE_LEG_SPEC_INVALID generatorArgs.clocksPower must be JSON true or false", out)
        self.assertEqual(self.generator_calls(), [])


class ClocksPowerSpecTests(unittest.TestCase):
    def setUp(self) -> None:
        try:
            import jsonschema  # noqa: F401
        except ImportError:
            self.skipTest("jsonschema is not installed")
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))

    def test_c7_the_fields_are_typed_and_bounded(self) -> None:
        import jsonschema
        props = self.schema["properties"]["generatorArgs"]["properties"]
        self.assertEqual(props["clocksPower"]["type"], "boolean")
        self.assertIn("Absent or false", props["clocksPower"]["description"])
        self.assertEqual(props["clocksPowerWarmup"]["type"], "boolean")
        self.assertEqual((props["clocksPowerIntervalMs"]["type"], props["clocksPowerIntervalMs"]["minimum"], props["clocksPowerIntervalMs"]["maximum"]), ("integer", 250, 5000))
        base = json.loads((DV / "legs" / "m16-1243-headroom-unpaced-windowed-s1.json").read_text(encoding="utf-8"))
        good = json.loads(json.dumps(base))
        good["generatorArgs"].update({"clocksPower": True, "clocksPowerIntervalMs": 1000, "clocksPowerWarmup": False})
        jsonschema.validate(good, self.schema)
        for bad_args in ({"clocksPower": "true"}, {"clocksPowerIntervalMs": 100}, {"clocksPowerIntervalMs": 5001}, {"clocksPowerIntervalMs": "1000"}, {"clocksPowerWarmup": 1}):
            bad = json.loads(json.dumps(base))
            bad["generatorArgs"].update(bad_args)
            with self.assertRaises(jsonschema.ValidationError, msg=str(bad_args)):
                jsonschema.validate(bad, self.schema)

    def test_c7_the_runner_guard_list_names_the_new_booleans(self) -> None:
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        m = re.search(r"\$script:GeneratorArgsBooleanSwitches = @\(([^)]*)\)", text)
        self.assertIsNotNone(m)
        names = re.findall(r"'([A-Za-z]+)'", m.group(1))
        for name in ("clocksPower", "clocksPowerWarmup"):
            self.assertIn(name, names)
            self.assertEqual(self.schema["properties"]["generatorArgs"]["properties"][name]["type"], "boolean")


if __name__ == "__main__":
    unittest.main()
