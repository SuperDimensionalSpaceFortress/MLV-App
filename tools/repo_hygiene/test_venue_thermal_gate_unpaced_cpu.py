"""Tests for BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1: the tighter start-heat gate for UNPACED CPU legs in
tools/profiling/dual-venue/VenueThermalGate.psm1 (Get-VenueUnpacedCpuStartHeat, Test-VenueUnpacedCpuLeg, Get-VenueStartHeatDecision) and its use in Invoke-VenueLeaseBatch.ps1 (item 11).

THE DEFECT (BACHELOR-1457-CPU-HEADROOM-ORDER-CONTROL-1 r1, six unpaced CPU legs in one sitting): the lease batch's thermal gate (agent rule: mean >= 88 C or more than 6 throttled rows)
never held a leg while fps fell 23.5 -> 18.0 across the slots. The before-leg readings the gate saw were 63.7 / 72.2 / 70.2 / 70.6 / 75.4 / 77.0 C with 0 / 2 / 1 / 0 / 6 / 5 throttled rows.
Those six readings are the rows below (R1_READINGS), so the RED shape is the receipts' own, not an invented one.

WHAT IS PINNED
  * The verdict: clear | warm | hot | unknown, with the ceiling at 66 C and 0 throttled rows; an unreadable reading is UNKNOWN, never clear.
  * The class (BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1 widened it): EVERY leg is held to the ceiling on a readable reading, paced or unpaced, CPU or CUDA. The class (generatorArgs.unpaced the JSON
    boolean true, on backend cpu) now decides only what an UNREADABLE reading means: never cool for that class, ungated (item 10) for every other leg.
  * The runner: a 75 C start waits (it ran at once before), cools, runs ADMITTED_AFTER_WAIT; a wait that ends at the cap still warm / unknown runs TAGGED THERMAL_WARM_UNMET (uncounted),
    never as a quiet leg; a hot reading or a busy probe still skips; -ThermalWaitCapSec 0 turns it off.

Offline only (the runner tests reuse test_venue_lease_batch.py's fakes and seams). Nothing reaches a venue. Windows-only (PowerShell tools).
"""

from __future__ import annotations

import json
import math
import random
import re
import subprocess
import sys
import tempfile
import unittest
from fractions import Fraction
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_venue_lease_batch as tvlb  # noqa: E402  (the runner's offline fakes; only names, never its TestCase classes, are bound here)
import test_venue_thermal_gate as tvtg  # noqa: E402  (the module helpers and the stub heat line)
import test_dual_venue_evidence as tde  # noqa: E402  (BENCH-HOSTSLOW-LJ92-COVARIATE-1 r3: the offline leg harness, RunnerHarness, for the A3 strict-mode row)

requires_windows_pwsh = tvlb.requires_windows_pwsh
ps = tvtg.ps
ps_json = tvtg.ps_json

# (slot, before-leg mean C, throttled rows, fps): the gate's own pre-launch reading per leg and the leg's receipt fps, r1 of BACHELOR-1457-CPU-HEADROOM-ORDER-CONTROL-1
# (batch\quiet-NN-*.out.txt 'tele heat' lines; analyze-legs.py presented_fps_field). The agent's rule read every one of them clear.
R1_READINGS = [(1, 63.7, 0, 23.529), (2, 72.2, 2, 23.770), (3, 70.2, 1, 21.581), (4, 70.6, 0, 19.464), (5, 75.4, 6, 19.672), (6, 77.0, 5, 17.968)]

# The stub heat line of test_venue_thermal_gate.py with a per-probe MEAN as well: FAKE_MEAN is a comma list per probe call (the last repeats), NA prints an unreadable mean.
HEAT_STUB_MEAN = tvtg.HEAT_STUB.replace(
    "    if ($hv -ceq 'NA') {",
    "    $meanSpec = @(([string]$env:FAKE_MEAN) -split ',' | Where-Object { $_ })\n"
    "    $hm = $(if ($meanSpec.Count -gt 0) { $meanSpec[[Math]::Min($n, $meanSpec.Count - 1)] } else { '70.0' })\n"
    "    $meanTxt = $(if ($hm -ceq 'NA') { 'n/a' } else { \"${hm}C\" })\n"
    "    if ($hv -ceq 'NA') {", 1).replace("mean=60.0C throttled=$hv/60", "mean=$meanTxt throttled=$hv/60", 1)
assert HEAT_STUB_MEAN != tvtg.HEAT_STUB and "mean=$meanTxt" in HEAT_STUB_MEAN and "$meanSpec" in HEAT_STUB_MEAN, "the per-probe mean could not be placed in the stub heat line"
FAKE_QUIET_MEAN = tvlb.FAKE_QUIET.replace("switch ($mode) {", HEAT_STUB_MEAN + "switch ($mode) {", 1)
assert FAKE_QUIET_MEAN != tvlb.FAKE_QUIET


def verdicts(cases: list[tuple[str, str, str]]) -> list[str]:
    """Get-VenueUnpacedCpuStartHeat over (heat, mean, throttled) texts, each a PowerShell expression."""
    # every value is parenthesised: in a command's argument mode `[double]::NaN` is the literal text, not the double (an unevaluated one would pass the "unreadable" rows for the wrong reason)
    body = ", ".join(f"(Get-VenueUnpacedCpuStartHeat -Heat ({h}) -MeanC ({m}) -Throttled ({t}))" for h, m, t in cases)
    return ps_json(f"[string[]]@({body})")


@requires_windows_pwsh
class UnpacedCpuStartHeatModuleTests(unittest.TestCase):
    def test_the_r1_readings_the_agent_rule_called_clear_are_warm_except_the_cool_first_leg(self) -> None:
        got = verdicts([("'clear'", str(mean), str(thr)) for _slot, mean, thr, _fps in R1_READINGS])
        self.assertEqual(got, ["clear", "warm", "warm", "warm", "warm", "warm"], "the 75 C / 6 row start of slot 5 must no longer pass as clear")
        # the same six readings under the AGENT's rule (the unchanged gate): all clear, which is the defect
        agent = ps_json("[string[]]@(" + ", ".join(f"(Get-VenueHeatVerdict -Throttled {thr} -MeanC {mean})" for _s, mean, thr, _f in R1_READINGS) + ")")
        self.assertEqual(agent, ["clear"] * 6, "the premise: the agent's rule never held an r1 leg")

    def test_the_ceiling_is_66_c_and_zero_throttled_rows_inclusive_at_the_ceiling(self) -> None:
        got = verdicts([("'clear'", "66.0", "0"), ("'clear'", "65.99", "0"), ("'clear'", "66.0000001", "0"), ("'clear'", "66.1", "0"),
                        ("'clear'", "20", "1"), ("'clear'", "60", "6"), ("'clear'", "'66'", "'0'")])
        self.assertEqual(got, ["clear", "clear", "warm", "warm", "warm", "warm", "clear"])

    def test_a_hot_agent_reading_stays_hot_and_an_unreadable_one_is_unknown_never_clear(self) -> None:
        got = verdicts([
            ("'hot'", "50", "0"),                         # the agent's own rule is hot: unchanged
            ("'unknown'", "50", "0"),                     # no tele line, or unusable thresholds
            ("'clear'", "$null", "0"),                    # no mean
            ("'clear'", "50", "$null"),                   # no throttled count
            ("'clear'", "[double]::NaN", "0"),            # a non-finite mean never reads clear
            ("'clear'", "[double]::NegativeInfinity", "0"),
            ("'clear'", "'garbage'", "0"),
            ("'clear'", "50", "'garbage'"),
            ("'clear'", "50", "-1"),
            ("'clear'", "50", "[double]::NaN"),
            ("'clear'", "50", "$true"),
            ("$null", "50", "0"), ("'HOT'", "50", "0"), ("'warm'", "50", "0"), ("7", "50", "0"),   # not the agent's two words: fails closed
        ])
        self.assertEqual(got, ["hot", "unknown", "unknown", "unknown", "unknown", "unknown", "unknown", "unknown", "unknown", "unknown", "unknown",
                               "unknown", "unknown", "unknown", "unknown"])

    def test_adversary_a2_a_negative_temperature_is_a_sensor_error_value_unknown_never_clear(self) -> None:
        # adversary-9c232bf4.json A2: the feed parser accepts signed temperatures (a sensor's -1 error value), and the agent's rule calls such a mean clear; for an unpaced CPU leg it is unknown
        got = verdicts([("'clear'", "-1.0", "0"), ("'clear'", "-40", "0"), ("'clear'", "'-0.5'", "0"), ("'clear'", "0", "0"), ("'clear'", "-1.0", "1")])
        self.assertEqual(got, ["unknown", "unknown", "unknown", "clear", "warm"], "(a throttled row is still counted first; a mean of exactly 0 is a reading, not an error value)")
        # the adversary's own input, through the parser: the probe's tele line with a mean of -1.0 C
        line = "'  tele heat source=feed mean=-1.0C throttled=0/60 W=60'"
        self.assertEqual(ps_json(f"$h = ConvertFrom-VenueProbeHeatLine -Lines @({line}); [string[]]@($h.heat, (Get-VenueUnpacedCpuStartHeat -Heat $h.heat -MeanC $h.meanC -Throttled $h.throttled))"),
                         ["clear", "unknown"], "the agent's reading is clear (unchanged), the unpaced-CPU verdict is unknown")

    def test_adversary_a3_a_busy_probe_is_never_admitted_even_by_a_clear_run_step(self) -> None:
        got = ps_json("@((Get-VenueStartHeatDecision -Verdict 'clear' -Step 'RUN' -Quiet $false -WaitSec 0), (Get-VenueStartHeatDecision -Verdict 'clear' -Step 'RUN' -Quiet $false -WaitSec 9))")
        self.assertEqual([(g["decision"], g["admit"]) for g in got], [("SKIP", False), ("SKIP", False)])

    def test_the_throttled_count_is_judged_before_the_mean_and_infinity_is_warm(self) -> None:
        got = verdicts([("'clear'", "[double]::NaN", "1"), ("'clear'", "$null", "3"), ("'clear'", "[double]::PositiveInfinity", "0")])
        self.assertEqual(got, ["warm", "warm", "warm"], "a throttled row is warm whatever the mean reads; a +Infinity mean is above any ceiling")

    def test_the_thresholds_are_parameters_with_the_module_defaults(self) -> None:
        got = ps_json("[string[]]@((Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 70 -Throttled 0 -MaxMeanC 72), (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 60 -Throttled 2 -MaxThrottledRows 2),"
                      " (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 60 -Throttled 3 -MaxThrottledRows 2), (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 60 -Throttled 0 -MaxMeanC ([double]::NaN)))")
        self.assertEqual(got, ["clear", "clear", "warm", "unknown"])

    def test_only_an_unpaced_cpu_leg_is_in_the_class(self) -> None:
        cases = [("'cpu'", "$true", True), ("'CPU'", "$true", True), ("'cuda'", "$true", False), ("''", "$true", False), ("$null", "$true", False),
                 ("'cpu'", "$false", False), ("'cpu'", "$null", False), ("'cpu'", "'true'", False), ("'cpu'", "1", False), ("'cpu'", "@($true)", False), ("'cpuX'", "$true", False)]
        got = ps_json("[bool[]]@(" + ", ".join(f"(Test-VenueUnpacedCpuLeg -Backend ({b}) -Unpaced ({u}))" for b, u, _e in cases) + ")")
        self.assertEqual(got, [e for _b, _u, e in cases])

    def test_the_decision_table(self) -> None:
        rows = [
            ("clear", "RUN", True, 0, "ADMITTED", True, False), ("clear", "RUN", True, 41, "ADMITTED_AFTER_WAIT", True, False),
            ("warm", "WAIT", True, 5, "WAIT", False, False), ("unknown", "WAIT", True, 5, "WAIT", False, False), ("hot", "WAIT", True, 5, "WAIT", False, False),
            ("warm", "SKIP", True, 180, "CAP_HIT_WARM", True, True), ("unknown", "SKIP", True, 180, "CAP_HIT_UNKNOWN", True, True),
            ("hot", "SKIP", True, 180, "SKIP", False, False),                       # hot at the cap is skipped exactly as before
            ("warm", "SKIP", False, 180, "SKIP", False, False),                     # never launched on a busy probe
            ("unknown", "SKIP", False, 180, "SKIP", False, False),
            ("warm", "RUN", True, 0, "SKIP", False, False), ("unknown", "RUN", True, 0, "SKIP", False, False), ("hot", "RUN", True, 0, "SKIP", False, False),   # impossible inputs fail closed
            ("clear", "SKIP", True, 0, "SKIP", False, False),
        ]
        calls = ", ".join(f"(Get-VenueStartHeatDecision -Verdict '{v}' -Step '{s}' -Quiet ${str(q).lower()} -WaitSec {w})" for v, s, q, w, *_ in rows)
        got = ps_json(f"@({calls})")
        self.assertEqual([(g["decision"], g["admit"], g["uncounted"]) for g in got], [(d, a, u) for *_h, d, a, u in rows])

    def test_the_module_constants_equal_the_runner_parameter_defaults(self) -> None:
        runner = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        mean = float(re.search(r"\[double\]\$StartMaxMeanC = ([0-9.]+)", runner).group(1))
        thr = int(re.search(r"\[int\]\$StartMaxThrottledRows = (\d+)", runner).group(1))
        self.assertIn("[Alias('UnpacedCpuStartMaxMeanC')]", runner, "the #936 names stay as aliases")
        self.assertIn("[Alias('UnpacedCpuStartMaxThrottledRows')]", runner)
        mod = ps_json("[pscustomobject]@{ mean = (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 66 -Throttled 0); over = (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 66.001 -Throttled 0); thr = (Get-VenueUnpacedCpuStartHeat -Heat 'clear' -MeanC 1 -Throttled 1) }")
        self.assertEqual((mean, thr), (66.0, 0))
        self.assertEqual(mod, {"mean": "clear", "over": "warm", "thr": "warm"})

    def test_paced_and_cuda_heat_helpers_are_unchanged(self) -> None:
        # the agent's rule and the gate step are the unchanged ones: this card adds functions, it does not edit them
        self.assertEqual(ps_json("[string[]]@((Get-VenueHeatVerdict -Throttled 6 -MeanC 87.9), (Get-VenueHeatVerdict -Throttled 7 -MeanC 20), (Get-VenueHeatVerdict -Throttled 0 -MeanC 88))"), ["clear", "hot", "hot"])


@requires_windows_pwsh
class UnpacedCpuStartHeatRunnerTests(unittest.TestCase):
    """The runner with the stub thermal source and per-probe means. Specs: an unpaced one (generatorArgs.unpaced = true) and two paced ones (absent, false)."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    kinds = tvlb.VenueLeaseBatchRunnerTests.kinds
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar

    @classmethod
    def setUpClass(cls) -> None:
        tvlb.VenueLeaseBatchRunnerTests.setUpClass.__func__(cls)
        (cls.tmp / "fake-quiet.ps1").write_text(FAKE_QUIET_MEAN, encoding="utf-8")
        cls.unpaced = cls._spec("up-a", {"unpaced": True, "swapInterval": 0})
        cls.unpaced_b = cls._spec("up-b", {"unpaced": True, "swapInterval": 0})
        cls.cpu_only = cls._spec("cpu-only", {"unpaced": True}, backends=["cpu"])
        cls.cuda_first = cls._spec("cuda-first", {"unpaced": True}, backends=["cuda", "cpu"])
        cls.paced = cls._spec("pa-a", {"swapInterval": 1})
        cls.paced_false = cls._spec("pf-a", {"unpaced": False})

    @classmethod
    def _spec(cls, name: str, generator_args: dict, backends: list[str] | None = None) -> Path:
        p = cls.tmp / f"{name}.json"
        p.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": name, "backends": backends if backends is not None else ["cpu", "cuda"], "scaleFactor": 1,
                                 "generatorArgs": generator_args}), encoding="utf-8")
        return p

    @classmethod
    def tearDownClass(cls) -> None:
        tvlb.VenueLeaseBatchRunnerTests.tearDownClass.__func__(cls)

    omit_backend = False   # a case that calls the scalar route with NO -Backend (the leg then runs the first backend its spec lists)

    def run_batch(self, specs, *extra: str, **env: str) -> subprocess.CompletedProcess:
        args, e = self.batch_cmd(specs, *(() if "-ThermalPollSec" in extra else ("-ThermalPollSec", "1")), *(() if "-Backend" in extra or self.omit_backend else ("-Backend", "cpu")), *extra, **env)
        return subprocess.run(args, capture_output=True, text=True, timeout=600, env=e)

    def log(self) -> str:
        return (self.run_dir / "batch.log").read_text(encoding="utf-8")

    def one_row(self, r: subprocess.CompletedProcess) -> tuple[dict, dict]:
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        [row] = b["legs"]
        return b, row

    # ---- the r1 shapes: RED on fork/master (the leg ran at once, no startHeat fields), GREEN here ----

    def test_r1_shape_a_75_c_start_waits_then_runs_after_cooling(self) -> None:
        # slot 5 of r1: mean 75.4 C, 0 throttled rows (agent rule: clear). The leg waits; the third probe reads 64.0 C and it runs.
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="75.4,75.4,64.0")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["class"], row["counted"]), ("RAN", "QUIET_PRELOAD_OK", True), row)
        self.assertEqual((row["startHeatGate"], row["startHeatVerdict"], row["startHeatMeanC"], row["startHeatThrottled"]), ("ADMITTED_AFTER_WAIT", "clear", 64.0, 0), row)
        self.assertEqual((row["startHeatMaxMeanC"], row["startHeatMaxThrottledRows"]), (66.0, 0))
        self.assertGreaterEqual(row["startHeatWaitSec"], 1, row)
        self.assertEqual(b["thermalWaits"], 2, "two probes read warm before the third read clear")
        self.assertEqual(self.log().count(" THERMAL_WAIT leg=01-up-a-cpu "), 2)
        self.assertRegex(self.log(), r"START_HEAT_GATE leg=01-up-a-cpu batch=1 decision=ADMITTED_AFTER_WAIT verdict=clear meanC=64\.0 throttled=0 maxMeanC=66 maxThrottledRows=0 waitSec=\d+ ")

    def test_r1_shape_each_warm_r1_reading_waits(self) -> None:
        for slot, mean, thr, _fps in R1_READINGS[1:]:
            with self.subTest(slot=slot, mean=mean, throttled=thr):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                thr_arg = str(min(thr, 6))
                r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", FAKE_HEAT=f"{thr_arg},0", FAKE_MEAN=f"{mean},60.0")
                b, row = self.one_row(r)
                self.assertEqual(row["startHeatGate"], "ADMITTED_AFTER_WAIT", row)
                self.assertEqual(b["thermalWaits"], 1, b)

    def test_the_cool_first_leg_runs_at_once_admitted(self) -> None:
        r = self.run_batch([self.unpaced], FAKE_HEAT="0", FAKE_MEAN="63.7")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["counted"], row["startHeatGate"], row["startHeatWaitSec"], b["thermalWaits"]), ("RAN", True, "ADMITTED", 0, 0), row)

    def test_the_ceiling_is_inclusive_in_the_runner(self) -> None:
        r = self.run_batch([self.unpaced], FAKE_HEAT="0", FAKE_MEAN="66.0")
        _b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], row["startHeatMeanC"]), ("ADMITTED", 66.0), row)

    def test_one_throttled_row_alone_holds_the_leg_though_the_agent_allows_six(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", FAKE_HEAT="1,0", FAKE_MEAN="50.0")
        b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], b["thermalWaits"]), ("ADMITTED_AFTER_WAIT", 1), row)

    # ---- a wait that hits the cap never admits as cool ----

    def test_cap_hit_while_warm_runs_the_leg_tagged_uncounted(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "3", FAKE_HEAT="0", FAKE_MEAN="75.4")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["class"], row["counted"]), ("RAN", "THERMAL_WARM_UNMET", False), row)
        self.assertEqual((row["startHeatGate"], row["startHeatVerdict"], row["startHeatMeanC"]), ("CAP_HIT_WARM", "warm", 75.4), row)
        self.assertEqual((b["thermalSkips"], b["legsCounted"]), (0, 0), "the leg ran, tagged: it is no skip and no counted leg")
        self.assertIn("decision=CAP_HIT_WARM verdict=warm meanC=75.4", self.log())
        self.assertIn("uncounted=True", self.log())

    def test_an_unreadable_temperature_is_unknown_never_cool(self) -> None:
        # the feed unavailable: the agent's rule reads unknown and does not gate; for an unpaced CPU leg unknown is waited on and, at the cap, tagged
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "3", FAKE_HEAT="NA")
        b, row = self.one_row(r)
        self.assertEqual((row["class"], row["counted"], row["startHeatGate"], row["startHeatVerdict"]), ("THERMAL_WARM_UNMET", False, "CAP_HIT_UNKNOWN", "unknown"), row)
        self.assertGreaterEqual(b["thermalWaits"], 1, "an unknown reading is waited on (a re-probe may read), not admitted at once")
        self.assertIn("meanC=unreadable throttled=unreadable", self.log())

    def test_an_unreadable_temperature_that_becomes_readable_and_cool_is_admitted_after_the_wait(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", FAKE_HEAT="NA,0", FAKE_MEAN="60.0")
        _b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], row["class"], row["counted"]), ("ADMITTED_AFTER_WAIT", "QUIET_PRELOAD_OK", True), row)

    def test_a_hot_reading_at_the_cap_still_skips_as_before(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "2", "-ThermalRequeueMax", "0", FAKE_HEAT="9", FAKE_MEAN="60.0")
        self.assertEqual(r.returncode, 7, r.stdout + r.stderr)
        [b] = self.batches()
        [row] = b["legs"]
        self.assertEqual((row["status"], row["counted"], row["outcome"]), ("THERMAL_HOT_SKIPPED", False, "NOT_RUN"), row)
        self.assertEqual([x for x in self.kinds() if x.startswith("LEG:")], [], "a hot leg is never launched")

    def test_a_busy_probe_at_the_cap_is_never_a_launch_even_when_the_reading_is_warm(self) -> None:
        from datetime import datetime, timedelta, timezone
        deadline = tvlb.utc_iso(datetime.now(timezone.utc) + timedelta(seconds=60))
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "4", "-ThermalRequeueMax", "0", "-DeadlineUtc", deadline,
                           FAKE_HEAT="0", FAKE_MEAN="75.4", FAKE_QUIET_MODES="QUIET,COOLDOWN", FAKE_PROBE_SLEEP="1")
        self.assertEqual(r.returncode, 7, r.stdout + r.stderr)
        [b] = self.batches()
        [row] = b["legs"]
        self.assertEqual(row["status"], "THERMAL_HOT_SKIPPED", row)
        self.assertEqual([x for x in self.kinds() if x.startswith("LEG:")], [])

    # ---- everything else is unchanged ----

    # (#936's test_a_paced_cpu_leg_is_not_gated_by_the_new_ceiling and test_an_unpaced_cuda_leg_is_not_gated_by_the_new_ceiling pinned the opposite of BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1's
    # ruling and are replaced by the test_every_leg_r1_* tests below: a paced CPU leg and a CUDA leg at 77 C now WAIT and are admitted tagged or after cooling.)

    # ---- BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1: the ceiling covers EVERY counted leg, paced and unpaced, CPU and CUDA ----
    # Evidence: PLAYBACK-CPU-OMP-SWEEP-FULLSCREEN-COUNTED-1 r1 legs 3-6 (the OMP sweep legs are PACED) started at 69.4-73.4 C and gave the low T8/T4 readings; the agent's rule (88 C / 6 rows) held none.

    def test_every_leg_r1_a_paced_cpu_leg_starting_at_70_c_waits_then_runs_after_cooling(self) -> None:
        for spec in (self.paced, self.paced_false):
            with self.subTest(spec=spec.name):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([spec], "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="70.0,70.0,60.0")
                b, row = self.one_row(r)
                self.assertEqual((row["status"], row["class"], row["counted"]), ("RAN", "QUIET_PRELOAD_OK", True), row)
                self.assertEqual((row["startHeatGate"], row["startHeatVerdict"], row["startHeatMeanC"], row["startHeatThrottled"]), ("ADMITTED_AFTER_WAIT", "clear", 60.0, 0), row)
                self.assertEqual(b["thermalWaits"], 2, "two probes read warm (70 C) before the third read clear")

    def test_every_leg_r1_a_cuda_leg_starting_at_70_c_waits_then_runs_after_cooling(self) -> None:
        for spec in (self.unpaced, self.paced):
            with self.subTest(spec=spec.name):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([spec], "-Backend", "cuda", "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="70.0,60.0")
                b, row = self.one_row(r)
                self.assertEqual((row["status"], row["counted"], row["startHeatGate"], b["thermalWaits"]), ("RAN", True, "ADMITTED_AFTER_WAIT", 1), row)

    def test_every_leg_r1_a_paced_leg_warm_at_the_cap_runs_tagged_uncounted_never_quiet(self) -> None:
        r = self.run_batch([self.paced], "-ThermalWaitCapSec", "3", FAKE_HEAT="0", FAKE_MEAN="70.0")
        _b, row = self.one_row(r)
        self.assertEqual((row["class"], row["counted"], row["startHeatGate"], row["startHeatVerdict"]), ("THERMAL_WARM_UNMET", False, "CAP_HIT_WARM", "warm"), row)

    def test_every_leg_r1_a_cool_paced_leg_runs_at_once_admitted(self) -> None:
        r = self.run_batch([self.paced], "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="63.7")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["counted"], row["startHeatGate"], row["startHeatWaitSec"], b["thermalWaits"]), ("RAN", True, "ADMITTED", 0, 0), row)

    # ---- BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r2 (sol r1 B1; hub ruling on the r1 judgment call: REVERSED): while the gate is on, a leg whose start heat is UNREADABLE has not
    # established cooling and is NEVER counted, for every backend and pacing class, whether the unreadable reading is the first probe or follows a warm reading that caused a wait.
    # It waits like a warm leg and, at the cap, runs tagged CAP_HIT_UNKNOWN (class THERMAL_WARM_UNMET, uncounted), exactly as an unpaced CPU leg already did.
    EVERY_CLASS = (("paced", "cpu"), ("paced", "cuda"), ("unpaced", "cpu"), ("unpaced", "cuda"))

    def _assert_unknown_tagged(self, r: subprocess.CompletedProcess) -> tuple[dict, dict]:
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["class"], row["counted"]), ("RAN", "THERMAL_WARM_UNMET", False), row)
        self.assertEqual((row["startHeatGate"], row["startHeatVerdict"]), ("CAP_HIT_UNKNOWN", "unknown"), row)
        self.assertGreaterEqual(b["thermalWaits"], 1, "an unreadable reading is waited on (a re-probe may read), never admitted at once")
        self.assertEqual(b["legsCounted"], 0, b)
        self.assertIn("decision=CAP_HIT_UNKNOWN verdict=unknown", self.log())
        return b, row

    def test_every_leg_r2_b1_an_unreadable_first_reading_is_never_counted_on_any_leg(self) -> None:
        for pacing, backend in self.EVERY_CLASS:
            with self.subTest(pacing=pacing, backend=backend):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                spec = self.paced if pacing == "paced" else self.unpaced
                self._assert_unknown_tagged(self.run_batch([spec], "-Backend", backend, "-ThermalWaitCapSec", "3", FAKE_HEAT="NA"))

    def test_every_leg_r2_b1_a_warm_reading_then_an_unreadable_one_is_never_counted_on_any_leg(self) -> None:
        # sol r1 B1's literal shape: probe 1 heat=clear mean=70 throttled=0 -> WAIT; probe 2 (and every later one) unreadable -> the leg was RAN counted QUIET_PRELOAD_OK. Now tagged.
        for pacing, backend in self.EVERY_CLASS:
            with self.subTest(pacing=pacing, backend=backend):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                spec = self.paced if pacing == "paced" else self.unpaced
                b, row = self._assert_unknown_tagged(self.run_batch([spec], "-Backend", backend, "-ThermalWaitCapSec", "3", FAKE_HEAT="0,NA", FAKE_MEAN="70.0,NA"))
                self.assertEqual(row["heatAtProbe"], "clear", "the first reading was readable (clear by the agent's rule, warm by the ceiling)")

    def test_every_leg_r2_b1_an_unreadable_mean_alone_is_never_counted_on_any_leg(self) -> None:
        # opus r1 H2: a sensor-error mean (-1.0) or a missing mean beside a readable throttled count is unknown to the ceiling; the agent's rule may read it clear, the gate never does
        for mean in ("-1.0", "NA"):
            for pacing, backend in self.EVERY_CLASS:
                with self.subTest(mean=mean, pacing=pacing, backend=backend):
                    tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                    spec = self.paced if pacing == "paced" else self.unpaced
                    self._assert_unknown_tagged(self.run_batch([spec], "-Backend", backend, "-ThermalWaitCapSec", "3", FAKE_HEAT="0", FAKE_MEAN=mean))

    def test_every_leg_r2_an_unreadable_then_cool_reading_is_admitted_after_the_wait_on_any_leg(self) -> None:
        # the other side of B1: unknown is waited on, not refused, so a feed that comes back clear inside the cap admits the leg counted
        for pacing, backend in self.EVERY_CLASS:
            with self.subTest(pacing=pacing, backend=backend):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                spec = self.paced if pacing == "paced" else self.unpaced
                b, row = self.one_row(self.run_batch([spec], "-Backend", backend, "-ThermalWaitCapSec", "120", FAKE_HEAT="NA,0", FAKE_MEAN="60.0"))
                self.assertEqual((row["status"], row["class"], row["counted"], row["startHeatGate"], b["thermalWaits"]), ("RAN", "QUIET_PRELOAD_OK", True, "ADMITTED_AFTER_WAIT", 1), row)

    def test_every_leg_r2_one_throttled_row_alone_holds_a_paced_or_cuda_leg(self) -> None:
        # fable r1 H4: no runner test held a leg outside the unpaced-CPU class on a throttled row alone (mean 50 C, under the ceiling)
        for pacing, backend in self.EVERY_CLASS:
            with self.subTest(pacing=pacing, backend=backend):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                spec = self.paced if pacing == "paced" else self.unpaced
                b, row = self.one_row(self.run_batch([spec], "-Backend", backend, "-ThermalWaitCapSec", "120", FAKE_HEAT="1,0", FAKE_MEAN="50.0"))
                self.assertEqual((row["startHeatGate"], row["counted"], b["thermalWaits"]), ("ADMITTED_AFTER_WAIT", True, 1), row)

    def test_every_leg_r1_the_cap_off_switch_turns_it_off_for_a_paced_leg_too(self) -> None:
        r = self.run_batch([self.paced], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="77.0")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["counted"], b["thermalWaits"]), ("RAN", True, 0), row)
        self.assertFalse([k for k in row if k.startswith("startHeat")], row)

    def test_every_leg_r1_the_old_parameter_names_still_work_as_aliases_of_the_new_ones(self) -> None:
        # existing callers pass -UnpacedCpuStartMax*; the names the card chose (-StartMaxMeanC / -StartMaxThrottledRows) carry the same values
        for extra, env, want in ((("-UnpacedCpuStartMaxMeanC", "80"), dict(FAKE_HEAT="0", FAKE_MEAN="77.0"), ("startHeatMaxMeanC", 80.0)),
                                 (("-StartMaxMeanC", "80"), dict(FAKE_HEAT="0", FAKE_MEAN="77.0"), ("startHeatMaxMeanC", 80.0)),
                                 (("-UnpacedCpuStartMaxThrottledRows", "6"), dict(FAKE_HEAT="5", FAKE_MEAN="50.0"), ("startHeatMaxThrottledRows", 6)),
                                 (("-StartMaxThrottledRows", "6"), dict(FAKE_HEAT="5", FAKE_MEAN="50.0"), ("startHeatMaxThrottledRows", 6))):
            with self.subTest(extra=extra):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([self.paced], *extra, **env)
                b, row = self.one_row(r)
                self.assertEqual((row["startHeatGate"], row[want[0]], b["thermalWaits"]), ("ADMITTED", want[1], 0), row)

    def test_a_paced_leg_still_follows_the_agents_rule_alone(self) -> None:
        # hot by the agent's rule (9 throttled rows): waits and runs once clear, exactly as test_wait_then_cool_then_run_records_wait_sec says (item 10's HOT rule is unchanged); the leg now also
        # carries the start-heat decision it was admitted under
        r = self.run_batch([self.paced], "-ThermalWaitCapSec", "120", FAKE_HEAT="9,0", FAKE_MEAN="60.0")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["heatAtProbe"], row["heatAtLaunch"], b["thermalWaits"]), ("RAN", "hot", "clear", 1), row)
        self.assertEqual((row["startHeatGate"], row["startHeatVerdict"]), ("ADMITTED_AFTER_WAIT", "clear"), row)

    def test_a_paced_leg_with_unknown_heat_is_never_counted(self) -> None:
        # r2 (hub ruling on sol r1 B1): this test pinned "a paced leg with unknown heat still runs ungated"; an unreadable start is now waited on and tagged at the cap on every leg
        r = self.run_batch([self.paced], "-ThermalWaitCapSec", "3", FAKE_HEAT="NA")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["heatAtProbe"], row["counted"], row["startHeatGate"]), ("RAN", "unknown", False, "CAP_HIT_UNKNOWN"), row)
        self.assertGreaterEqual(b["thermalWaits"], 1, row)

    def test_cap_zero_turns_the_unpaced_gate_off_too(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="77.0")
        b, row = self.one_row(r)
        self.assertEqual((row["status"], row["counted"], b["thermalWaits"]), ("RAN", True, 0), row)
        self.assertFalse([k for k in row if k.startswith("startHeat")], row)

    def test_the_ceiling_parameters_are_honoured(self) -> None:
        for extra, env, want in ((("-UnpacedCpuStartMaxMeanC", "80"), dict(FAKE_HEAT="0", FAKE_MEAN="77.0"), ("startHeatMaxMeanC", 80.0)),
                                 (("-UnpacedCpuStartMaxThrottledRows", "6"), dict(FAKE_HEAT="5", FAKE_MEAN="50.0"), ("startHeatMaxThrottledRows", 6))):
            with self.subTest(extra=extra):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([self.unpaced], *extra, **env)
                b, row = self.one_row(r)
                self.assertEqual((row["startHeatGate"], row[want[0]], b["thermalWaits"]), ("ADMITTED", want[1], 0), row)

    def test_adversary_a1_a_scalar_call_with_no_backend_is_gated_by_the_backend_the_leg_will_run(self) -> None:
        # adversary-9c232bf4.json A1: -LegSpec with no -Backend plans backend '', and Invoke-VenueLeg then runs the FIRST backend its spec lists (:326). A cpu-only unpaced spec (the shape of
        # m16-1243-headroom-stage-cpu-fullscreen-s1.json) is an unpaced CPU leg: it is gated. A spec whose first backend is cuda is not.
        self.omit_backend = True
        try:
            # BENCH-THERMAL-GATE-APPLY-TO-EVERY-LEG-1 r1: a warm start is gated whatever backend the leg runs (the cuda-first spec used to be the one NOT gated), so all three wait
            # r2 (fable r1 H2): the class no longer changes the gate (r2: unknown is never counted on any leg either), so what this pins is the class the START_HEAT_GATE line names:
            # the backend the leg RUNS decides it (a cpu-only or cpu-first unpaced spec is unpaced-cpu, a cuda-first one is not)
            for spec, cls_name in ((self.cpu_only, "unpaced-cpu"), (self.unpaced, "unpaced-cpu"), (self.cuda_first, "other")):
                with self.subTest(spec=spec.name, cls=cls_name):
                    tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                    r = self.run_batch([spec], "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="75.4,60.0")
                    b, row = self.one_row(r)
                    self.assertEqual((row["startHeatGate"], b["thermalWaits"]), ("ADMITTED_AFTER_WAIT", 1), row)
                    self.assertRegex(self.log(), rf"START_HEAT_GATE leg=\S+ batch=1 decision=ADMITTED_AFTER_WAIT .* uncounted=False legClass={cls_name}\r?\n")
        finally:
            self.omit_backend = False

    def test_adversary_pass2_a1_a_tagged_admission_comes_only_after_the_whole_cap_has_been_waited(self) -> None:
        # adversary-4467a420.json A1: a slow re-probe made the gate's budget refuse any further probe with most of the cap unspent (WAIT turned into SKIP early), and the new decision
        # admitted the leg tagged at that moment. Cap 10 s, every probe about 5-8 s: the budget is spent at waitSec ~6, so the rest of the cap is waited out before the tagged launch.
        for env, verdict in ((dict(FAKE_HEAT="0", FAKE_MEAN="75.4"), "warm"), (dict(FAKE_HEAT="NA"), "unknown")):
            with self.subTest(verdict=verdict):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "10", "-ThermalPollSec", "2", FAKE_PROBE_SLEEP="4", **env)
                _b, row = self.one_row(r)
                self.assertEqual((row["startHeatGate"], row["startHeatVerdict"], row["class"], row["counted"]), ("CAP_HIT_" + verdict.upper(), verdict, "THERMAL_WARM_UNMET", False), row)
                self.assertGreaterEqual(row["startHeatWaitSec"], 10, f"never admitted before the cap has been waited: {row}")
                self.assertGreaterEqual(row["thermalWaitSec"], 10, row)
                self.assertIn("START_HEAT_CAP_WAIT", self.log(), "the budget was spent early here: the rest of the cap is waited out and logged (else this test proves nothing)")

    def test_adversary_pass2_a1_a_rest_of_the_cap_that_cannot_be_waited_out_skips_the_leg_as_before(self) -> None:
        # the rest of the cap (about 10 s here) is more than the agent's idle allowance (5 s): the lease must not idle out under a sleep, so the leg is NOT admitted early; it is skipped hot-style
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "30", "-ThermalPollSec", "1", "-ProbeIdleMarginSec", "295", "-ThermalRequeueMax", "0", FAKE_PROBE_SLEEP="15", FAKE_HEAT="0", FAKE_MEAN="75.4")
        self.assertEqual(r.returncode, 7, r.stdout + r.stderr)
        [b] = self.batches()
        [row] = b["legs"]
        self.assertEqual((row["status"], row["counted"]), ("THERMAL_HOT_SKIPPED", False), row)
        self.assertEqual([x for x in self.kinds() if x.startswith("LEG:")], [], "never launched on a wait that ended early")
        self.assertNotIn("START_HEAT_CAP_WAIT", self.log())

    def test_adversary_a2_a_negative_mean_in_the_runner_waits_and_is_tagged_never_counted_quiet(self) -> None:
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "3", FAKE_HEAT="0", FAKE_MEAN="-1.0")
        _b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], row["startHeatVerdict"], row["class"], row["counted"]), ("CAP_HIT_UNKNOWN", "unknown", "THERMAL_WARM_UNMET", False), row)

    def test_adversary_r2_a1_a_backend_spelling_the_runner_accepts_as_cpu_is_gated_as_cpu(self) -> None:
        # adversary-b51c2634.json A1: ValidateSet and the spec's -notin check compare culture-aware, so 'c' + U+00AD + 'pu' passes them and the leg runs on CPU; the ordinal class test said
        # "not cpu" and the warm unpaced leg launched with no gate and no startHeat fields. The class is decided on the canonical name the runner's own comparison resolves to.
        soft = "c­pu"
        r = self.run_batch([self.unpaced], "-Backend", soft, "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="75.4,60.0")
        b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], b["thermalWaits"]), ("ADMITTED_AFTER_WAIT", 1), row)
        self.assertRegex(self.log(), r"decision=ADMITTED_AFTER_WAIT .* uncounted=False legClass=unpaced-cpu\r?\n", "r2 (fable r1 H2): the soft-hyphen spelling is classed as the cpu leg it runs as")
        runner = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("@('cuda', 'cpu') | Where-Object { $_ -eq $be }", runner, "one canonical-name resolution in the class test, the single place every leg's backend is classified")

    _tree_with_agent_idle = tvlb.VenueLeaseBatchRunnerTests._tree_with_agent_idle
    _patch_tree_runner = tvlb.VenueLeaseBatchRunnerTests._patch_tree_runner

    def test_adversary_r2_a2_a3_a_stalled_cap_wait_log_is_read_again_and_the_receipt_says_what_was_waited(self) -> None:
        # adversary-b51c2634.json A2 / A3: the rest of the cap was planned BEFORE the START_HEAT_CAP_WAIT append, slept unchanged after it, and the row then said the wait was exactly the cap.
        # Cap 10 s, probes about 5-8 s (the budget is spent at ~6 s, rest ~4 s), the append stalls 8 s: the rest is already gone, so no further sleep, and the receipt reads the elapsed time.
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner('L "START_HEAT_CAP_WAIT leg=', 'Start-Sleep -Seconds 8; L "START_HEAT_CAP_WAIT leg=')
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "10", "-ThermalPollSec", "2", FAKE_PROBE_SLEEP="4", FAKE_HEAT="0", FAKE_MEAN="75.4")
        _b, row = self.one_row(r)
        self.assertEqual((row["startHeatGate"], row["class"], row["counted"]), ("CAP_HIT_WARM", "THERMAL_WARM_UNMET", False), row)
        self.assertGreaterEqual(row["thermalWaitSec"], 11, f"the 8 s stall is part of the wait the receipt records: {row}")
        self.assertGreaterEqual(row["thermalWaitOvershootSec"], 1, row)
        self.assertEqual(row["startHeatWaitSec"], row["thermalWaitSec"], row)
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        cap_wait = src[src.index('L "START_HEAT_CAP_WAIT'):src.index("if ($gs.step -ceq 'SKIP' -and -not ($null -ne $startDec")]
        self.assertLess(cap_wait.index("Get-IdleAllowanceSec"), cap_wait.index("Start-Sleep"), "the idle allowance is read again after the log, before the sleep")
        self.assertNotIn("waitSec = [int]$ThermalWaitCapSec", cap_wait, "the recorded wait is never the cap by assignment")

    def test_adversary_ea4fbc7e_a1_the_cap_rest_sleep_never_runs_past_the_run_deadline(self) -> None:
        # adversary-ea4fbc7e.json A1: the rest-of-the-cap sleep consulted the agent's idle allowance and the lease room but not -DeadlineUtc, so a leg warm at the cap's edge slept up to
        # ~60 s past an explicit deadline with the lease held. Cap 10 s, probes about 5-8 s (the budget is spent at ~6 s, rest ~4 s): the run deadline is moved to 1 s ahead just before the
        # START_HEAT_CAP_WAIT append, so the rest no longer fits before it. The leg is then NOT admitted on a wait that ended early: it is skipped and re-queued as when the room is short.
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner('L "START_HEAT_CAP_WAIT leg=', '$deadline = [DateTime]::UtcNow.AddSeconds(1); L "START_HEAT_CAP_WAIT leg=')
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "10", "-ThermalPollSec", "2", "-ThermalRequeueMax", "0", FAKE_PROBE_SLEEP="4", FAKE_HEAT="0", FAKE_MEAN="75.4")
        self.assertIn("START_HEAT_CAP_WAIT", self.log(), "the rest of the cap was planned (else this test proves nothing)")
        self.assertEqual([x for x in self.kinds() if x.startswith("LEG:")], [], "a leg is never launched on a cap rest that cannot end before -DeadlineUtc")
        [b] = self.batches()
        self.assertEqual(len(b["legs"]), 1, f"the leg is skipped on a typed row, not slept on past the deadline and lost: {b['legs']} / {b.get('endReason')}")
        [row] = b["legs"]
        self.assertEqual((row["status"], row["counted"], row["outcome"]), ("THERMAL_HOT_SKIPPED", False, "NOT_RUN"), row)
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        cap_wait = src[src.index('L "START_HEAT_CAP_WAIT'):src.index("if ($gs.step -ceq 'SKIP' -and -not ($null -ne $startDec")]
        self.assertLess(cap_wait.index("$deadline"), cap_wait.index("Start-Sleep"), "the deadline is read before the sleep, after the append that may have stalled")

    def test_adversary_ec9076a5_a1_a_thermal_poll_sleep_never_runs_past_the_run_deadline(self) -> None:
        # adversary-ec9076a5.json A1: the base read a 75.4 C unpaced CPU start as clear; this card makes it WAIT, and the poll sleep of that wait (and the busy-retry sleep inside it) was
        # bounded by the cap and the agent's idle allowance but not by -DeadlineUtc: a 30 s poll with 2 s left held the lease ~28 s past it. The deadline is moved to 1 s ahead at the
        # THERMAL_WAIT append; the next log line (the next probe, or the batch's deadline stop) must follow within a few seconds, not after the 30 s poll.
        from datetime import datetime
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner('L "THERMAL_WAIT leg=', '$deadline = [DateTime]::UtcNow.AddSeconds(1); L "THERMAL_WAIT leg=')
        self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", "-ThermalPollSec", "30", "-ThermalRequeueMax", "0", FAKE_HEAT="0", FAKE_MEAN="75.4")
        lines = self.log().splitlines()
        at = [n for n, l in enumerate(lines) if " THERMAL_WAIT leg=" in l]
        self.assertTrue(at and at[0] + 1 < len(lines), "the wait was entered and a line follows it (else this test proves nothing)")
        stamp = lambda l: datetime.strptime(l.split(" ", 1)[0], "%Y-%m-%dT%H:%M:%SZ")
        gap = (stamp(lines[at[0] + 1]) - stamp(lines[at[0]])).total_seconds()
        self.assertLess(gap, 10, f"the poll sleep ran past the run deadline: {gap} s between {lines[at[0]][:60]} and {lines[at[0] + 1][:60]}")
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        poll = src[src.index('L "THERMAL_WAIT leg='):src.index("                    continue\n                }\n                # item 11")]
        self.assertLess(poll.index("$deadline - [DateTime]::UtcNow"), poll.index("Start-Sleep"), "the poll sleep is cut to what is left before -DeadlineUtc")
        busy = src[src.index("$busySleep = [int][Math]::Max(1,"):src.index("Start-Sleep -Seconds $busySleep")]
        self.assertIn("$deadline - [DateTime]::UtcNow", busy, "so is the busy-retry sleep of a thermal wait")

    def test_adversary_b6806aae_a1_a_busy_retry_with_under_a_second_to_the_deadline_ends_the_batch_deadline_not_batch_error(self) -> None:
        # adversary-b6806aae.json A1: the busy-retry sleep was cut to the whole seconds left before -DeadlineUtc BEFORE it went to Get-VenueThermalProbeBudget, whose -WantSleepSec has a
        # minimum of 1: with under a second left the cut made 0, the helper threw, and the batch ended BATCH_ERROR (exit 12) instead of DEADLINE (exit 3). First probe QUIET and 75.4 C
        # (an unpaced CPU leg: WAIT), every later probe GATE_BUSY with no heat; the deadline is moved, once, to 0.7 s ahead at the first RETRY_IN_LEASE append (a stall past it is a 0 too).
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner(tvtg.ThermalDeadlineAdmissionTests.LOG_RETRY, "if (-not $dlOnce) { $dlOnce = $true; $deadline = [DateTime]::UtcNow.AddMilliseconds(700) }; " + tvtg.ThermalDeadlineAdmissionTests.LOG_RETRY)
        r = self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", "-ThermalPollSec", "1", "-ClaimPollSec", "30", "-ThermalRequeueMax", "0", FAKE_HEAT="0,NA", FAKE_MEAN="75.4", FAKE_QUIET_MODES="QUIET,BUSY")
        self.assertIn("RETRY_IN_LEASE", self.log(), "the busy-retry branch was entered (else this test proves nothing)")
        self.assertNotIn("BATCH_ERROR", self.log(), "the deadline cut is not an argument error of the budget function: " + self.log()[-600:])
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual(b["endReason"], "DEADLINE", b.get("endDetail"))

    def test_adversary_ad551b0e_a1_a_thermal_reprobe_with_under_a_second_to_the_deadline_is_never_dispatched(self) -> None:
        # adversary-ad551b0e.json A1: the poll sleep is cut to the WHOLE seconds left before -DeadlineUtc, so with 0.7 s left it was 0 and the loop dispatched a re-probe (its guards, queue wait
        # and job then ran past the deadline with the lease held); Invoke-QuietProbe's admission knew the cap but not the deadline. The deadline is moved, once, to 0.7 s ahead at the
        # THERMAL_WAIT append: no probe may follow it (the typed skip is made on the reading already taken), and the batch ends before any further QUIET line.
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner('L "THERMAL_WAIT leg=', "if (-not $dlOnce) { $dlOnce = $true; $deadline = [DateTime]::UtcNow.AddMilliseconds(700) }; " + 'L "THERMAL_WAIT leg=')
        self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", "-ThermalPollSec", "30", "-ThermalRequeueMax", "0", FAKE_HEAT="0", FAKE_MEAN="75.4")
        lines = self.log().splitlines()
        at = [n for n, l in enumerate(lines) if " THERMAL_WAIT leg=" in l]
        self.assertTrue(at, "the wait was entered (else this test proves nothing)")
        after = [l for l in lines[at[0] + 1:] if " QUIET leg=" in l]
        self.assertEqual(after, [], "a re-probe was dispatched with under a second left before -DeadlineUtc")
        [b] = self.batches()
        self.assertEqual([row["status"] for row in b["legs"]], ["THERMAL_HOT_SKIPPED"], b["legs"])

    def test_adversary_bc0614c0_a1_a_clock_that_passes_the_deadline_between_admission_and_launch_dispatches_no_reprobe(self) -> None:
        # adversary-bc0614c0.json A1 (a TOCTOU): the admission read -DeadlineUtc once, and a stall between it and the process start (here: 2 s) let the re-probe start after the deadline;
        # Wait-VenueQuiet's first-probe exemption then submitted a remote job with the lease held. The seam moves the deadline, once, to 1.5 s ahead JUST BEFORE the admission reads it (so the
        # admission sees a whole second left and admits), then sleeps 2 s right after the admission and before the launch. No re-probe may follow the THERMAL_WAIT line, the typed skip is
        # made on the reading already taken, and the batch ends before any further QUIET line. (On bc0614c0 the QUIET line follows.)
        self._tree_with_agent_idle(b"300")
        self._patch_tree_runner("$dlLeftSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)",
                                "if (-not $script:r6Armed -and -not $script:r6Done) { $script:r6Armed = $true; $script:deadline = [DateTime]::UtcNow.AddMilliseconds(1500) }; $dlLeftSec = [long][Math]::Floor(($deadline - [DateTime]::UtcNow).TotalSeconds)")
        self._patch_tree_runner("$qArgs[$qArgs.IndexOf('-MaxWaitSec') + 1] = [string]$wait",
                                "if ($script:r6Armed -and -not $script:r6Done) { $script:r6Done = $true; Start-Sleep -Seconds 2 }; $qArgs[$qArgs.IndexOf('-MaxWaitSec') + 1] = [string]$wait")
        self.run_batch([self.unpaced], "-ThermalWaitCapSec", "120", "-ThermalPollSec", "1", "-ThermalRequeueMax", "0", FAKE_HEAT="0", FAKE_MEAN="75.4")
        lines = self.log().splitlines()
        at = [n for n, l in enumerate(lines) if " THERMAL_WAIT leg=" in l]
        self.assertTrue(at, "the wait was entered (else this test proves nothing)")
        after = [l for l in lines[at[0] + 1:] if " QUIET leg=" in l]
        self.assertEqual(after, [], "a re-probe was launched after the deadline had passed between its admission and its launch")
        [b] = self.batches()
        self.assertEqual([row["status"] for row in b["legs"]], ["THERMAL_HOT_SKIPPED"], b["legs"])

    def test_adversary_bc0614c0_a1_the_launch_rereads_the_deadline_last_and_the_child_gets_the_same_instant_as_a_hard_cutoff(self) -> None:
        # the class: the deadline is read once at the admission and every later statement trusted it. The launch asks again, as the last statement before the process start, and the child is
        # given the instant (-HardCutoffUtc, no first-probe exemption) for the stalls the runner cannot see (the child's own startup, the queue gate, the job write).
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        fn = src[src.index("function Invoke-QuietProbe"):src.index("function Get-OpenDispatchRefusal")]
        start = fn.index("$captured = @(& $pwshExe @qArgs")
        before = fn[:start].rstrip().splitlines()
        self.assertIn("expiredBeforeDispatch", before[-1], "the deadline re-read is the last statement before the process start")
        self.assertIn("$deadline - [DateTime]::UtcNow", before[-1])
        self.assertLess(fn.index("'-HardCutoffUtc'"), start)
        self.assertLess(fn.index("'-WaitUntilTs'"), fn.index("'-HardCutoffUtc'"), "every argument is placed before the re-read")
        quiet = (tvtg.DV / "Wait-VenueQuiet.ps1").read_text(encoding="utf-8")
        self.assertEqual(quiet.count("if (Test-WaitCutoffRefusesProbe) {"), 3,"all three probe asks (before-write, before-submit, after-probe) go through the one predicate")
        self.assertIn("{ if ($null -ne $hardCutoff -and (Get-WaitNowUtc) -ge $hardCutoff) { return $true }; $null -ne $waitCutoff -and ($null -ne $last", quiet,
                      "the hard cutoff is asked before, and without, the first-probe exemption")

    def test_adversary_pass4_a1_the_skip_after_a_stalled_cap_wait_log_also_carries_the_elapsed_wait(self) -> None:
        # adversary-9bed3018.json A1: when the room or the idle allowance no longer covered the rest of the cap after the stalled append, only the decision was cleared and the skip row / log
        # kept the wait read BEFORE the stall. The elapsed wait is stored before any of those checks, so every branch below it carries it.
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        cap_wait = src[src.index('L "START_HEAT_CAP_WAIT'):src.index("if ($gs.step -ceq 'SKIP' -and -not ($null -ne $startDec")]
        stored = cap_wait.index("$th.waitSec = $elapsedAfterLog")
        self.assertLess(cap_wait.index("waitSec = $elapsedAfterLog"), stored)
        self.assertLess(stored, cap_wait.index("$roomAfterLog = "), "stored before the room / allowance checks, so the skip branch carries it")
        self.assertLess(stored, cap_wait.index("Start-Sleep"))

    def test_adversary_pass4_a2_a_spec_with_no_backends_gets_no_unhandled_exception_from_the_class_cache(self) -> None:
        # adversary-9bed3018.json A2: backends [] passes the shape check; [string]@($specBackends)[0] threw 'Index was outside the bounds of the array.' in the cache write, ThermalWaitCapSec 0 included.
        spec = self._spec("empty-backends", {"unpaced": False}, backends=[])
        for cap in ("0", "120"):
            with self.subTest(cap=cap):
                tvlb.VenueLeaseBatchRunnerTests.setUp(self)
                r = self.run_batch([spec], "-ThermalWaitCapSec", cap, FAKE_HEAT="0", FAKE_MEAN="63.7")
                self.assertNotIn("Index was outside the bounds of the array", r.stdout + r.stderr)
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertNotIn("[string]@($specBackends)[0]\n", src.replace("{ [string]@($specBackends)[0] }", ""), "the first-backend read is guarded by the count")

    def test_a_second_leg_gets_its_own_decision(self) -> None:
        # leg 1 cool, leg 2 warm then cool: each row carries its own decision (r1's order effect is per leg)
        r = self.run_batch([self.unpaced, self.unpaced_b], "-ThermalWaitCapSec", "120", FAKE_HEAT="0", FAKE_MEAN="63.7,72.2,72.2,60.0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["status"], l["startHeatGate"]) for l in b["legs"]]
        self.assertEqual(got, [("RAN", "ADMITTED"), ("RAN", "ADMITTED_AFTER_WAIT")], b["legs"])

    def test_the_unpaced_flag_is_read_from_the_judged_spec_bytes_not_re_read(self) -> None:
        runner = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("$script:SpecUnpaced[$digestKey] = ($unpacedArg -is [bool] -and $unpacedArg)", runner)
        self.assertEqual(runner.count("$script:SpecUnpaced["), 2, "one write (the preflight's judged bytes) and one read (Test-LegUnpacedCpu): no gate-time spec read")


# BENCH-HOSTSLOW-LJ92-COVARIATE-1 (design-CPU-S1-WINDOWED-IDEA-SWEEP-1-20261129T0920Z, NO_GO): the host-speed covariate. The fixtures are modelled on the two r4 s1 cpu legs that shared build
# manifest b454b25b: a4e7e2f1 (normal host, raw_prefetch_worker_lj92_ms_avg 27.43 ms) and 87b7612e (slow host, 45.68 ms = 1.67x), plus the normal-state windowed leg 392bcd7f (31.91 ms = 1.16x).
# They are placed in ONE cell here: the covariate compares a leg with its own cell only. r1 fix 1 (adversary-ae54ac49.json): the leg child reads the value from its bound run log
# (DualVenueRunner.psm1 Get-DvLj92PrefetchAvg) and prints DVE_LJ92_PREFETCH_MS; the batch reads no file for it and names the cell from its own plan; the tag is pure (VenueChain.psm1).
DV_RUNNER = tvtg.DV / "DualVenueRunner.psm1"
VENUE_CHAIN = tvtg.DV / "VenueChain.psm1"
LJ92_NORMAL, LJ92_NORMAL_WINDOWED, LJ92_SLOW = "27.430", "31.910", "45.680"
CELL = "bachelor|m16-s1-cpu-windowed|cpu|" + "59e54abd" + "0" * 32 + "|" + "b454b25b" + "0" * 56


def module_json(module: Path, body: str, *, parse_float=None):
    r = subprocess.run([tvlb.PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                        f"$ErrorActionPreference='Stop'; Import-Module '{module}' -Force -DisableNameChecking; ConvertTo-Json -Depth 6 -Compress -InputObject @({body})"],
                       capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise AssertionError(r.stdout + r.stderr)
    return json.loads(r.stdout, parse_float=parse_float)


def ps_str(s: str) -> str:
    return "'" + s.replace("'", "''") + "'"


def lj92_avgs(logs: list[str]) -> list[dict]:
    """Get-DvLj92PrefetchAvg over each log text (each given as a PowerShell string expression)."""
    return module_json(DV_RUNNER, ", ".join(f"(Get-DvLj92PrefetchAvg -LogText ({t}))" for t in logs))


def tag(lj92: str | None, refs: list[tuple[str, str]], *, cell: str = CELL, backend: str = "cpu", extra: str = "") -> dict:
    ref = "@(" + ", ".join(f"[pscustomobject]@{{ cell = {ps_str(c)}; lj92Ms = [decimal]{ps_str(v)} }}" for c, v in refs) + ")"
    ms = "$null" if lj92 is None else f"([decimal]{ps_str(lj92)})"
    return module_json(VENUE_CHAIN, f"Get-VenueHostSpeedTag -Cell {ps_str(cell)} -Backend {ps_str(backend)} -Lj92Ms {ms} -Reference {ref}{extra}")[0]


def overlap(avg: str, session: int = 1, *, mx: str = "150.900", decodes: str = "1000", decoders: str = "4") -> str:
    # (r4, adversary-7474d496.json A1: the default session is 1, the first id the app emits; it never uses 0, MainWindow.cpp:34498-34499)
    # r2 (adversary-66e6f9e7.json A2): the app's field order (MainWindow.cpp rawPrefetchFields): decoders, ..., worker_decodes, lj92 avg, lj92 max
    return (f"[2026-11-29T01:44:00Z] [INFO] [0x1a2b] playback_smoke.overlap_summary session={session} render_starts=453 raw_prefetch_decoders={decoders} raw_prefetch_admitted=1200 "
            f"raw_prefetch_lookahead_max=8 raw_prefetch_worker_decodes={decodes} raw_prefetch_worker_lj92_ms_avg={avg} raw_prefetch_worker_lj92_ms_max={mx}")


def bounds(cases: list[tuple[str, str, str, str]]) -> list[dict]:
    """Get-VenueLj92StraddleBounds over (avg, max, decodes, decoders) cases, each given as decimal text."""
    # (each [decimal] is handed back as its invariant text: ConvertTo-Json writes a decimal through a double, which keeps 17 digits)
    # (and each input is [decimal]::Parse'd: PowerShell's [decimal]'<text>' cast goes through a double, so 467277642.763604844 became 467277642.763605)
    # (the cases travel as one `a m n d|...` string, so a long list stays inside the command-line limit)
    packed = ps_str("|".join(" ".join(c) for c in cases))
    ic = "[Globalization.CultureInfo]::InvariantCulture"
    text = "$(if ($null -ne $b.{0}) {{ ([decimal]$b.{0}).ToString(" + ic + ") }})"
    got = module_json(VENUE_CHAIN, f"{packed}.Split('|') | ForEach-Object {{ $p = @($_.Split(' ') | ForEach-Object {{ [decimal]::Parse($_, {ic}) }}); "
                                   f"$b = Get-VenueLj92StraddleBounds -AvgMs $p[0] -MaxMs $p[1] -Decodes $p[2] -Decoders $p[3]; "
                                   f"[pscustomobject]@{{ lowMs = {text.format('lowMs')}; highMs = {text.format('highMs')}; why = $b.why }} }}")
    return [{"lowMs": None if g["lowMs"] is None else Fraction(g["lowMs"]), "highMs": None if g["highMs"] is None else Fraction(g["highMs"]), "why": g["why"]} for g in got]


def _dec(f: Fraction) -> str:
    """A Fraction with at most 9 decimals as exact decimal text."""
    v = f * 10 ** 9
    assert v.denominator == 1, f
    v = v.numerator
    return f"{v // 10 ** 9}.{v % 10 ** 9:09d}"


def oracle_bounds(avg: str, mx: str, n: int, d: int) -> tuple[Fraction, Fraction]:
    """The exact interval (fractions.Fraction), low rounded down and high up to 9 decimals, as Get-VenueLj92StraddleBounds documents it."""
    half, scale = Fraction(1, 2000), 10 ** 9
    low = max(Fraction(0), (max(Fraction(0), Fraction(avg) - half) * n - d * (Fraction(mx) + half)) / (n - d))
    high = (Fraction(avg) + half) * n / (n - d)
    return Fraction(math.floor(low * scale), scale), Fraction(math.ceil(high * scale), scale)


def judge(log: str, refs: list[tuple[str, str]]) -> dict:
    """The leg's path on one log (a PowerShell string expression): the child's read (Get-DvLj92PrefetchAvg), the batch's bound (Get-VenueLj92StraddleBounds) and the INTERVAL rule of the
    tag. r3 (adversary-2a050564.json A1): the batch also passes the bound's windowWhy (-Lj92Unbounded), which turns every verdict UNKNOWN; this helper leaves it out, to pin the rule."""
    ref = "@(" + ", ".join(f"[pscustomobject]@{{ cell = {ps_str(c)}; lj92Ms = [decimal]{ps_str(v)} }}" for c, v in refs) + ")"
    body = (f"$(Import-Module '{DV_RUNNER}' -Force -DisableNameChecking; $r = Get-DvLj92PrefetchAvg -LogText ({log}); "
            f"$b = Get-VenueLj92StraddleBounds -AvgMs $r.ms -MaxMs $r.maxMs -Decodes $r.decodes -Decoders $r.decoders; "
            f"Get-VenueHostSpeedTag -Cell {ps_str(CELL)} -Backend 'cpu' -Lj92Ms $(if ($b.why) {{ $null }} else {{ $r.ms }}) -Lj92Why $b.why -Reference {ref} -Lj92LowMs $b.lowMs -Lj92HighMs $b.highMs)")
    return module_json(VENUE_CHAIN, body)[0]


# r1 fix 2 (adversary-8d8a7762.json A2): the value is the MEASURED session's (Get-DvSmokeSummaryFields: the measured_session marker, else the first summary record)
# (r4, adversary-7474d496.json A1: session 1, never 0 -- the app never emits 0, so a measured session 0 is no reading; the name is kept for the rows that use it)
SESSION0 = "[2026-11-29T01:44:00Z] [INFO] [0x1a2b] playback_smoke.summary session=1 presented_fps=16.100\n"


@requires_windows_pwsh
class HostSlowLj92CovariateModuleTests(unittest.TestCase):
    """Get-DvLj92PrefetchAvg (the leg child's read of its bound run log), Get-VenueHostSpeedTag (the pure rule) and the wiring around them, from fixtures only."""

    def test_the_slow_host_leg_87b7612e_is_tagged_against_its_normal_twin_a4e7e2f1(self) -> None:
        got = tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)])
        self.assertEqual(got["hostSpeed"], "HOSTSLOW_PROVISIONAL", got)
        self.assertEqual((got["lj92Ms"], got["refMedianMs"], got["refN"], got["ratio"], got["factor"]), (45.68, 27.43, 1, 1.6653, 1.3), got)

    def test_a_normal_state_leg_within_the_spread_is_normal(self) -> None:
        got = tag(LJ92_NORMAL_WINDOWED, [(CELL, LJ92_NORMAL)])
        self.assertEqual((got["hostSpeed"], got["ratio"]), ("NORMAL", 1.1633), got)

    def test_the_factor_is_strict_in_logged_decimal_units_and_the_reference_is_the_lower_median(self) -> None:
        # adversary-ae54ac49.json A8: 25.400 x 1.3 = 33.020 exactly; in double 33.020 / 25.400 > 1.3 tagged it
        self.assertEqual(tag("33.020", [(CELL, "25.400")])["hostSpeed"], "NORMAL")
        self.assertEqual(tag("33.021", [(CELL, "25.400")])["hostSpeed"], "HOSTSLOW_PROVISIONAL")
        self.assertEqual(tag("26.000", [(CELL, "20.000"), (CELL, "40.000")])["hostSpeed"], "NORMAL")
        got = tag("26.010", [(CELL, "20.000"), (CELL, "40.000")])
        self.assertEqual((got["hostSpeed"], got["refMedianMs"], got["refN"]), ("HOSTSLOW_PROVISIONAL", 20.0, 2), got)

    def test_an_unread_lj92_or_cell_is_a_typed_unknown_never_normal(self) -> None:
        got = tag(None, [(CELL, LJ92_NORMAL)], extra=" -Lj92Why 'no-overlap-summary-record'")
        self.assertEqual((got["hostSpeed"], got["reason"], got["lj92Ms"]), ("UNKNOWN", "lj92-unreadable: no-overlap-summary-record", None), got)
        self.assertEqual(tag("0", [(CELL, LJ92_NORMAL)])["hostSpeed"], "UNKNOWN")
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], cell="")["reason"], "no-cell")

    def test_only_the_same_cell_is_a_reference(self) -> None:
        others = [CELL.replace("b454b25b", "1" * 8), CELL.replace("59e54abd", "2" * 8), CELL.replace("windowed", "fullscreen"), CELL.replace("bachelor", "ultra-magnus")]
        got = tag(LJ92_SLOW, [(c, LJ92_NORMAL) for c in others])
        self.assertEqual((got["hostSpeed"], got["reason"], got["refN"]), ("UNKNOWN", "no-reference-leg-in-cell", 0), got)

    def test_a_leg_that_does_not_run_on_cpu_is_not_applicable_whatever_else_is_missing(self) -> None:
        # adversary-ae54ac49.json A9: the backend is decided first, so a cuda leg with no reading (or no cell) is never UNKNOWN
        self.assertEqual(tag(None, [], backend="cuda", cell="")["hostSpeed"], "NOT_APPLICABLE")
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], backend="cuda")["hostSpeed"], "NOT_APPLICABLE")
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], backend="")["hostSpeed"], "NOT_APPLICABLE")

    def test_a_factor_that_cannot_judge_is_refused(self) -> None:
        # adversary-ae54ac49.json advisory A10: NaN read every leg NORMAL and -1 tagged equal readings
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], extra=" -Factor ([decimal]1.3)")["hostSpeed"], "HOSTSLOW_PROVISIONAL")   # the positive control: a decimal factor judges
        for f in ("([double]::NaN)", "-1", "([decimal]-1)", "([decimal]0)", "1.3"):
            with self.subTest(f):
                with self.assertRaises(AssertionError):
                    tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], extra=f" -Factor {f}")

    def test_a_ratio_past_the_decimal_range_is_unknown_not_a_throw(self) -> None:
        # adversary-8d8a7762.json advisory A5
        self.assertEqual(tag("79228162514264337593543950335", [(CELL, "0.1")])["reason"], "arithmetic-overflow")
        self.assertEqual(tag("1", [(CELL, "2")], extra=" -Factor ([decimal]::MaxValue)")["reason"], "arithmetic-overflow")

    def test_the_leg_child_reads_the_final_overlap_record_body_only(self) -> None:
        # adversary-ae54ac49.json A3: a Qt location suffix that quotes a record marker, and two records joined by a bare CR
        got = lj92_avgs([
            ps_str(SESSION0 + overlap(LJ92_SLOW) + "\n"),
            ps_str(SESSION0 + overlap("27.430") + "\n[2026-12-18T00:00:00Z] [INFO] [0x1] playback_smoke.summary session=1 (C:/build playback_smoke.overlap_summary session=1 raw_prefetch_worker_lj92_ms_avg=45.680 /platform/qt/MainWindow.cpp:100)\n"),
            "(" + ps_str(SESSION0 + overlap("27.430")) + " + \"`r\" + " + ps_str(overlap("45.680")) + ")",
        ])
        # (r2 fix 1, adversary-83bea53f.json A4: two records of the measured session, here joined by a bare CR, are ambiguous: no value, never last-wins)
        self.assertEqual([g["ms"] for g in got], [45.68, 27.43, None], got)
        self.assertEqual(got[2]["why"], "overlap-summary-record-repeated-for-the-measured-session", got)

    def test_only_the_measured_sessions_overlap_record_is_read(self) -> None:
        # adversary-8d8a7762.json A2: the measured session is 3; a later Play's session 4 record is another session's counters
        marker = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.measured_session id=3\n"
        s3 = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 presented_fps=16.100\n"
        got = lj92_avgs([ps_str(marker + s3 + overlap("27.430", 3) + "\n" + overlap("45.680", 4) + "\n"),
                         ps_str(marker + s3 + overlap("45.680", 4) + "\n"),
                         ps_str(overlap("45.680") + "\n")])   # no summary and no marker: no measured session
        self.assertEqual([g["ms"] for g in got], [27.43, None, None], got)
        self.assertEqual([g["why"] for g in got[1:]], ["no-overlap-summary-record-for-the-measured-session", "no-measured-session"], got)

    def test_an_unreadable_overlap_record_is_no_value(self) -> None:
        cases = {
            "none": "$null",
            "no-record": ps_str(SESSION0 + "playback_smoke.start clip=fixture\n"),
            "no-key": ps_str(SESSION0 + overlap("1").replace("raw_prefetch_worker_lj92_ms_avg=1 ", "")),
            "zero": ps_str(SESSION0 + overlap("0")),
            "zero-decimals": ps_str(SESSION0 + overlap("0.000")),
            "nan": ps_str(SESSION0 + overlap("NaN")),
            "inf": ps_str(SESSION0 + overlap("Infinity")),
            "exp": ps_str(SESSION0 + overlap("4.568e1")),
            "neg": ps_str(SESSION0 + overlap("-45.680")),
            "text": ps_str(SESSION0 + overlap("abc")),
            "empty": ps_str(SESSION0 + overlap("")),
            "repeated": ps_str(SESSION0 + overlap("20.000") + " raw_prefetch_worker_lj92_ms_avg=50.000"),
            "case-variant": ps_str(SESSION0 + overlap("27.430") + " RAW_PREFETCH_WORKER_LJ92_MS_AVG=45.680"),   # adversary-8d8a7762.json advisory A6
            "nbsp-joined": ps_str(SESSION0 + overlap("1").replace(" raw_prefetch_worker_lj92_ms_avg=1 ", " note=word\u00a0raw_prefetch_worker_lj92_ms_avg=45.680 ")),
            "quoted": ps_str(SESSION0 + overlap("20.000").replace("raw_prefetch_worker_lj92_ms_avg=20.000", "note='raw_prefetch_worker_lj92_ms_avg=20.000'")),
            "mid-record": ps_str(SESSION0 + "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.frame n=1 playback_smoke.overlap_summary session=1 raw_prefetch_worker_lj92_ms_avg=45.680"),
        }
        got = lj92_avgs(list(cases.values()))
        self.assertEqual([g["ms"] for g in got], [None] * len(cases), dict(zip(cases, got)))
        self.assertTrue(all(g["why"] for g in got), got)

    def test_the_leg_child_prints_the_value_from_its_bound_log_before_the_receipt_lines(self) -> None:
        leg = (tvtg.DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        # adversary-8d8a7762.json A1: only a receipt WRITTEN as PASS or FAIL (the writer re-derived it from the launcher-bound log) prints a value
        self.assertIn("$lj92Text = $(if ((Test-DvOrdinalIn $Outcome @('PASS', 'FAIL')) -and $null -ne $lj92 -and $null -ne $lj92.ms)", leg)
        self.assertLess(leg.index('Write-Output "DVE_LJ92_PREFETCH_MS='), leg.index('Write-Output "DVE_RECEIPT_PATH=$path"'))
        self.assertIn("$runLogText = [Text.Encoding]::UTF8.GetString($logBytes)", leg)   # the bytes evidence.logSha256 hashes

    def test_r2_a4_the_leg_child_parses_no_log_after_its_receipt_write(self) -> None:
        # adversary-66e6f9e7.json A4: the read ran inside Complete-Receipt, AFTER Write-DvReceipt, adding its parse to a child that may finish tens of ms inside the parent's bound.
        # It now runs in the evidence phase with the other run-log readers, BEFORE the receipt write, on the measured session those readers already derived; Complete-Receipt prints only.
        leg = (tvtg.DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        start = leg.index("function Complete-Receipt(")
        body = "\n".join(l for l in leg[start:leg.index("\nfunction ", start + 1)].splitlines() if not l.lstrip().startswith("#"))   # code only, never its comments
        self.assertNotIn("Get-DvLj92PrefetchAvg", body)
        self.assertNotIn("Get-DvLogRecordBodies", body)
        self.assertIn("$lj92 = $script:lj92Reading", body)
        read = leg.index("$script:lj92Reading = Get-DvLj92PrefetchAvg -LogText $runLogText -Session $(if ($null -ne $playback) { [string]$playback.summarySession } else { '' })")
        self.assertLess(leg.index("$playback = Get-DvPlaybackEvidence"), read)   # the session it reuses is derived first
        self.assertLess(leg.index("$receipt.lookLabel = Get-DvLookLabelEvidence -LogText $runLogText"), read)
        code = "\n".join(l for l in leg.splitlines() if not l.lstrip().startswith("#"))
        self.assertEqual(code.count("Get-DvLj92PrefetchAvg"), 1, "one read, in the evidence phase")

    def test_r2_a4_a_passed_session_is_the_same_reading_without_a_second_summary_parse(self) -> None:
        # the -Session the leg passes (its playback evidence's summarySession) reads what the derived session reads; an empty one is no session
        marker = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.measured_session id=3\n"
        s3 = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 presented_fps=16.100\n"
        log = ps_str(marker + s3 + overlap("27.430", 3) + "\n" + overlap("45.680", 4) + "\n")
        got = module_json(DV_RUNNER, f"(Get-DvLj92PrefetchAvg -LogText ({log})), (Get-DvLj92PrefetchAvg -LogText ({log}) -Session '3'), (Get-DvLj92PrefetchAvg -LogText ({log}) -Session '')")
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(27.43, ""), (27.43, ""), (None, "no-measured-session")], got)
        self.assertEqual((got[0]["maxMs"], got[0]["decodes"], got[0]["decoders"]), (150.9, 1000, 4), got)

    def test_r2_a1_a_record_naming_another_session_supplies_no_value_on_any_reader(self) -> None:
        # adversary-66e6f9e7.json A1, its input verbatim: measured session 3, a genuine session=3 overlap record, then `overlap_summary session=3 session=4 ...=45.680`
        marker = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.measured_session id=3\n"
        s3 = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 presented_fps=16.100\n"
        doubled = [overlap("45.680", 3).replace("session=3", "session=3 session=4"), overlap("45.680", 3).replace("session=3", "session=3 SESSION=4"),
                   overlap("45.680", 3).replace("render_starts=453", "render_starts=453 x(session=4)")]
        got = lj92_avgs([ps_str(marker + s3 + overlap("27.430", 3) + "\n" + d + "\n") for d in doubled] + [ps_str(marker + s3 + overlap("27.430", 3) + "\n")])
        self.assertEqual([g["ms"] for g in got], [None, None, None, 27.43], got)
        # (r2 fix 1: beside the genuine record the doubled one is also a second session-3 record, so it reads repeated; ALONE it reads as naming session twice)
        self.assertEqual({g["why"] for g in got[:3]}, {"overlap-summary-record-repeated-for-the-measured-session"}, got)
        got = lj92_avgs([ps_str(marker + s3 + d + "\n") for d in doubled])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-names-session-more-than-once")] * 3, got)

    def test_r2_fix1_its_inputs_verbatim_a_prefix_a_folded_key_or_a_second_record_supplies_no_value(self) -> None:
        # adversary-83bea53f.json A2 (a field or a session word inside the log prefix's bracket groups), A3 (a second key mention after U+212A, which ignore-case folds into
        # [A-Za-z]) and A4 (a later record that claims the measured session again, after another session started)
        marker = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.measured_session id=3\n"
        s3 = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 presented_fps=16.100\n"
        body = "playback_smoke.overlap_summary session=3 raw_prefetch_worker_lj92_ms_max=60.000 raw_prefetch_worker_decodes=1000 raw_prefetch_decoders=1"
        good = overlap("27.430", 3)
        kelvin = "K"
        cases = {
            "A2 avg in the prefix": marker + s3 + "[ raw_prefetch_worker_lj92_ms_avg=45.680 ] " + body + "\n",
            "A4 a later record claims session 3": marker + s3 + good + "\n[2026-11-29T01:45:00Z] [INFO] [0x1] playback_smoke.start session=4\n" + overlap("45.680", 3) + "\n",
        }
        for key in ("raw_prefetch_worker_lj92_ms_avg", "raw_prefetch_worker_lj92_ms_max", "raw_prefetch_worker_decodes", "raw_prefetch_decoders"):
            cases[f"A3 {key}"] = marker + s3 + good + f" {kelvin}{key}=1\n"
        got = lj92_avgs([ps_str(v) for v in cases.values()])
        self.assertEqual([g["ms"] for g in got], [None] * len(cases), dict(zip(cases, got)))
        self.assertEqual(got[1]["why"], "overlap-summary-record-repeated-for-the-measured-session", got)
        self.assertTrue(all(g["why"].endswith("-key-repeated") for g in got[2:]), got)
        # controls: a genuine record behind a prefix that holds the word session still reads (the prefix is no part of the record); the session-line reader takes no field from a prefix
        got = lj92_avgs([ps_str(marker + s3 + "[session] " + good.split("] ", 3)[3] + "\n"), ps_str(marker + s3 + good + "\n")])
        self.assertEqual([g["ms"] for g in got], [27.43, 27.43], got)
        pace = marker + s3 + "[ pace_fps=24.000 ] playback_smoke.pace_summary session=3 first_present_ms=40.000\n"
        r = module_json(DV_RUNNER, f"(Get-DvSmokeSessionLineFields -LogText {ps_str(pace)} -Marker 'pace_summary').ContainsKey('pace_fps'), "
                                   f"(Get-DvSmokeSessionLineFields -LogText {ps_str(pace)} -Marker 'pace_summary')['first_present_ms']")
        self.assertEqual(r, [False, "40.000"], r)

    def test_r2_fix1_a5_a_max_no_record_can_carry_is_no_reading(self) -> None:
        # adversary-83bea53f.json A5, its input: avg 27.430 over 1000 decodes (sum at most 27430.5 ms) with max 60000.000: no such record exists
        got = bounds([("27.430", "60000.000", "1000", "1"), ("27.430", "27430.500", "1000", "1"), ("27.430", "27431.001", "1000", "1")])
        self.assertEqual([g["why"] for g in got], ["lj92-max-above-the-sum-of-all-decodes", "", "lj92-max-above-the-sum-of-all-decodes"], got)

    def test_r2_a1_siblings_the_summary_conform_and_session_line_readers_refuse_it_too(self) -> None:
        marker = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.measured_session id=3\n"
        s3 = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 presented_fps=16.100\n"
        # siblings in DualVenueRunner.psm1 (the adversary's :1222, :1237, :3138): the LAST summary, the conform record and a session line (pace_summary) refuse such a record whole
        pace = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.pace_summary session=3 session=4 pace_fps=24.000\n"
        conform = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.conform session=3 session=4 clip_fps=24.000 playback_fps=23.976 conform_active=1\n"
        last = "[2026-11-29T01:44:00Z] [INFO] [0x1] playback_smoke.summary session=3 session=4 presented_fps=99.000\n"
        r = module_json(DV_RUNNER, f"(Get-DvSmokeSummaryFields -LogText {ps_str(marker + s3 + last)}).fields.Count, "
                                   f"(Get-DvSmokeSessionLineRead -LogText {ps_str(marker + s3 + pace)} -Marker 'pace_summary').unreadable, "
                                   f"(Get-DvSmokeSessionLineFields -LogText {ps_str(marker + s3 + pace)} -Marker 'pace_summary').Count, "
                                   f"(Get-DvPlaybackEvidence -Summary $null -EvidenceManifest $null -ResultJson $null -LogText {ps_str(marker + s3 + conform)} -LogSha256 '' -ExpectedClipId 'x').conformActive")
        self.assertEqual(r, [0, True, 0, None], r)
        # controls: the same records naming session once read as before
        r = module_json(DV_RUNNER, f"(Get-DvSmokeSummaryFields -LogText {ps_str(marker + last.replace(' session=4', ''))}).fields['presented_fps'], "
                                   f"(Get-DvSmokeSessionLineRead -LogText {ps_str(marker + s3 + pace.replace(' session=4', ''))} -Marker 'pace_summary').unreadable, "
                                   f"(Get-DvSmokeSessionLineFields -LogText {ps_str(marker + s3 + pace.replace(' session=4', ''))} -Marker 'pace_summary')['pace_fps'], "
                                   f"(Get-DvPlaybackEvidence -Summary $null -EvidenceManifest $null -ResultJson $null -LogText {ps_str(marker + s3 + conform.replace(' session=4', ''))} -LogSha256 '' -ExpectedClipId 'x').conformActive")
        self.assertEqual(r, ["99.000", False, "24.000", 1], r)

    def test_r2_a2_a_decode_straddling_the_session_reset_never_tags_the_leg(self) -> None:
        # adversary-66e6f9e7.json A2, its input: one worker decode of 1200 ms (started 1100 ms before the reset) charged to the measured Play's 100 decodes of 27.430 ms: the logged avg is
        # (100 x 27.430 + 1200) / 101 = 39.040, max 1200.000. The Play's own mean (27.430) is not slow, so the leg is never HOSTSLOW_PROVISIONAL (the interval straddles the limit: UNKNOWN)
        s0 = SESSION0
        got = judge(ps_str(s0 + overlap("39.040", mx="1200.000", decodes="101", decoders="1") + "\n"), [(CELL, LJ92_NORMAL)])
        self.assertEqual(got["hostSpeed"], "UNKNOWN", got)
        self.assertTrue(got["reason"].startswith("reset-straddle-ambiguous"), got)
        self.assertLessEqual(got["lj92LowMs"], 27.43, got)
        # controls: the slow host leg 87b7612e (every decode slow, n large) is still tagged, and the normal twin is still normal, through the same path
        self.assertEqual(judge(ps_str(s0 + overlap(LJ92_SLOW) + "\n"), [(CELL, LJ92_NORMAL)])["hostSpeed"], "HOSTSLOW_PROVISIONAL")
        self.assertEqual(judge(ps_str(s0 + overlap(LJ92_NORMAL_WINDOWED) + "\n"), [(CELL, LJ92_NORMAL)])["hostSpeed"], "NORMAL")
        # too few decodes to know any is the Play's: no reading
        got = judge(ps_str(s0 + overlap("45.680", decodes="4", decoders="4") + "\n"), [(CELL, LJ92_NORMAL)])
        self.assertEqual(got["hostSpeed"], "UNKNOWN", got)
        self.assertIn("too-few-decodes-to-bound-the-reset-straddle", got["reason"])

    def test_r2_a2_the_bounds_match_an_exact_fraction_oracle(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4: generated inputs against fractions.Fraction (the documented formula, floor/ceil at 9 decimals)
        rng = random.Random(20261218)
        cases = [("27.430", "150.900", "1000", "4"), ("39.040", "1200.000", "101", "1"), ("0.001", "0.001", "2", "1"), ("999999999.999999999", "999999999.999999999", "999999999", "9999"),
                 ("0.000000001", "999999999.999999999", "999999999", "1"), ("123456789.123456789", "123456789.123456790", "999999998", "9999"),
                 ("45.680", "1200.000", "10", "4")]   # (the last: the straddle can explain every ms, so low is 0, never below it)
        # (r4, adversary-7474d496.json A4 sibling: avg and max are drawn as the app prints them, whole thousandths over the full 9-integer-digit range; the 9-decimal rows above are refused)
        for _ in range(60):
            n = rng.randint(2, 999999999); d = rng.randint(1, min(9999, n - 1)); avg = Fraction(rng.randint(1, 10 ** 12 - 1), 1000); mx = avg + Fraction(rng.randint(0, 10 ** 6), 1000)
            if mx >= 10 ** 9:
                mx = avg
            cases.append((_dec(avg), _dec(mx), str(n), str(d)))
        for _ in range(30):   # the app's own shape: 3 decimals, a few thousand decodes, 1-4 decoders
            n = rng.randint(2, 50000); d = rng.randint(1, min(4, n - 1)); avg = Fraction(rng.randint(1, 120000), 1000); mx = avg + Fraction(rng.randint(0, 2000000), 1000)
            cases.append((_dec(avg), _dec(mx), str(n), str(d)))
        got = bounds(cases)
        for (a, m, n, d), g in zip(cases, got):
            with self.subTest(case=(a, m, n, d)):
                if (Fraction(a) * 1000).denominator != 1 or (Fraction(m) * 1000).denominator != 1:   # (r4 A4 sibling: finer than the app's 3 decimals is no record)
                    self.assertEqual(g["why"], "lj92-bound-input-unreadable", g)
                    continue
                if int(d) > 4:   # (r3 pass 7, adversary-ba570653.json A2: the app runs at most 4 prefetch decoders, src/mlv/mlv_object.h:31)
                    self.assertEqual(g["why"], "lj92-decoders-above-the-app-cap-of-4", g)
                    continue
                if Fraction(m) - Fraction(1, 2000) > (Fraction(a) + Fraction(1, 2000)) * int(n):   # (r2 fix 1, A5: a max no record can carry is refused, by the same exact rule)
                    self.assertEqual(g["why"], "lj92-max-above-the-sum-of-all-decodes", g)
                    continue
                lo, hi = oracle_bounds(a, m, int(n), int(d))
                self.assertEqual(g["why"], "", g)
                self.assertEqual((Fraction(str(g["lowMs"])), Fraction(str(g["highMs"]))), (lo, hi), g)

    def test_r2_a2_the_interval_holds_the_plays_own_mean_whatever_the_straddling_decodes_took(self) -> None:
        # property: draw the Play's own decodes and up to D straddling decodes (any length up to the max), print avg / max as the app does (3 decimals), and the Play's own mean lies inside
        rng = random.Random(1218)
        cases, truth = [], []
        for _ in range(60):
            d = rng.randint(1, 4); own = [Fraction(rng.randint(5000, 90000), 1000) for _ in range(rng.randint(d + 1, 400))]
            straddle = [Fraction(rng.randint(0, 3000000), 1000) for _ in range(rng.randint(0, d))]
            every = own + straddle
            avg, mx = sum(every) / len(every), max(every)
            cases.append((f"{float(avg):.3f}", f"{float(mx):.3f}", str(len(every)), str(d)))
            truth.append(sum(own) / len(own))
        for case, g, t in zip(cases, bounds(cases), truth):
            with self.subTest(case=case):
                self.assertEqual(g["why"], "", g)
                self.assertLessEqual(Fraction(str(g["lowMs"])), t, g)
                self.assertGreaterEqual(Fraction(str(g["highMs"])), t, g)

    def test_r2_a2_the_tag_is_decided_on_the_intervals(self) -> None:
        def itag(lo: str, v: str, hi: str, refs: list[tuple[str, str, str]]) -> dict:
            ref = "@(" + ", ".join(f"[pscustomobject]@{{ cell = {ps_str(CELL)}; lj92Ms = [decimal]{ps_str(rv)}; lowMs = [decimal]{ps_str(rl)}; highMs = [decimal]{ps_str(rh)} }}" for rl, rv, rh in refs) + ")"
            return module_json(VENUE_CHAIN, f"Get-VenueHostSpeedTag -Cell {ps_str(CELL)} -Backend 'cpu' -Lj92Ms ([decimal]{ps_str(v)}) -Lj92LowMs ([decimal]{ps_str(lo)}) "
                                            f"-Lj92HighMs ([decimal]{ps_str(hi)}) -Reference {ref}")[0]
        ref = [("20.000", "25.400", "25.400")]   # low 20, high 25.4: HOSTSLOW needs low > 33.020, NORMAL needs high <= 26.000
        self.assertEqual(itag("33.020", "40.000", "50.000", ref)["hostSpeed"], "UNKNOWN")
        self.assertEqual(itag("33.021", "40.000", "50.000", ref)["hostSpeed"], "HOSTSLOW_PROVISIONAL")
        self.assertEqual(itag("10.000", "20.000", "26.000", ref)["hostSpeed"], "NORMAL")
        self.assertEqual(itag("10.000", "20.000", "26.001", ref)["hostSpeed"], "UNKNOWN")
        # a bound on one side only, or an interval that does not hold its value, is no reading
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], extra=" -Lj92LowMs ([decimal]40)")["reason"], "lj92-bounds-unreadable")
        self.assertEqual(tag(LJ92_SLOW, [(CELL, LJ92_NORMAL)], extra=" -Lj92LowMs ([decimal]46) -Lj92HighMs ([decimal]50)")["reason"], "lj92-bounds-unreadable")

    def test_the_runner_wiring_reads_no_file_and_is_a_marker_only(self) -> None:
        # adversary-ae54ac49.json A1/A5/A6/A7: no read at all (nothing can hold the batch); the tag never assigns class, counted or outcome
        # r5 (adversary-2ff6327f.json pass9-A3) and r5 fix 1 (adversary-a88bc688.json A1): the value the leg's receipt binds rides on the ONE host-load read of the verified receipt bytes
        # (-WithReceiptLj92, with the leg's planned identity formed before it); item 12 itself still reads no file and names the receipt only by its published sha (one reading per receipt)
        src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        start = src.index("# item 12 (BENCH-HOSTSLOW-LJ92-COVARIATE-1): the host-speed covariate")
        end = src.index("$b.legs.Add([pscustomobject]$row); Add-Result $leg 'RAN' $row", start)
        block = src[start:end]
        self.assertLess(src.index("$counted = ($class -ceq 'QUIET_PRELOAD_OK')"), start)
        for forbidden in ("$class =", "$counted =", "$outcome =", "$row['class']", "$row['counted']", "$row['outcome']", "Read-Venue", "Get-Content", "ReadAll", "Test-Path", "Get-VenueLegHostLoad"):
            self.assertNotIn(forbidden, block)
        self.assertNotIn("$receipt", block.replace("$receiptSha", ""))
        # (the call line still ENDS with -CallDeadlineUtc $deadline: test_venue_leg_hostload_reference.py:925 pins the Limit guard right after it)
        hl_call = "$hl = Get-VenueLegHostLoad -ReceiptPath $receipt -PlannedLegType $plannedType -ExpectReceiptSha256 $receiptSha -WithReceiptLj92 -ReceiptLj92Subject $hsSubject -ReadTimeoutSec 20.0 -CallDeadlineUtc $deadline\n"
        self.assertEqual(src.count("Get-VenueLegHostLoad -ReceiptPath"), 1)
        self.assertLess(src.index("$hsBackend = Get-LegRunBackend $leg"), src.index(hl_call))
        self.assertLess(src.index(hl_call), start)
        self.assertIn("$hsStdoutLines = @(([string]$lp.stdout) -split '\\r\\n|\\r|\\n')", block)   # (r3 pass 6 A4: stdout alone, split on CRLF / CR / LF)
        # (r3: any spelling, a bare marker too, is a claim; r4, adversary-7474d496.json A3: through the one culture-free helper whose name boundary never folds U+212A)
        self.assertIn("$hsLines = @(Get-VenueStdoutClaimLines -Lines $hsStdoutLines -Key 'DVE_LJ92_PREFETCH_MS')", block)
        self.assertIn("$hsOutcomes = @(Get-VenueStdoutClaimLines -Lines $hsStdoutLines -Key 'DVE_OUTCOME')", block)   # (r3 A4: the stdout outcome alone)
        self.assertNotIn("$_ -match '^\\s*DVE_", block)
        # adversary-8d8a7762.json A3: no log write of its own (a guarded write can stall); the tag rides on the LEG line the batch already writes
        self.assertNotIn("HOST_SPEED", src)
        self.assertNotIn("LogBest", block)
        self.assertNotIn(" L ", block)


@requires_windows_pwsh
class HostSlowLj92CovariateRunnerTests(unittest.TestCase):
    """The lease batch with the fake leg printing DVE_LJ92_PREFETCH_MS (FAKE_LEG_LJ92). Four spec files, one cell (the same legId)."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log

    @classmethod
    def setUpClass(cls) -> None:
        tvlb.VenueLeaseBatchRunnerTests.setUpClass.__func__(cls)
        (cls.tmp / "fake-quiet.ps1").write_text(FAKE_QUIET_MEAN, encoding="utf-8")
        cls.cell = []
        for i in range(4):
            p = cls.tmp / f"hs-{i}.json"
            p.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "hs-cell", "backends": ["cpu", "cuda"], "scaleFactor": 1,
                                     "generatorArgs": {"swapInterval": 1}}), encoding="utf-8")
            cls.cell.append(p)

    @classmethod
    def tearDownClass(cls) -> None:
        tvlb.VenueLeaseBatchRunnerTests.tearDownClass.__func__(cls)

    def leg_lines(self) -> list[str]:
        return [l for l in self.log().splitlines() if re.search(r" LEG \S+ RAN batch=", l)]

    def test_a_slow_host_leg_is_tagged_and_stays_counted(self) -> None:
        # r3 (adversary-2a050564.json A1): the four logged numbers bound no Play window, so the batch issues no verdict (UNKNOWN lj92-play-window-unbounded) on the slow leg 87b7612e either;
        # its reading, the reference median and the ratio are still on the row and the LEG line (data), and every leg stays counted
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["status"], l["class"], l["counted"], l["hostSpeed"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [("RAN", "QUIET_PRELOAD_OK", True, "UNKNOWN", 27.43, 0), ("RAN", "QUIET_PRELOAD_OK", True, "UNKNOWN", 31.91, 1),
                               ("RAN", "QUIET_PRELOAD_OK", True, "UNKNOWN", 45.68, 2)], b["legs"])
        self.assertEqual((b["legs"][2]["hostSpeedRefMedianMs"], b["legs"][2]["hostSpeedRatio"]), (27.43, 1.6653), b["legs"][2])
        self.assertTrue(all(l["hostSpeedReason"].startswith("lj92-play-window-unbounded: ") for l in b["legs"][1:]), b["legs"])
        legs = self.leg_lines()
        self.assertTrue(all(" counted=True " in l for l in legs), legs)
        self.assertEqual([l[l.index(" hostSpeed="):] for l in legs],
                         [" hostSpeed=UNKNOWN lj92Ms=27.430 hostSpeedRefMedianMs=NA hostSpeedRefN=0", " hostSpeed=UNKNOWN lj92Ms=31.910 hostSpeedRefMedianMs=27.430 hostSpeedRefN=1",
                          " hostSpeed=UNKNOWN lj92Ms=45.680 hostSpeedRefMedianMs=27.430 hostSpeedRefN=2"], legs)

    def test_a_leg_that_is_no_measurement_is_no_reading_and_no_reference(self) -> None:
        # adversary-8d8a7762.json A1 (the batch sibling): leg 1 ended INVALID (its log failed the writer's binding), so whatever it printed it is UNKNOWN and seeds no reference
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_OUTCOMES="INVALID,PASS", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["outcome"], l["hostSpeed"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [("INVALID", "UNKNOWN", None, 0), ("PASS", "UNKNOWN", 45.68, 0)], b["legs"])

    def test_two_values_printed_are_ambiguous(self) -> None:
        # adversary-8d8a7762.json advisory A7: a reference, then a leg whose child printed 27.430 and then 45.680: UNKNOWN, never last-wins
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},dup:{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["hostSpeed"], l["lj92PrefetchMs"]) for l in b["legs"]], [("UNKNOWN", 27.43), ("UNKNOWN", None)], b["legs"])
        self.assertIn("more than one", b["legs"][1]["hostSpeedReason"])

    def test_one_legid_on_two_workloads_is_two_cells(self) -> None:
        # adversary-8d8a7762.json A4: two specs that share legId hs-cell but not their bytes (rawPrefetchDecoders 1 vs 4): the second has no reference in its own cell
        specs = []
        for i, k in enumerate((1, 4)):
            p = self.tmp / f"hs-k{k}.json"
            p.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "hs-cell", "backends": ["cpu", "cuda"], "scaleFactor": 1,
                                     "generatorArgs": {"swapInterval": 1, "rawPrefetchDecoders": k}}), encoding="utf-8")
            specs.append(p)
        r = self.run_batch(specs, "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["hostSpeed"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, "UNKNOWN", 0), (True, "UNKNOWN", 0)], b["legs"])

    def test_an_unread_lj92_reads_unknown_and_a_tagged_leg_is_no_reference(self) -> None:
        # leg 2 printed UNKNOWN (UNKNOWN, never NORMAL) and joins no pool; legs 3 and 4 are judged against leg 1 and (leg 4) leg 3 too. r3 (adversary-2a050564.json A1): no reading is
        # tagged from the four numbers, so no reading is kept out of the pool as tagged either (leg 4: refN 2)
        r = self.run_batch(self.cell, "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},UNKNOWN,{LJ92_SLOW},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["counted"], l["hostSpeed"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [(True, "UNKNOWN", 0), (True, "UNKNOWN", 0), (True, "UNKNOWN", 1), (True, "UNKNOWN", 2)], b["legs"])
        self.assertTrue(b["legs"][1]["hostSpeedReason"].startswith("lj92-unreadable"), b["legs"][1])
        self.assertTrue(b["legs"][2]["hostSpeedReason"].startswith("lj92-play-window-unbounded: "), b["legs"][2])

    def test_a_cuda_leg_is_not_applicable(self) -> None:
        # adversary-ae54ac49.json A9: the planned cuda backend decides NOT_APPLICABLE and no HOST_SPEED line, whatever the leg printed (a value on STDERR is never read: the next row)
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", "-Backend", "cuda", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([l["hostSpeed"] for l in b["legs"]], ["NOT_APPLICABLE", "NOT_APPLICABLE"], b["legs"])
        self.assertTrue(all(l.endswith(" hostSpeed=NOT_APPLICABLE lj92Ms=UNKNOWN hostSpeedRefMedianMs=NA hostSpeedRefN=0") for l in self.leg_lines()), self.leg_lines())

    def test_r2_a2_a_straddled_reading_is_unknown_and_the_row_carries_its_interval(self) -> None:
        # adversary-66e6f9e7.json A2 through the batch: leg 2's line is the adversary's record (avg 39.040 over 101 decodes, one 1200 ms decode straddling the reset, 1 decoder)
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0",
                           FAKE_LEG_LJ92=f"{LJ92_NORMAL},39.040 max=1200.000 decodes=101 decoders=1,{LJ92_SLOW} max=1200.000 decodes=4 decoders=4")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["counted"], l["hostSpeed"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [(True, "UNKNOWN", 27.43, 0), (True, "UNKNOWN", 39.04, 1), (True, "UNKNOWN", None, 0)], b["legs"])
        # (r3, adversary-2a050564.json A1: the batch issues no interval verdict at all now; the interval rule itself is pinned on the module, test_r2_a2_the_tag_is_decided_on_the_intervals)
        self.assertTrue(b["legs"][1]["hostSpeedReason"].startswith("lj92-play-window-unbounded: "), b["legs"][1])
        self.assertIn("too-few-decodes-to-bound-the-reset-straddle", b["legs"][2]["hostSpeedReason"])
        self.assertEqual((b["legs"][0]["lj92PrefetchLowMs"], b["legs"][0]["lj92PrefetchHighMs"]), (27.298692771, 27.540662651), b["legs"][0])

    def test_r2_a2_an_avg_without_its_max_decodes_and_decoders_is_no_reading(self) -> None:
        # the r1 line shape (a bare avg, or an avg with only some of the four values): the batch never judges an avg it cannot bound
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW} max=60.000")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        b = self.batches()[-1]
        self.assertEqual([(l["hostSpeed"], l["lj92PrefetchMs"]) for l in b["legs"]], [("UNKNOWN", 27.43), ("UNKNOWN", None)], b["legs"])

    def test_a_value_on_stderr_is_no_reading(self) -> None:
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},stderr:{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        b = self.batches()[-1]
        self.assertEqual([(l["hostSpeed"], l["lj92PrefetchMs"]) for l in b["legs"]], [("UNKNOWN", 27.43), ("UNKNOWN", None)], b["legs"])


# ---- BENCH-HOSTSLOW-LJ92-COVARIATE-1 r3 (adversary-2a050564.json A1-A5, advisories A7, A8) ----------------------------------------------------------------------------------------------
R3_MARK = "playback_smoke.measured_session id=3\n"
R3_SUM = "playback_smoke.summary session=3 presented_fps=16.100\n"
R3_GOOD = ("playback_smoke.overlap_summary session=3 raw_prefetch_worker_lj92_ms_avg=27.430 raw_prefetch_worker_lj92_ms_max=60.000 raw_prefetch_worker_decodes=1000 "
           "raw_prefetch_decoders=1")


def r3_record(avg: str, mx: str, n: str, *, opening: str = "playback_smoke.overlap_summary session=3", decoders: str = "1") -> str:
    return f"{opening} raw_prefetch_worker_lj92_ms_avg={avg} raw_prefetch_worker_lj92_ms_max={mx} raw_prefetch_worker_decodes={n} raw_prefetch_decoders={decoders}"


@requires_windows_pwsh
class HostSlowLj92CovariateR3ModuleTests(unittest.TestCase):
    """r3: A1 (the four logged numbers bound no Play window: never a tag), A2 (every record that claims the measured session counts), A5 (the reader refuses a max no record can
    carry), advisories A7 (a session that is no number) and A8 (a dictionary reference's bounds are read)."""

    def test_r3_a1_its_input_the_four_numbers_bound_the_reset_straddle_only_so_the_bounds_say_the_window_is_unbounded(self) -> None:
        # adversary-2a050564.json A1: the Play's end tail (two 100 ms decodes after MainWindow.cpp:38308, before the :38760 snapshot) and the opening edge (two 5 ms decodes before
        # :34880) are charged and NOT bounded by D: the interval [36.138400990, 37.129514852] excluded the Play's own 35.500 and tagged it. The bound says so (windowWhy), always.
        got = module_json(VENUE_CHAIN, "(Get-VenueLj92StraddleBounds -AvgMs ([decimal]'36.765') -MaxMs ([decimal]'100.000') -Decodes ([decimal]102) -Decoders ([decimal]1)), "
                                       "(Get-VenueLj92StraddleBounds -AvgMs ([decimal]'36.100') -MaxMs ([decimal]'36.100') -Decodes ([decimal]100) -Decoders ([decimal]1)), "
                                       "(Get-VenueLj92StraddleBounds -AvgMs ([decimal]'27.430') -MaxMs ([decimal]'27.430') -Decodes ([decimal]100) -Decoders ([decimal]1))")
        for g in got:
            self.assertEqual(g.get("why"), "", g)
            self.assertTrue(str(g.get("windowWhy") or "").startswith("the overlap record logs no in-window decode count"), g)
        # and the tag never issues a verdict on a reading whose window is unbounded: UNKNOWN, typed, its reference median still carried as data
        body = ("$rb = Get-VenueLj92StraddleBounds -AvgMs ([decimal]'27.430') -MaxMs ([decimal]'27.430') -Decodes ([decimal]100) -Decoders ([decimal]1); "
                "$cb = Get-VenueLj92StraddleBounds -AvgMs ([decimal]'36.765') -MaxMs ([decimal]'100.000') -Decodes ([decimal]102) -Decoders ([decimal]1); "
                f"Get-VenueHostSpeedTag -Cell {ps_str(CELL)} -Backend 'cpu' -Lj92Ms ([decimal]'36.765') -Lj92LowMs $cb.lowMs -Lj92HighMs $cb.highMs -Lj92Unbounded $cb.windowWhy "
                f"-Reference @([pscustomobject]@{{ cell = {ps_str(CELL)}; lj92Ms = [decimal]'27.430'; lowMs = $rb.lowMs; highMs = $rb.highMs }})")
        t = module_json(VENUE_CHAIN, body)[0]
        self.assertEqual((t["hostSpeed"], t["refN"], t["refMedianMs"]), ("UNKNOWN", 1, 27.43), t)
        self.assertTrue(t["reason"].startswith("lj92-play-window-unbounded: the overlap record logs no in-window decode count"), t)

    def test_r3_a2_its_input_every_record_that_claims_the_measured_session_is_a_repeat_whatever_its_spelling(self) -> None:
        # adversary-2a050564.json A2, its input verbatim: the genuine record, then a copy (avg 45.680) whose opening is `  session=3`, `session=03` or `session=4 session=3`
        openings = ["playback_smoke.overlap_summary  session=3", "playback_smoke.overlap_summary session=03", "playback_smoke.overlap_summary session=4 session=3"]
        logs = [R3_MARK + R3_SUM + R3_GOOD + "\n" + r3_record("45.680", "60.000", "1000", opening=o) + "\n" for o in openings]
        got = lj92_avgs([ps_str(l) for l in logs])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-repeated-for-the-measured-session")] * 3, got)
        # controls: the app's own canonical record of ANOTHER session (4, 30, 04) never makes the reading ambiguous, and the genuine record alone reads. (pass 6: a record that names
        # two sessions, `session=4 session=31`, is not provably another session's, so it is a claim: Test-DvRecordMentionsSession's inverted rule)
        others = ["playback_smoke.overlap_summary session=4", "playback_smoke.overlap_summary session=30", "playback_smoke.overlap_summary session=40"]   # (pass 7 A8: 04 is a claim)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n" + r3_record("45.680", "60.000", "1000", opening=o) + "\n") for o in others] + [ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(27.43, "")] * 4, got)
        # alone, a record that names the measured session only in a non-canonical spelling is no reading either
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record("27.430", "60.000", "1000", opening=o) + "\n") for o in openings])
        self.assertEqual([g["ms"] for g in got], [None] * 3, got)

    def test_r3_a2_property_generated_session_spellings_against_the_generators_own_oracle(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): the oracle is what the generator BUILT: a record is a claim unless it is provably ANOTHER session's canonical record (one
        # space, one session token, a number other than the measured one: pass 6, the inverted rule); a reading exists iff exactly one record is a claim and it is the canonical
        # `marker session=<m>` naming session once
        rng = random.Random(20261218 + 3)
        logs, want = [], []
        for _ in range(48):
            m = rng.randint(0, 40)
            recs, claims, canon = [], 0, None
            for i in range(rng.randint(1, 3)):
                tokens = [rng.choice([m, m, rng.randint(0, 40)]) for _ in range(rng.choice([1, 1, 1, 2]))]
                zeros = [rng.choice(["", "", "0", "00"]) for _ in tokens]
                space = rng.choice([" ", " ", "  "])
                opening = "playback_smoke.overlap_summary" + space + " ".join(f"session={z}{t}" for z, t in zip(zeros, tokens))
                avg = f"{rng.randint(20000, 70000) / 1000:.3f}"
                recs.append(r3_record(avg, "200.000", "1000", opening=opening))
                # (pass 7 A8: only an id the app can emit -- plain digits, no leading zero, not 0 -- is provably another session)
                if not (space == " " and len(tokens) == 1 and zeros[0] == "" and tokens[0] != m and tokens[0] != 0):
                    claims += 1
                    canon = avg if (space == " " and len(tokens) == 1 and zeros[0] == "") else None
            logs.append(f"playback_smoke.measured_session id={m}\nplayback_smoke.summary session={m} presented_fps=16.100\n" + "\n".join(recs) + "\n")
            # (r4, adversary-7474d496.json A1: a measured session 0 is no id the app emits, so it is never read, whatever its records say)
            want.append(float(canon) if claims == 1 and canon is not None and m != 0 else None)
        got = lj92_avgs([ps_str(l) for l in logs])
        for log, g, w in zip(logs, got, want):
            with self.subTest(log=log):
                self.assertEqual(g["ms"], w, g)
        self.assertTrue(any(w is not None for w in want) and any(w is None for w in want), "the generator must cover both outcomes")

    def test_r3_a7_a_passed_session_that_is_no_number_is_no_session(self) -> None:
        # advisory A7 (second input): -Session ' ' with a record that opens `session=` + two spaces must never read
        log = ps_str(R3_MARK + R3_SUM + r3_record("27.430", "60.000", "1000", opening="playback_smoke.overlap_summary session=  ") + "\n")
        got = module_json(DV_RUNNER, f"(Get-DvLj92PrefetchAvg -LogText ({log}) -Session ' '), (Get-DvLj92PrefetchAvg -LogText ({log}) -Session '3x')")
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "no-measured-session")] * 2, got)

    def test_r3_a5_its_input_the_reader_refuses_a_max_no_record_can_carry(self) -> None:
        # adversary-2a050564.json A5, its input: avg 27.430 over 1000 decodes (sum at most 27430.5 ms) with max 60000.000; and a max below the avg (no record has one)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record("27.430", "60000.000", "1000") + "\n"), ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27.428", "1000") + "\n"),
                         ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27430.500", "1000") + "\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "lj92-max-above-the-sum-of-all-decodes"), (None, "lj92-max-below-avg"), (27.43, "")], got)

    def test_r3_a5_property_the_reader_refuses_exactly_what_a_fraction_oracle_refuses(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4: generated (avg, max, decodes) against fractions.Fraction, the bound helper's own rule (each printed value within 0.0005)
        rng = random.Random(20261218 + 5)
        half = Fraction(1, 2000)
        cases, want = [], []
        for _ in range(60):
            n = rng.choice([1, 2, 10, 1000, rng.randint(1, 999999999)])
            avg = Fraction(rng.randint(1, 120000), 1000)
            mx = rng.choice([avg, avg + Fraction(rng.randint(0, 5000000), 1000), avg - Fraction(rng.randint(1, 5), 1000) if avg > Fraction(5, 1000) else avg,
                             (avg + half) * n + Fraction(rng.randint(-2, 2), 1000)])
            mx = max(Fraction(0), min(mx, Fraction(999999999999, 1000)))
            mx = Fraction(math.floor(mx * 1000), 1000)
            # (r4, adversary-7474d496.json A4: printed as the app prints it, exactly three decimals; mx is a whole number of thousandths)
            mt = int(mx * 1000)
            a, m = f"{float(avg):.3f}", f"{mt // 1000}.{mt % 1000:03d}"
            cases.append(r3_record(a, m, str(n)))
            if mx < avg:   # (pass 6 A1: one formatter prints both, so any printed max below the printed avg is impossible, no tolerance)
                want.append((None, "lj92-max-below-avg"))
            elif n == 1 and mx != avg:   # (pass 7 A1: one decode's max IS its avg; the reader says so before the sum rule)
                want.append((None, "lj92-one-decode-max-is-not-its-avg"))
            elif mx - half > (avg + half) * n:
                want.append((None, "lj92-max-above-the-sum-of-all-decodes"))
            else:
                want.append((float(a), ""))
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + c + "\n") for c in cases])
        for c, g, w in zip(cases, got, want):
            with self.subTest(record=c):
                self.assertEqual((g["ms"], g["why"]), w, g)
        self.assertLessEqual({"", "lj92-max-below-avg", "lj92-max-above-the-sum-of-all-decodes"}, {w[1] for w in want}, "the generator must cover every outcome")

    def test_r3_p6_a1_its_input_a_printed_max_below_the_printed_avg_is_no_reading(self) -> None:
        # adversary-d1fb1bf8.json A1, its input: avg 27.430, max 27.429 over 2 decodes. The app prints both with the same 3-place formatter (MainWindow.cpp :38774-38775) and a mean
        # never exceeds its max, so a printed max below the printed avg cannot exist (the half-unit tolerance let it through: the ranges touch at 27.4295)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27.429", "2") + "\n"), ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27.430", "2") + "\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "lj92-max-below-avg"), (27.43, "")], got)
        self.assertEqual([g["why"] for g in bounds([("27.430", "27.429", "2", "1"), ("27.430", "27.430", "2", "1")])], ["lj92-max-below-avg", ""])

    def test_r3_p6_a2_its_input_a_claim_in_the_cut_location_or_a_quoted_value_still_counts(self) -> None:
        # adversary-d1fb1bf8.json A2, its three inputs: a conflicting `session=4` in text the body cut discards as a Qt location; a second claim whose `session=3` sits after a cut
        # ` (`; and one whose `session=3` follows an apostrophe (the quote mask hid its `=`). The claim count reads the RAW line, so each is ambiguous
        loc = " diagnostic=transform (pending) session=4 (C:/build/MainWindow.cpp:7)"
        cases = [R3_MARK + R3_SUM + R3_GOOD + loc + "\n",
                 R3_MARK + R3_SUM + R3_GOOD + "\nplayback_smoke.overlap_summary diagnostic=transform (pending) session=3 (C:/build/MainWindow.cpp:7)\n",
                 R3_MARK + R3_SUM + R3_GOOD + "\nplayback_smoke.overlap_summary diagnostic=O'Brien session=3\n"]
        got = lj92_avgs([ps_str(c) for c in cases])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-names-session-more-than-once"),
                                                              (None, "overlap-summary-record-repeated-for-the-measured-session"),
                                                              (None, "overlap-summary-record-repeated-for-the-measured-session")], got)
        # control: the genuine record with a real Qt location suffix still reads
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + " (C:/build/platform/qt/MainWindow.cpp:38788)\n")])
        self.assertEqual((got[0]["ms"], got[0]["why"]), (27.43, ""), got)

    def test_r3_p6_a3_its_input_every_spelling_that_is_not_provably_another_session_is_a_claim(self) -> None:
        # adversary-d1fb1bf8.json A3, its input: a second line (avg 45.680) whose session token is +3 or a full-width 3 (U+FF13) was not counted. Both now count (ConvertTo-DvSessionKey,
        # Test-DvRecordMentionsSession's inverted rule: only the app's own canonical record of ANOTHER session is skipped). 3x and 3.4 are not provably another session either, so they
        # count too (fail closed: DISTINGUISH, the r14 ruling); the control session=30 (and 04) is another session's record and leaves the genuine reading intact
        spell = ["+3", "\uff13", "3x", "3.4"]
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n" + r3_record("45.680", "60.000", "1000", opening=f"playback_smoke.overlap_summary session={s}") + "\n") for s in spell])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-repeated-for-the-measured-session")] * 4, got)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n" + r3_record("45.680", "60.000", "1000", opening=f"playback_smoke.overlap_summary session={s}") + "\n") for s in ("30", "4")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(27.43, "")] * 2, got)

    def test_r3_p6_a7_a_first_reading_with_an_unbounded_window_says_so(self) -> None:
        # adversary-d1fb1bf8.json advisory A7: the first reading of a cell (no reference) carried no-reference-leg-in-cell, hiding the unbounded window; the window reason comes first
        got = tag(LJ92_NORMAL, [], extra=" -Lj92Unbounded 'w'")
        self.assertEqual((got["hostSpeed"], got["reason"], got["refN"]), ("UNKNOWN", "lj92-play-window-unbounded: w", 0), got)

    def test_r3_p6_a5_a_dictionary_reference_with_collection_fields_is_skipped(self) -> None:
        # adversary-d1fb1bf8.json advisory A5, its input: cell=@('x'), lj92Ms=@(25), lowMs=@(), highMs=@() (a dictionary; and the same as object properties): no reference
        got = module_json(VENUE_CHAIN, "(Get-VenueHostSpeedTag -Cell x -Backend cpu -Lj92Ms ([decimal]39) -Reference @(@{cell=@('x');lj92Ms=@([decimal]25);lowMs=@();highMs=@()})), "
                                       "(Get-VenueHostSpeedTag -Cell x -Backend cpu -Lj92Ms ([decimal]39) -Reference @([pscustomobject]@{cell=@('x');lj92Ms=@([decimal]25);lowMs=@();highMs=@()}))")
        self.assertEqual([(g["hostSpeed"], g["refN"]) for g in got], [("UNKNOWN", 0), ("UNKNOWN", 0)], got)

    def test_r3_p7_a1_a2_its_inputs_one_decode_whose_max_is_not_its_avg_or_more_decoders_than_the_app_has_is_no_reading(self) -> None:
        # adversary-ba570653.json A1: one decode puts the same duration in sum and max (video_mlv.c:1987-1989), so 27.430 / max 27.431 / 1 decode cannot exist; A2: the app caps the
        # prefetch decoders at 4 (src/mlv/mlv_object.h:31 MLV_RAW_UINT16_PREFETCH_MAX_DECODERS), so decoders=5 cannot exist. The reader and the bound helper refuse both
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27.431", "1") + "\n"), ps_str(R3_MARK + R3_SUM + r3_record("27.430", "60.000", "1000", decoders="5") + "\n"),
                         ps_str(R3_MARK + R3_SUM + r3_record("27.430", "27.430", "1") + "\n"), ps_str(R3_MARK + R3_SUM + r3_record("27.430", "60.000", "1000", decoders="4") + "\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "lj92-one-decode-max-is-not-its-avg"), (None, "lj92-decoders-above-the-app-cap-of-4"), (27.43, ""), (27.43, "")], got)
        self.assertEqual([g["why"] for g in bounds([("27.430", "60.000", "1000", "5"), ("27.430", "60.000", "1000", "4")])], ["lj92-decoders-above-the-app-cap-of-4", ""])

    def test_r3_p7_a3_its_input_a_second_lj92_key_in_the_cut_tail_is_a_repeat(self) -> None:
        # adversary-ba570653.json A3, its input: `... diagnostic=transform (pending) RAW_PREFETCH_WORKER_LJ92_MS_AVG=45.680 (C:/build/MainWindow.cpp:7)`: the location cut hid the second
        # key from the counter; each of the four keys is counted on the RAW line too
        tail = " diagnostic=transform (pending) {k}=45.680 (C:/build/MainWindow.cpp:7)"
        keys = ["RAW_PREFETCH_WORKER_LJ92_MS_AVG", "raw_prefetch_worker_lj92_ms_max", "raw_prefetch_worker_decodes", "raw_prefetch_decoders"]
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + tail.format(k=k) + "\n") for k in keys])
        self.assertEqual([g["ms"] for g in got], [None] * 4, got)
        self.assertTrue(all(g["why"].endswith("-key-repeated") for g in got), got)

    def test_r3_p7_a8_its_input_a_session_id_the_app_never_emits_is_not_provably_another_session(self) -> None:
        # adversary-ba570653.json A8, its input: a second record `session=18446744073709551616` (past uint64, MainWindow.h:1518) or `session=0` (the app skips 0, MainWindow.cpp
        # :34498-34499) is no Play's own record, so it is a claim; so is a leading zero (the app prints the id plainly). Controls: 4, 30 and the uint64 maximum are other sessions
        claims = ["18446744073709551616", "0", "04", "+4"]
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n" + f"playback_smoke.overlap_summary session={s}" + "\n") for s in claims])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-repeated-for-the-measured-session")] * 4, got)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n" + f"playback_smoke.overlap_summary session={s}" + "\n") for s in ("4", "30", "18446744073709551615")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(27.43, "")] * 3, got)

    def test_r3_a8_a_dictionary_references_bounds_are_read_and_a_malformed_one_is_skipped(self) -> None:
        # advisory A8, its input: a hashtable reference with lowMs 20 / highMs 35 and a reading of 39 between the thresholds 26 and 45.5: UNKNOWN, never HOSTSLOW_PROVISIONAL;
        # a hashtable whose lowMs is 'bogus' is no reference
        got = module_json(VENUE_CHAIN, "(Get-VenueHostSpeedTag -Cell x -Backend cpu -Lj92Ms ([decimal]39) -Reference @(@{cell='x';lj92Ms=[decimal]25;lowMs=[decimal]20;highMs=[decimal]35})), "
                                       "(Get-VenueHostSpeedTag -Cell x -Backend cpu -Lj92Ms ([decimal]39) -Reference @(@{cell='x';lj92Ms=[decimal]27.43;lowMs='bogus'}))")
        self.assertEqual([(g["hostSpeed"], g["refN"]) for g in got], [("UNKNOWN", 1), ("UNKNOWN", 0)], got)


@requires_windows_pwsh
class HostSlowLj92CovariateR3RunnerTests(unittest.TestCase):
    """r3 through the lease batch (the fake leg of test_venue_lease_batch.py): A1 (no verdict from an unbounded window) and A4 (the reading's outcome is the child's STDOUT outcome)."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def test_r3_a1_its_input_the_end_tail_and_the_opening_edge_never_tag_a_leg(self) -> None:
        # adversary-2a050564.json A1, its input: reference 27.430 max=27.430 decodes=100 decoders=1; the end-tail leg 36.765 max=100.000 decodes=102 decoders=1 (tagged on 2a050564);
        # the opening-edge leg 36.100 max=36.100 decodes=100 decoders=1. Each reading is still carried (data), but no leg is HOSTSLOW_PROVISIONAL or NORMAL from the four numbers
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0",
                           FAKE_LEG_LJ92="27.430 max=27.430 decodes=100 decoders=1,36.765 max=100.000 decodes=102 decoders=1,36.100 max=36.100 decodes=100 decoders=1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["counted"], l["hostSpeed"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [(True, "UNKNOWN", 27.43, 0), (True, "UNKNOWN", 36.765, 1), (True, "UNKNOWN", 36.1, 2)], b["legs"])
        for l in b["legs"][1:]:
            self.assertTrue(l["hostSpeedReason"].startswith("lj92-play-window-unbounded: "), l)
        self.assertTrue(all(" hostSpeed=UNKNOWN " in l for l in self.leg_lines()), self.leg_lines())

    def test_r3_a4_its_input_a_reading_beside_an_invalid_stdout_outcome_is_no_reading_and_no_reference(self) -> None:
        # adversary-2a050564.json A4, its input: leg 2's STDOUT says DVE_OUTCOME=INVALID and prints 45.680, then DVE_OUTCOME=PASS on STDERR (the merged-stream selector picks PASS).
        # Its reading is no measurement (UNKNOWN, no value) and never joins the pool: leg 3 is judged against leg 1 alone
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_OUTCOMES="PASS,INVALID,PASS",
                           FAKE_LEG_STDERR_OUTCOME="none,PASS,none", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        got = [(l["hostSpeed"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(got, [("UNKNOWN", 27.43, 0), ("UNKNOWN", None, 0), ("UNKNOWN", 31.91, 1)], b["legs"])
        self.assertIn("stdout outcome", b["legs"][1]["hostSpeedReason"])

    def test_r3_p6_a4_its_input_a_claim_after_a_bare_cr_on_stdout_is_ambiguous(self) -> None:
        # adversary-d1fb1bf8.json A4, its input: leg 2's stdout carries `notice<CR>DVE_OUTCOME=INVALID` and `notice<CR>dve_lj92_prefetch_ms=45.680 ...` after its genuine lines.
        # Split on CRLF / CR / LF (the run-log rule), both are second claims: no reading, and the leg never joins the pool (leg 3 has leg 1 alone)
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},cr:{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(27.43, 0), (None, 0), (31.91, 1)], b["legs"])
        self.assertIn("more than one", b["legs"][1]["hostSpeedReason"])

    def test_r3_p7_a5_its_input_a_bare_marker_line_is_a_second_claim(self) -> None:
        # adversary-ba570653.json A5, its input: after the genuine lines, a bare `DVE_LJ92_PREFETCH_MS` (no `=`) and a bare `DVE_OUTCOME` line: each is a second claim (no reading)
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},bare:{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(27.43, 0), (None, 0), (31.91, 1)], b["legs"])

    def test_r3_a2_class_a_second_reading_line_in_another_spelling_is_ambiguous(self) -> None:
        # the batch sibling of A2: leg 2 prints its canonical line and then `dve_lj92_prefetch_ms=45.680 ...` (lower case): two claims, UNKNOWN, never the first one
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},lcdup:{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["hostSpeed"], l["lj92PrefetchMs"]) for l in b["legs"]], [("UNKNOWN", 27.43), ("UNKNOWN", None)], b["legs"])
        self.assertIn("more than one", b["legs"][1]["hostSpeedReason"])

    def test_r3_a4_control_a_stdout_pass_read_with_a_stderr_line_that_agrees_still_reads(self) -> None:
        # the control of the row above: STDOUT PASS and a second PASS on STDERR (the merged selector reads PASS too): the reading stands. (A STDERR line that DISAGREES sets the
        # pre-existing merged $outcome, and then the two outcomes differ: no reading, the fail-closed side; the merged selector itself is r1 advisory A7, pre-existing)
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_OUTCOMES="PASS,PASS",
                           FAKE_LEG_STDERR_OUTCOME="none,PASS", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [("PASS", 27.43, 0), ("PASS", 45.68, 1)], b["legs"])


# ---- BENCH-HOSTSLOW-LJ92-COVARIATE-1 r4 (adversary-7474d496.json A1-A4) ---------------------------------------------------------------------------------------------------------------
R4_TAIL = " diagnostic=transform (pending) session=4 (C:/build/MainWindow.cpp:7)"


def r4_batch_claims(stdout_lines_expr: str) -> list[int]:
    """The batch's OWN two claim statements (item 12, `$hsLines = ...` and `$hsOutcomes = ...`), cut verbatim from Invoke-VenueLeaseBatch.ps1 and run on a stdout line list."""
    src = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
    stmts = [l.strip() for l in src.splitlines() if l.strip().startswith(("$hsLines = ", "$hsOutcomes = "))]
    assert len(stmts) == 2, stmts
    return module_json(VENUE_CHAIN, f"$( $hsStdoutLines = @({stdout_lines_expr}); {stmts[0]}; {stmts[1]}; $hsLines.Count; $hsOutcomes.Count )")


@requires_windows_pwsh
class HostSlowLj92CovariateR4ModuleTests(unittest.TestCase):
    """r4: A1 (a measured session the app never emits), A2 (a second session word the body cut dropped, on the summary, conform, session-line and first-marker readers), A3 (the
    batch's claim boundary folded U+212A) and A4 (a value the app cannot print), each with its input verbatim and a property test against an exact oracle."""

    def test_r4_a1_its_input_a_measured_session_0_supplies_no_reading(self) -> None:
        # adversary-7474d496.json A1, its input verbatim: the measured session 0, derived from the log or passed as -Session '0'. MainWindow.cpp:34499 skips 0
        log = ps_str("playback_smoke.measured_session id=0\nplayback_smoke.summary session=0 presented_fps=16.100\nplayback_smoke.overlap_summary session=0 "
                     "raw_prefetch_worker_lj92_ms_avg=27.430 raw_prefetch_worker_lj92_ms_max=60.000 raw_prefetch_worker_decodes=1000 raw_prefetch_decoders=4\n")
        got = module_json(DV_RUNNER, f"(Get-DvLj92PrefetchAvg -LogText ({log})), (Get-DvLj92PrefetchAvg -LogText ({log}) -Session '0')")
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "measured-session-is-no-id-the-app-emits")] * 2, got)

    def test_r4_a1_property_a_measured_id_reads_iff_the_app_can_emit_it(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4: generated id texts against the exact oracle (Python int): an id reads iff it is the plain decimal text of an integer in [1, 2**64 - 1]
        rng = random.Random(20261218 + 41)
        ids = ["0", "00", "03", "1", "3", "18446744073709551615", "18446744073709551616", "99999999999999999999", "100000000000000000000", "+3"]
        for _ in range(30):
            ids.append(rng.choice(["", "", "0"]) + str(rng.choice([rng.randint(0, 9), rng.randint(10, 10 ** 9), rng.randint(2 ** 63, 2 ** 64 + 5), rng.randint(10 ** 19, 10 ** 20 - 1)])))
        logs = [ps_str(f"playback_smoke.measured_session id={s}\nplayback_smoke.summary session={s} presented_fps=16.100\n"
                       + r3_record("27.430", "60.000", "1000", opening=f"playback_smoke.overlap_summary session={s}") + "\n") for s in ids]
        got = module_json(DV_RUNNER, ", ".join(f"(Get-DvLj92PrefetchAvg -LogText ({l}) -Session {ps_str(s)})" for l, s in zip(logs, ids)))
        for s, g in zip(ids, got):
            emittable = s.isdigit() and str(int(s)) == s and 1 <= int(s) <= 2 ** 64 - 1
            with self.subTest(session=s):
                self.assertEqual(g["ms"], 27.43 if emittable else None, g)
        self.assertTrue(any(s.isdigit() and str(int(s)) == s and 1 <= int(s) < 2 ** 64 for s in ids) and "0" in ids, "the generator must cover both outcomes")

    def test_r4_a2_its_input_a_second_session_word_the_body_cut_dropped_refuses_the_record(self) -> None:
        # adversary-7474d496.json A2, its input verbatim: marker id=3, and the tail ` diagnostic=transform (pending) session=4 (C:/build/MainWindow.cpp:7)` on the summary, the conform and
        # the pace_summary record. The body cut starts at ` (pending)`, whose tail ends in a readable `:7)`, so the cut dropped `session=4` with no sentinel
        mark = "playback_smoke.measured_session id=3\n"
        last = "playback_smoke.summary session=3 presented_fps=99.000" + R4_TAIL + "\n"
        conform = "playback_smoke.conform session=3 clip_fps=24.000 playback_fps=23.976 conform_active=1" + R4_TAIL + "\n"
        pace = "playback_smoke.pace_summary session=3 pace_fps=24.000" + R4_TAIL + "\n"
        r = module_json(DV_RUNNER, f"(Get-DvSmokeSummaryFields -LogText {ps_str(mark + last)}).fields.Count, "
                                   f"(Get-DvPlaybackEvidence -Summary $null -EvidenceManifest $null -ResultJson $null -LogText {ps_str(mark + R3_SUM + conform)} -LogSha256 '' -ExpectedClipId 'x').conformActive, "
                                   f"(Get-DvSmokeSessionLineRead -LogText {ps_str(mark + R3_SUM + pace)} -Marker 'pace_summary').unreadable, "
                                   f"(Get-DvSmokeSessionLineFields -LogText {ps_str(mark + R3_SUM + pace)} -Marker 'pace_summary').Count")
        self.assertEqual(r, [0, None, True, 0], r)
        # controls: the same records with ONE readable Qt location, whose path names session, read as before (the r12 rule: the location is not the record's)
        loc = " (C:/session/MainWindow.cpp:7)"
        r = module_json(DV_RUNNER, f"(Get-DvSmokeSummaryFields -LogText {ps_str(mark + last.replace(R4_TAIL, loc))}).fields['presented_fps'], "
                                   f"(Get-DvPlaybackEvidence -Summary $null -EvidenceManifest $null -ResultJson $null -LogText {ps_str(mark + R3_SUM + conform.replace(R4_TAIL, loc))} -LogSha256 '' -ExpectedClipId 'x').conformActive, "
                                   f"(Get-DvSmokeSessionLineRead -LogText {ps_str(mark + R3_SUM + pace.replace(R4_TAIL, loc))} -Marker 'pace_summary').unreadable, "
                                   f"(Get-DvSmokeSessionLineFields -LogText {ps_str(mark + R3_SUM + pace.replace(R4_TAIL, loc))} -Marker 'pace_summary')['pace_fps']")
        self.assertEqual(r, ["99.000", 1, False, "24.000"], r)

    def test_r4_a2_siblings_the_first_marker_and_the_first_summary_count_the_dropped_tail_too(self) -> None:
        # the adversary's siblings DualVenueRunner.psm1:1217 and :1218 (the measured-session selector): a second `id=4` / `session=4` after an unquoted ` (` makes the session unreadable
        rest = "playback_smoke.summary session=4 reason=play-stop\n"
        firsts = ["playback_smoke.measured_session id=3 diagnostic=transform (pending) id=4 (C:/build/MainWindow.cpp:7)",
                  "playback_smoke.measured_session id=3 diagnostic=transform (pending) session=4 (C:/build/MainWindow.cpp:7)",
                  "playback_smoke.summary session=3" + R4_TAIL]
        got = module_json(DV_RUNNER, ", ".join(f"$(Get-DvSmokeSummaryFields -LogText {ps_str(f + chr(10) + rest)} | ForEach-Object {{ [pscustomobject]@{{ session = $_.session; unreadable = $_.sessionUnreadable }} }})" for f in firsts))
        self.assertEqual([(g["session"], g["unreadable"]) for g in got], [(None, True)] * 3, got)
        controls = ["playback_smoke.measured_session id=3 (C:/id/MainWindow.cpp:1)", "playback_smoke.summary session=3 (C:/session/MainWindow.cpp:1)",
                    "playback_smoke.measured_session id=3 (C:/id/x%1.cpp:%2)"]
        got = module_json(DV_RUNNER, ", ".join(f"$(Get-DvSmokeSummaryFields -LogText {ps_str(f + chr(10) + rest)} | ForEach-Object {{ [pscustomobject]@{{ session = $_.session; unreadable = $_.sessionUnreadable }} }})" for f in controls))
        self.assertEqual([(g["session"], g["unreadable"]) for g in got], [("3", False)] * 3, got)

    def test_r4_a3_its_input_a_kelvin_sign_after_the_key_is_a_second_claim_in_the_batch(self) -> None:
        # adversary-7474d496.json A3, its input verbatim: stdout DVE_OUTCOME=PASS and the genuine DVE_LJ92_PREFETCH_MS line, then `DVE_LJ92_PREFETCH_MS<U+212A>=45.680 ...` or (a separate
        # trial) `DVE_OUTCOME<U+212A>=INVALID`. The batch's own statements count each as a second claim (no reading); an ASCII longer key is no claim (control)
        k = "[char]0x212A"
        base = "'DVE_OUTCOME=PASS', 'DVE_LJ92_PREFETCH_MS=27.430 max=60.000 decodes=1000 decoders=4'"
        got = [r4_batch_claims(base + f", ('DVE_LJ92_PREFETCH_MS' + {k} + '=45.680 max=60.000 decodes=1000 decoders=4')"),
               r4_batch_claims(base + f", ('DVE_OUTCOME' + {k} + '=INVALID')"),
               r4_batch_claims(base + ", 'DVE_LJ92_PREFETCH_MSX=45.680', 'DVE_OUTCOMES=INVALID'")]
        self.assertEqual(got, [[2, 1], [1, 2], [1, 1]], got)

    def test_r4_a4_its_input_a_value_the_app_cannot_print_is_no_reading(self) -> None:
        # adversary-7474d496.json A4, its input verbatim: avg 27.430000001 (the app prints 3 decimals, MainWindow.cpp :38774-38775); and its siblings: max finer than 3 decimals, fewer
        # than 3, a leading zero, a leading-zero count. Controls: the app's own shapes read
        bad = [r3_record("27.430000001", "60.000", "1000", decoders="4"), r3_record("27.430", "60.0000", "1000"), r3_record("27.43", "60.000", "1000"),
               r3_record("027.430", "60.000", "1000"), r3_record("27.430", "60.000", "01000"), r3_record("27.430", "60.000", "1000", decoders="04")]
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + b + "\n") for b in bad])
        self.assertEqual([g["ms"] for g in got], [None] * len(bad), got)
        self.assertTrue(all(g["why"].endswith("-not-a-plain-number") for g in got), got)
        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record("0.500", "0.500", "2") + "\n"), ps_str(R3_MARK + R3_SUM + R3_GOOD + "\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(0.5, ""), (27.43, "")], got)
        # the bound helper (VenueChain.psm1 :3055 sibling) refuses a value finer than 3 decimals too
        self.assertEqual([g["why"] for g in bounds([("27.430000001", "60.000", "1000", "4"), ("27.430", "60.000000001", "1000", "4"), ("27.430", "60.000", "1000", "4")])],
                         ["lj92-bound-input-unreadable", "lj92-bound-input-unreadable", ""])

    def test_r4_a4_property_a_value_reads_iff_it_is_the_apps_own_three_place_text_of_itself(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a number-conversion defect): generated value texts against the exact oracle (fractions.Fraction): a text reads iff it equals the
        # QString 'f',3 text of its own exact value -- whole thousandths, three decimals, no leading zero but a lone 0
        rng = random.Random(20261218 + 44)
        texts = []
        for _ in range(60):
            whole = rng.choice(["0", str(rng.randint(1, 999)), str(rng.randint(1000, 999999999)), "0" + str(rng.randint(1, 99))])
            frac = "".join(rng.choice("0123456789") for _ in range(rng.choice([0, 1, 2, 3, 3, 3, 4, 9])))
            texts.append(whole + ("." + frac if frac or rng.random() < 0.2 else ""))

        def printable(t: str) -> bool:
            try:
                v = Fraction(t)
            except (ValueError, ZeroDivisionError):
                return False
            if v <= 0 or (v * 1000).denominator != 1:
                return False
            th = int(v * 1000)
            return t == f"{th // 1000}.{th % 1000:03d}"

        got = lj92_avgs([ps_str(R3_MARK + R3_SUM + r3_record(t, t, "1000") + "\n") for t in texts])
        for t, g in zip(texts, got):
            with self.subTest(text=t):
                self.assertEqual(g["ms"] is not None, printable(t), g)
                if printable(t):
                    self.assertEqual(Fraction(str(g["ms"])), Fraction(t), g)
        self.assertTrue(any(printable(t) for t in texts) and not all(printable(t) for t in texts), "the generator must cover both outcomes")


@requires_windows_pwsh
class HostSlowLj92CovariateR4Pass9Tests(unittest.TestCase):
    """r4 pass 9 (adversary-2ff6327f.json A1, A2): which record tail is a Qt location is decided by the writer's grammar (LogLineField.h locationSuffix, ` (<__FILE__>:<line>)`)."""

    @staticmethod
    def readers(log_tail: str) -> list:
        """(summary session, summary presented_fps, conformActive, pace unreadable, overlap ms) with `log_tail` appended to the marker, summary, conform, pace and overlap records."""
        mark = "playback_smoke.measured_session id=3\n"
        last = "playback_smoke.summary session=3 presented_fps=99.000" + log_tail + "\n"
        conform = "playback_smoke.conform session=3 clip_fps=24.000 playback_fps=23.976 conform_active=1" + log_tail + "\n"
        pace = "playback_smoke.pace_summary session=3 pace_fps=24.000" + log_tail + "\n"
        return module_json(DV_RUNNER, f"(Get-DvSmokeSummaryFields -LogText {ps_str(mark + last)}).fields['presented_fps'], "
                                      f"(Get-DvPlaybackEvidence -Summary $null -EvidenceManifest $null -ResultJson $null -LogText {ps_str(mark + R3_SUM + conform)} -LogSha256 '' -ExpectedClipId 'x').conformActive, "
                                      f"(Get-DvSmokeSessionLineRead -LogText {ps_str(mark + R3_SUM + pace)} -Marker 'pace_summary').unreadable, "
                                      f"(Get-DvLj92PrefetchAvg -LogText {ps_str(R3_MARK + R3_SUM + R3_GOOD + log_tail + chr(10))}).ms")

    def test_r4_p9_a1_its_input_a_genuine_location_with_a_nested_parenthesis_names_no_identity_word(self) -> None:
        # adversary-2ff6327f.json A1, its input verbatim: the first marker's location `(C:/!build (id)/MainWindow.cpp:12403)` (a legal Windows path) made `id` ambiguous; the base selected 3
        log = "playback_smoke.measured_session id=3 (C:/!build (id)/MainWindow.cpp:12403)\nplayback_smoke.summary session=3 presented_fps=19.400"
        got = module_json(DV_RUNNER, f"$(Get-DvSmokeSummaryFields -LogText {ps_str(log)} | ForEach-Object {{ [pscustomobject]@{{ s = $_.session; u = $_.sessionUnreadable; f = $_.fields['presented_fps'] }} }})")[0]
        self.assertEqual((got["s"], got["u"], got["f"]), ("3", False, "19.400"), got)
        # its siblings: the summary, conform, session-line and overlap readers with such a location (its path naming session) read as they do with none
        self.assertEqual(self.readers(" (C:/!build (session)/MainWindow.cpp:12403)"), ["99.000", 1, False, 27.43])

    def test_r4_p9_a2_its_input_a_tail_with_a_character_no_path_holds_is_no_location(self) -> None:
        # adversary-2ff6327f.json A2, its input verbatim: ` diagnostic=transform (pending) session=4|x:7)` (a `|`, illegal in a Windows path): no location, so `session=4` is a second word
        self.assertEqual(self.readers(" diagnostic=transform (pending) session=4|x:7)"), [None, None, True, None])

    def test_r4_p9_property_a_tail_names_no_word_iff_it_is_the_writers_location(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): generated tails against the generator's own construction. A GENUINE tail is ` (<path>:<line>)` with a path the writer can
        # produce (optional drive, legal characters, nested parentheses and a `session` directory allowed, a source extension); a CORRUPT tail is the same with one defect (an illegal
        # character, a second colon, a non-source extension, no line number) and `session=4` in it. A genuine tail reads; a corrupt one is refused by every reader
        rng = random.Random(20261218 + 9)
        tails, want = [], []
        for i in range(24):
            parts = [rng.choice(["build", "!build (id)", "session", "a b", "x(y)", "lane-1", "session=4"]) for _ in range(rng.randint(1, 3))]
            path = rng.choice(["C:/", "D:\\", "", "../"]) + "/".join(parts) + "/" + rng.choice(["MainWindow", "moc_x", "LogLineField"]) + rng.choice([".cpp", ".h", ".c", ".CPP"])
            line = str(rng.randint(1, 50000))
            if i % 2 == 0:
                tails.append(f" ({path}:{line})")
                # (r5 fix 1, adversary-a88bc688.json A2: a path holds no `=`, so a `session=4` directory is counted whole: refused, never hidden)
                want.append(["99.000", 1, False, 27.43] if "=" not in path else [None, None, True, None])
            else:
                defect = rng.choice(["|", "?", "*", "<", ":", "ext", "noline"])
                bad = path + " session=4"
                if defect in "|?*<:":
                    bad = bad.replace("/", "/" + defect, 1) if "/" in bad else defect + bad
                tail = f" (pending) {bad}" + {"ext": ".txt", "noline": ""}.get(defect, ".cpp") + ("" if defect == "noline" else f":{line}") + ")"
                tails.append(tail)
                want.append([None, None, True, None])
        for t, w in zip(tails, want):
            with self.subTest(tail=t):
                self.assertEqual(self.readers(t), w)


@requires_windows_pwsh
class HostSlowLj92CovariateR4Pass10Tests(unittest.TestCase):
    """r4 pass 10 (adversary-9208e2fc.json A1-A3): the location's line is the writer's int, its path may carry the `\\\\?\\` prefix (r5 fix 1: and any parenthesis, but no `=`), and an overlap
    record whose body cut dropped anything but a genuine location is unreadable whole."""

    readers = staticmethod(HostSlowLj92CovariateR4Pass9Tests.readers)
    GOOD4 = ("playback_smoke.overlap_summary session=3 raw_prefetch_worker_lj92_ms_avg=27.430 raw_prefetch_worker_lj92_ms_max=60.000 raw_prefetch_worker_decodes=1000 "
             "raw_prefetch_decoders=4")

    def test_r4_p10_a1_its_input_a_line_past_the_writers_int_or_an_unbalanced_path_is_no_location(self) -> None:
        # adversary-9208e2fc.json A1, its input verbatim (`:2147483648`, past QMessageLogContext::line's int), and its class: the same tail with an in-range line (r5 fix 1,
        # adversary-a88bc688.json A2: refused for its `=`, a path holds none; the parenthesis `pending)` closes is legal in a path)
        logs = [R3_MARK + R3_SUM + self.GOOD4 + " diagnostic=transform (pending) session=4/MainWindow.cpp:2147483648)\n",
                R3_MARK + R3_SUM + self.GOOD4 + " diagnostic=transform (pending) session=4/MainWindow.cpp:7)\n"]
        got = lj92_avgs([ps_str(l) for l in logs])
        self.assertEqual([g["ms"] for g in got], [None, None], got)
        self.assertEqual(self.readers(" diagnostic=transform (pending) session=4/MainWindow.cpp:7)"), [None, None, True, None])
        # control: the writer's largest line number on a genuine path reads
        self.assertEqual(self.readers(" (C:/build/MainWindow.cpp:2147483647)"), ["99.000", 1, False, 27.43])

    def test_r4_p10_a2_its_input_an_extended_length_path_is_a_genuine_location(self) -> None:
        # adversary-9208e2fc.json A2, its input verbatim: `(\\?\C:\!build (id)\MainWindow.cpp:12403)` on the first marker, and `(\\?\C:\!build (session)\MainWindow.cpp:38788)` on the
        # session-bearing records: each reads as it does with no location
        log = "playback_smoke.measured_session id=3 (\\\\?\\C:\\!build (id)\\MainWindow.cpp:12403)\nplayback_smoke.summary session=3 presented_fps=19.400"
        got = module_json(DV_RUNNER, f"$(Get-DvSmokeSummaryFields -LogText {ps_str(log)} | ForEach-Object {{ [pscustomobject]@{{ s = $_.session; u = $_.sessionUnreadable }} }})")[0]
        self.assertEqual((got["s"], got["u"]), ("3", False), got)
        self.assertEqual(self.readers(" (\\\\?\\C:\\!build (session)\\MainWindow.cpp:38788)"), ["99.000", 1, False, 27.43])

    def test_r4_p10_a3_its_input_a_cut_inside_a_quoted_value_makes_the_overlap_record_unreadable(self) -> None:
        # adversary-9208e2fc.json A3, its input verbatim: the cut starts inside `diagnostic="prefix (pending) other=1"`, dropping the quoted span (and its masked `=`) with no sentinel
        log = R3_MARK + R3_SUM + self.GOOD4 + ' diagnostic="prefix (pending) other=1" (C:/build/MainWindow.cpp:7)\n'
        got = lj92_avgs([ps_str(log), ps_str(R3_MARK + R3_SUM + self.GOOD4 + " (C:/build/MainWindow.cpp:7)\n")])
        self.assertEqual([(g["ms"], g["why"]) for g in got], [(None, "overlap-summary-record-unreadable"), (27.43, "")], got)

    def test_r4_p10_property_a_tail_is_a_location_iff_its_line_is_the_writers(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): generated line numbers around the int bound and generated parenthesis shapes, against the exact oracle (Python int): a tail
        # ` (<path>/session/MainWindow.cpp:<line>)` is a location (its session word is the path's, so every reader reads) iff 0 <= line <= 2**31 - 1, whatever parentheses the path holds
        # (r5 fix 1, adversary-a88bc688.json A2: the r4 balance fact refused legal paths and is gone; the `session=4` directory this row used is now an `=`, counted whole: the
        # R5Fix1 property covers that); otherwise `session` is a second word and every reader refuses
        rng = random.Random(20261218 + 10)
        cases = []
        for _ in range(16):
            line = rng.choice([0, 7, 2 ** 31 - 1, 2 ** 31, 2 ** 31 + rng.randint(1, 10 ** 6), rng.randint(1, 10 ** 5), 9999999999])
            parens = rng.choice(["", "(a)", "(a) (b)", "x)", "(a", ")(", "((a))", "a)(b"])
            cases.append((line, parens))

        def genuine(line: int, parens: str) -> bool:
            return 0 <= line <= 2 ** 31 - 1

        for line, parens in cases:
            tail = f" (C:/b {parens}/session/MainWindow.cpp:{line})"
            with self.subTest(tail=tail):
                self.assertEqual(self.readers(tail), ["99.000", 1, False, 27.43] if genuine(line, parens) else [None, None, True, None])
        self.assertTrue(any(genuine(*c) for c in cases) and not all(genuine(*c) for c in cases), "the generator must cover both outcomes")


@requires_windows_pwsh
class HostSlowLj92CovariateR4RunnerTests(unittest.TestCase):
    """r4 A4 through the lease batch: a leg line whose avg the app cannot print is no reading and never joins the reference pool."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def test_r4_a4_its_input_a_finer_than_printed_avg_on_a_counted_row_never_joins_the_pool(self) -> None:
        # adversary-7474d496.json A4, its batch input: DVE_OUTCOME=PASS plus DVE_LJ92_PREFETCH_MS=27.430000001 max=60.000 decodes=1000 decoders=4 on a counted row
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},27.430000001,{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, 27.43, 0), (True, None, 0), (True, 31.91, 1)], b["legs"])
        self.assertIn("no plain positive decimal", b["legs"][1]["hostSpeedReason"])


@requires_windows_pwsh
class HostSlowLj92CovariateR3StrictModeLegTests(tde.RunnerHarness, unittest.TestCase):
    """r3 A3: the real leg under Set-StrictMode -Version Latest, through test_dual_venue_evidence.py's offline harness, on a terminal that reaches Complete-Receipt before the evidence phase."""

    def setUp(self) -> None:
        self.make_harness()

    def test_r3_a3_its_input_a_retracted_terminal_under_strict_mode_publishes_its_receipt_and_exits_0(self) -> None:
        # adversary-2a050564.json A3, its input: mainMode='retracted' (the um-run stub throws RETRACTED), the leg run with & under Set-StrictMode -Version Latest. On 2a050564 the read
        # of the never-assigned $script:lj92Reading in Complete-Receipt threw VariableIsUndefined after the receipt write: no DVE_RECEIPT_PATH, no hash, no exit 0
        strict = self.tmp / "strict-dv"
        strict.mkdir()
        (strict / "Invoke-VenueLeg.ps1").write_text(f"Set-StrictMode -Version Latest\n& '{(tvtg.DV / 'Invoke-VenueLeg.ps1')}' @args\nexit $LASTEXITCODE\n", encoding="utf-8")
        proc, receipt, _ = self.run_leg("ultra-magnus", self.write_spec(), main_mode="retracted", dv=strict)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("DVE_OUTCOME=RETRACTED", proc.stdout, proc.stdout + proc.stderr)
        self.assertIn("DVE_LJ92_PREFETCH_MS=UNKNOWN", proc.stdout, proc.stdout + proc.stderr)
        self.assertRegex(proc.stdout, r"(?m)^DVE_RECEIPT_PATH=\S", proc.stdout + proc.stderr)
        self.assertRegex(proc.stdout, r"(?m)^DVE_RECEIPT_SHA256=[0-9A-Fa-f]{64}", proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "RETRACTED", receipt)


# BENCH-HOSTSLOW-LJ92-COVARIATE-1 r5 (adversary-2ff6327f.json pass9-A3, introduced major): a -LegScript that forwards a genuine counted leg's receipt path and sha with a forged stdout
# DVE_LJ92_PREFETCH_MS was pooled. The leg now writes the value into its receipt (lj92Prefetch, the bytes DVE_RECEIPT_SHA256 hashes); Get-VenueLegHostLoad -WithReceiptLj92 hands it back
# (receiptLj92) from the receipt bytes it already verifies, and the batch reads a stdout value only when it is that member, ordinal-equal.
R5_LINE = "27.430 max=60.000 decodes=1000 decoders=4"
R5_QUIET_RESULT = ('{"schema":"mlvapp-gui-smoke-result.v2","hostLoad":{"before":{"collected":true},"after":{"collected":true},"state":"quiet","provisional":false,"reason":"quiet"}}')


# r5 fix 1 (adversary-a88bc688.json A1): the identity a receipt was written for (legId, subject.legSpecSha256 / buildManifestSha256 / backend, venue.declared), and the batch's planned one
# r6 (adversary-e658ad7c.json A2): and the job id the invocation printed (the receipt's jobId member), so a genuine receipt of another invocation of the same cell binds nothing
R5_JOB = "dve-hs-cell-bachelor-cpu-20261219000000-lb0123456789ab"
R5_IDENT = {"legId": "hs-cell", "legSpecSha256": "ab" * 32, "buildManifestSha256": "cd" * 32, "backend": "cpu", "venue": "bachelor", "jobId": R5_JOB,
            "outcome": "PASS"}  # r7 pass 2 (adversary-acdca376.json A3): the caller names the outcome the leg printed
# r7 (adversary-117c2e92.json A4): and the receipt's own outcome, a measured PASS (the only receipts Invoke-VenueLeg writes a number in are PASS or FAIL ones)
R5_IDENT_JSON = ('"outcome":"PASS","legId":"hs-cell","subject":{"legSpecSha256":"' + "ab" * 32 + '","buildManifestSha256":"' + "cd" * 32 + '","backend":"cpu"},"venue":{"declared":"bachelor"},"jobId":"' + R5_JOB + '"')
R5_SUBJECT_PS = "@{ " + "; ".join(f"{k} = '{v}'" for k, v in R5_IDENT.items()) + " }"


def r5_receipt(base: Path, members: str, *, result: bool = True, ident: str = R5_IDENT_JSON) -> tuple[Path, str]:
    """A receipt at <base>\\receipts\\CARD-1\\leg\\venue\\<id>.json binding a quiet result.json at <base>\\evidence\\<id>; `members` is raw JSON text put before evidence (after the identity
    members `ident`, R5_IDENT's by default). Returns (path, sha256 HEX)."""
    members = ",".join(m for m in (ident, members) if m)
    import hashlib
    import uuid
    rid = str(uuid.uuid4())
    rdir = base / "receipts" / "CARD-1" / "leg" / "venue"
    rdir.mkdir(parents=True, exist_ok=True)
    edir = base / "evidence" / rid
    edir.mkdir(parents=True, exist_ok=True)
    res = R5_QUIET_RESULT.encode("utf-8")
    if result:
        (edir / "result.json").write_bytes(res)
    body = '{"receiptId":"' + rid + '",' + (members + "," if members else "") + '"evidence":{"resultJsonSha256":"' + hashlib.sha256(res).hexdigest() + '"}}'
    p = rdir / f"{rid}.json"
    p.write_bytes(body.encode("utf-8"))
    return p, hashlib.sha256(body.encode("utf-8")).hexdigest().upper()


@requires_windows_pwsh
class HostSlowLj92CovariateR5ModuleTests(unittest.TestCase):
    """r5 pass9-A3: the receipt-bound reading Get-VenueLegHostLoad -WithReceiptLj92 returns."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)

    def tearDown(self) -> None:
        self._td.cleanup()

    def readings(self, calls: list[tuple[Path, str, str]]) -> list[dict]:
        # (r5 fix 1: a bare `-WithReceiptLj92` is given the planned identity R5_IDENT, as the batch gives it the leg's)
        body = ", ".join(f"(Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 {ps_str(sha)} "
                         f"{extra + ' -ReceiptLj92Subject ' + R5_SUBJECT_PS if extra == '-WithReceiptLj92' else extra})" for p, sha, extra in calls)
        return module_json(VENUE_CHAIN, body)

    def test_r5_pass9_a3_only_a_plain_string_member_of_the_verified_receipt_bytes_is_the_reading(self) -> None:
        good, good_sha = r5_receipt(self.tmp / "a", '"lj92Prefetch":"' + R5_LINE + '"')
        case, case_sha = r5_receipt(self.tmp / "b", '"LJ92PREFETCH":"' + R5_LINE + '"')        # a case variant is no member of that name
        num, num_sha = r5_receipt(self.tmp / "c", '"lj92Prefetch":27.43')                        # no plain string
        arr, arr_sha = r5_receipt(self.tmp / "d", '"lj92Prefetch":["' + R5_LINE + '"]')        # no plain string
        none, none_sha = r5_receipt(self.tmp / "e", "")                                          # absent
        nores, nores_sha = r5_receipt(self.tmp / "f", '"lj92Prefetch":"' + R5_LINE + '"', result=False)   # verified receipt, no result.json: unknown standing, still its bound value
        got = self.readings([(good, good_sha, "-WithReceiptLj92"), (good, "0" * 64, "-WithReceiptLj92"), (good, "", "-WithReceiptLj92"), (case, case_sha, "-WithReceiptLj92"),
                             (num, num_sha, "-WithReceiptLj92"), (arr, arr_sha, "-WithReceiptLj92"), (none, none_sha, "-WithReceiptLj92"), (nores, nores_sha, "-WithReceiptLj92"),
                             (good, good_sha, "")])
        self.assertEqual([(g["state"], g.get("receiptLj92")) for g in got],
                         [("quiet", R5_LINE), ("unknown", None), ("unknown", None), ("quiet", None), ("quiet", None), ("quiet", None), ("quiet", None), ("unknown", R5_LINE),
                          ("quiet", None)], got)
        self.assertNotIn("receiptLj92", got[-1], "a caller that does not ask gets the standing's old shape")

    def test_r5_timing_sweep_a_reading_is_never_handed_on_past_the_absolute_end(self) -> None:
        # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1: the reading rides on the host-load read's own budget and the batch's Limit-VenueHostLoadToDeadline (no new wait). A fake wall clock
        # (VenueTestUtcNowScript) advances `step` seconds on every read; the deadline sweeps 0..5 s in 0.25 s steps against steps of 0.05, 0.25 and 1.0 s (63 points). Invariant at every
        # point: after the batch's guard the reading is there exactly when the standing is the quiet one, and only when the guard's own clock read was before the end.
        p, sha = r5_receipt(self.tmp / "s", '"lj92Prefetch":"' + R5_LINE + '"')
        body = ("$vc = Get-Module VenueChain; $t0 = [DateTime]::new(2030, 1, 1, 0, 0, 0, [DateTimeKind]::Utc); "
                "foreach ($step in @('0.05', '0.25', '1.0')) { foreach ($i in 0..20) { $d = [decimal]$i * [decimal]'0.25'; "
                "& $vc { param($s, $t) $script:r5n = 0; $script:r5s = [double]$s; $script:r5t = $t; $script:VenueTestUtcNowScript = { $script:r5n++; $script:r5t.AddSeconds($script:r5n * $script:r5s) } } $step $t0; "
                "$end = $t0.AddSeconds([double]$d); "
                f"$h = Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {R5_SUBJECT_PS} -ReadTimeoutSec 20.0 -CallDeadlineUtc $end; "
                "$h = Limit-VenueHostLoadToDeadline -Standing $h -DeadlineUtc $end; $n = & $vc { $script:r5n }; & $vc { $script:VenueTestUtcNowScript = $null }; "
                "[pscustomobject]@{ step = $step; d = $d.ToString([Globalization.CultureInfo]::InvariantCulture); n = $n; state = [string]$h.state; "
                "lj = $(if ($h.PSObject.Properties['receiptLj92']) { $h.receiptLj92 } else { $null }) } } }")
        got = module_json(VENUE_CHAIN, body)
        self.assertEqual(len(got), 63)
        for g in got:
            self.assertEqual(g["lj"] is not None, g["state"] == "quiet", g)
            if g["lj"] is not None:
                self.assertEqual(g["lj"], R5_LINE, g)
                self.assertGreater(Fraction(str(g["d"])) - g["n"] * Fraction(str(g["step"])), 0, g)   # the guard's last clock read (the n-th) was before the end
        self.assertTrue(any(g["lj"] is not None for g in got) and any(g["lj"] is None for g in got), "the sweep must cover both sides of the bound")


@requires_windows_pwsh
class HostSlowLj92CovariateR5Fix1Tests(unittest.TestCase):
    """r5 fix 1 (adversary-a88bc688.json A1, A2): the receipt-bound reading is THIS leg's (its planned identity), and a Qt location path may hold any legal parenthesis but no `=`."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)

    def tearDown(self) -> None:
        self._td.cleanup()

    def test_r5_fix1_a1_a_receipt_written_for_another_identity_binds_no_reading(self) -> None:
        # adversary-a88bc688.json A1: a genuine receipt replayed for a leg of another planned cell. Each identity member mismatched, absent or no plain string reads no value; a hex member
        # in the other letter case is the same digest; a caller that names no identity gets none
        good = R5_IDENT_JSON
        cases = [("match", good, True), ("hex in upper case", good.replace("ab" * 32, "AB" * 32).replace("cd" * 32, "CD" * 32), True),
                 ("legId", good.replace('"legId":"hs-cell"', '"legId":"hs-other"'), False), ("legId case", good.replace('"legId":"hs-cell"', '"legId":"HS-CELL"'), False),
                 ("spec sha", good.replace("ab" * 32, "ef" * 32), False), ("build", good.replace("cd" * 32, "00" * 32), False),
                 ("backend", good.replace('"backend":"cpu"', '"backend":"cuda"'), False), ("venue", good.replace('"declared":"bachelor"', '"declared":"ultra-magnus"'), False),
                 ("no subject", '"legId":"hs-cell","venue":{"declared":"bachelor"}', False), ("no venue", good.replace(',"venue":{"declared":"bachelor"}', ""), False),
                 ("legId not a string", good.replace('"legId":"hs-cell"', '"legId":["hs-cell"]'), False), ("backend null", good.replace('"backend":"cpu"', '"backend":null'), False)]
        calls = []
        for i, (_, ident, _) in enumerate(cases):
            p, sha = r5_receipt(self.tmp / f"i{i}", '"lj92Prefetch":"' + R5_LINE + '"', ident=ident)
            calls.append(f"(Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {R5_SUBJECT_PS}).receiptLj92")
        p, sha = r5_receipt(self.tmp / "nosubj", '"lj92Prefetch":"' + R5_LINE + '"')
        calls.append(f"(Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92).receiptLj92")
        got = module_json(VENUE_CHAIN, ", ".join(f"[pscustomobject]@{{ v = {c} }}" for c in calls))
        self.assertEqual([g["v"] for g in got], [R5_LINE if ok else None for _, _, ok in cases] + [None], list(zip([c[0] for c in cases] + ["no subject given"], got)))

    def test_r5_fix2_a6_an_identity_value_that_is_no_plain_string_names_no_identity(self) -> None:
        # adversary-e658ad7c.json advisory A6, its input: the expected subject with legId @('hs-cell'): a one-element array unwrapped to a string and matched. RED on e658ad7c
        p, sha = r5_receipt(self.tmp / "a6", '"lj92Prefetch":"' + R5_LINE + '"')
        subj = R5_SUBJECT_PS.replace("legId = 'hs-cell'", "legId = @('hs-cell')")
        got = module_json(VENUE_CHAIN, f"[pscustomobject]@{{ v = (Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {subj}).receiptLj92 }}, "
                                    f"[pscustomobject]@{{ v = (Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {R5_SUBJECT_PS}).receiptLj92 }}")
        self.assertEqual([g["v"] for g in got], [None, R5_LINE], got)

    def test_r5_fix2_a4_timing_sweep_an_answer_past_the_read_budget_carries_no_reading(self) -> None:
        # adversary-e658ad7c.json A4, its input: a verified receipt binding 27.430, NO result.json, and a stall after the missing-file answer (VenueTestPostBytesDelayMs) past the shared read
        # budget (-ReadTimeoutSec): the unknown answer still carried the reading. TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1: the stall sweeps 0..2000 ms in 250 ms steps against a 1.0 s budget
        # (9 points): at or under 250 ms the answer is inside the budget and carries the bound value; from 1250 ms it is past the budget and carries none. RED on e658ad7c (every point carried it)
        p, sha = r5_receipt(self.tmp / "a4", '"lj92Prefetch":"' + R5_LINE + '"', result=False)
        body = ("$vc = Get-Module VenueChain; foreach ($ms in 0, 250, 500, 750, 1000, 1250, 1500, 1750, 2000) { & $vc { param($d) $script:VenueTestPostBytesDelayMs = $d } $ms; "
                f"$h = Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {R5_SUBJECT_PS} -ReadTimeoutSec 1.0; "
                "& $vc { $script:VenueTestPostBytesDelayMs = 0 }; [pscustomobject]@{ ms = $ms; state = [string]$h.state; lj = $h.receiptLj92 } }")
        got = module_json(VENUE_CHAIN, body)
        self.assertEqual(len(got), 9)
        for g in got:
            self.assertEqual(g["state"], "unknown", g)
            if g["ms"] <= 250:
                self.assertEqual(g["lj"], R5_LINE, g)
            if g["ms"] >= 1250:
                self.assertIsNone(g["lj"], g)

    def test_r5_fix1_a2_its_input_a_location_path_with_an_unclosed_parenthesis_names_no_identity_word(self) -> None:
        # adversary-a88bc688.json A2, its inputs verbatim: `(C:/build (id/platform/qt/MainWindow.cpp:7)` on the first marker, `(C:/build (session/...)` on the summary, conform and pace
        # records and `(C:/build (trial/...)` on the overlap record: each is a legal Windows path the writer emits verbatim (LogLineField.h:89), so each reads as with no location.
        # RED on a88bc688: the r4 balance rule counted the path (session=null / unreadable, fields empty, conformActive null, overlap unreadable)
        log = "playback_smoke.measured_session id=3 (C:/build (id/platform/qt/MainWindow.cpp:7)\nplayback_smoke.summary session=3 presented_fps=19.400"
        got = module_json(DV_RUNNER, f"$(Get-DvSmokeSummaryFields -LogText {ps_str(log)} | ForEach-Object {{ [pscustomobject]@{{ s = $_.session; u = $_.sessionUnreadable; f = $_.fields['presented_fps'] }} }})")[0]
        self.assertEqual((got["s"], got["u"], got["f"]), ("3", False, "19.400"), got)
        self.assertEqual(HostSlowLj92CovariateR4Pass9Tests.readers(" (C:/build (session/platform/qt/MainWindow.cpp:7)"), ["99.000", 1, False, 27.43])
        self.assertEqual(lj92_avgs([ps_str(R3_MARK + R3_SUM + R3_GOOD + " (C:/build (trial/platform/qt/MainWindow.cpp:7)\n")])[0]["ms"], 27.43)
        # and a path whose parenthesis closes first (`C:/build x)/...`, the #726 ruling's other shape) is a location too
        self.assertEqual(HostSlowLj92CovariateR4Pass9Tests.readers(" (C:/build x)/session/M.cpp:1)"), ["99.000", 1, False, 27.43])

    def test_r5_fix1_a2_class_a_location_shaped_tail_holding_an_equals_sign_is_counted(self) -> None:
        # the class the r4 balance rule stood for (adversary-9208e2fc.json A1): an unquoted body ` (` followed by `session=4/MainWindow.cpp:7)` is a legal path too, so a location is told
        # from body text by the one thing a field needs and a source path the app builds from never holds: `=`. Such a tail is counted whole (`session=4` is a second word: refused)
        for tail in (" diagnostic=transform (pending) session=4/MainWindow.cpp:7)", " diagnostic=transform (pending session=4/MainWindow.cpp:7)",
                     " (C:/b=1/session/MainWindow.cpp:7)", " (C:/b (x/session=4/MainWindow.cpp:7)"):
            with self.subTest(tail=tail):
                self.assertEqual(HostSlowLj92CovariateR4Pass9Tests.readers(tail), [None, None, True, None])

    def test_r5_fix1_a2_property_a_tail_is_a_location_iff_the_writers_grammar_holds_parentheses_free(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): generated paths (unclosed, early-closed, nested and balanced parentheses, a bare `session` directory, an `=`-bearing directory,
        # drive / relative / extended-length roots) and line numbers around the int bound, against the exact oracle (Python int and a character scan): ` (<path>:<line>)` is a location
        # (every reader reads, the path's `session` is no word) iff the path holds no `=` and no `<>"|?*`, no colon but the drive's, ends in a source extension, and 0 <= line <= 2**31 - 1
        rng = random.Random(20261219 + 5)
        cases = []
        for _ in range(28):
            parts = [rng.choice(["build", "(id", "x)", "a (b", "(c)", ")(", "session", "lane-1", "s=4", "session=4", "q|r"]) for _ in range(rng.randint(1, 3))]
            root = rng.choice(["C:/", "D:\\", "", "../", "\\\\?\\C:\\"])
            line = rng.choice([0, 7, 2 ** 31 - 1, 2 ** 31, rng.randint(1, 10 ** 5)])
            cases.append((root + "/".join(parts) + "/session/MainWindow." + rng.choice(["cpp", "h", "txt"]), line))

        def genuine(path: str, line: int) -> bool:
            body = path[len("\\\\?\\"):] if path.startswith("\\\\?\\") else path
            body = body[2:] if len(body) > 1 and body[1] == ":" and body[0].isalpha() else body
            return (0 <= line <= 2 ** 31 - 1 and not any(c in body for c in '<>"|?*:=') and path.lower().rsplit(".", 1)[-1] in ("cpp", "h"))

        for path, line in cases:
            with self.subTest(path=path, line=line):
                self.assertEqual(HostSlowLj92CovariateR4Pass9Tests.readers(f" ({path}:{line})"), ["99.000", 1, False, 27.43] if genuine(path, line) else [None, None, True, None])
        self.assertTrue(any(genuine(*c) for c in cases) and not all(genuine(*c) for c in cases), "the generator must cover both outcomes")


@requires_windows_pwsh
class HostSlowLj92CovariateR5RunnerTests(unittest.TestCase):
    """r5 pass9-A3 through the lease batch: a stdout value its receipt does not bind is no reading and never joins the reference pool."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def test_r5_pass9_a3_its_input_a_forged_stdout_value_beside_the_genuine_receipt_is_no_reading(self) -> None:
        # adversary-2ff6327f.json A3, its input: the genuine counted PASS leg's receipt (it binds 27.430 ...) forwarded with its path, sha, outcome and exit, stdout changed to 45.680.
        # RED on 9df25d71: 45.680 was recorded and pooled, and the next same-cell row's reference median read 45.680
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_LJ92_RECEIPT=f"{LJ92_NORMAL},same")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"], l["hostSpeedRefMedianMs"]) for l in b["legs"]],
                         [(True, None, 0, None), (True, 31.91, 0, None)], b["legs"])
        self.assertIn("receipt", b["legs"][0]["hostSpeedReason"], b["legs"][0])
        self.assertNotIn("45.680", self.log(), "a forged value is never logged as a reading or a reference")

    def test_r5_pass9_a3_a_receipt_binding_no_plain_string_is_no_reading(self) -> None:
        # absent, a JSON number, a JSON null: no reading, none pooled (leg 4, genuine, has no reference). RED on 9df25d71: all four read and pooled
        r = self.run_batch(self.cell, "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL},{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_LJ92_RECEIPT="absent,json:27.43,json:null,same")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, None, 0), (True, None, 0), (True, None, 0), (True, 31.91, 0)], b["legs"])

    def two_cells(self) -> list[Path]:
        # W and F: one legId, two workloads (rawPrefetchDecoders 1 vs 4), so two planned cells (adversary-8d8a7762.json A4's shape)
        specs = []
        for k in (1, 4):
            p = self.tmp / f"hs5-k{k}.json"
            p.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "hs-cell", "backends": ["cpu", "cuda"], "scaleFactor": 1,
                                     "generatorArgs": {"swapInterval": 1, "rawPrefetchDecoders": k}}), encoding="utf-8")
            specs.append(p)
        return specs

    def test_r5_fix1_a1_its_input_another_cells_receipt_replayed_is_no_reading(self) -> None:
        # adversary-a88bc688.json A1, its input: plan W,F,F (all counted PASS, genuine 27.430, 31.910, 31.910); invocation 2 replays invocation 1's DVE_RECEIPT_PATH, DVE_RECEIPT_SHA256
        # and DVE_LJ92_PREFETCH_MS lines, keeping its own job id and PASS. RED on a88bc688: W's 27.430 was pooled under F, so leg 3 read refN 1, median 27.430
        w, f = self.two_cells()
        r = self.run_batch([w, f, f], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_REPLAY="0,1,0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"], l["hostSpeedRefMedianMs"]) for l in b["legs"]],
                         [(True, 27.43, 0, None), (True, None, 0, None), (True, 31.91, 0, None)], b["legs"])
        self.assertIn("receipt", b["legs"][1]["hostSpeedReason"], b["legs"][1])

    def test_r5_fix1_a1_class_a_receipt_supplies_one_reading_per_run(self) -> None:
        # the same replay inside ONE cell: the receipt is that cell's, but it already supplied leg 1's reading, so leg 2 reads none and leg 3 has one reference, not the same one twice.
        # RED on a88bc688: 27.430 pooled twice (leg 3 refN 2)
        # r6 (adversary-e658ad7c.json A2): the receipt now binds its own job id, so the replaying call names leg 1's job too (FAKE_LEG_REPLAY=2), or the identity refuses it first
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_REPLAY="0,2,0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, 27.43, 0), (True, None, 0), (True, 31.91, 1)], b["legs"])
        self.assertIn("already", b["legs"][1]["hostSpeedReason"], b["legs"][1])

    def test_r5_control_a_receipt_bound_value_still_reads_and_seeds_the_reference(self) -> None:
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, 27.43, 0), (True, 31.91, 1)], b["legs"])


@requires_windows_pwsh
class HostSlowLj92CovariateR5LegTests(tde.RunnerHarness, unittest.TestCase):
    """r5 pass9-A3: the real leg writes the value it prints into the receipt it hashes (lj92Prefetch), on a PASS/FAIL and on a terminal before the evidence phase."""

    def setUp(self) -> None:
        self.make_harness()

    def test_r5_the_receipt_binds_the_printed_value(self) -> None:
        for mode in ("retracted", None):
            with self.subTest(mode=mode):
                proc, receipt, _ = (self.run_leg("ultra-magnus", self.write_spec(), main_mode=mode) if mode else self.run_leg("ultra-magnus", self.write_spec()))
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                [printed] = re.findall(r"(?m)^DVE_LJ92_PREFETCH_MS=(.*?)\r?$", proc.stdout)
                self.assertEqual(receipt.get("lj92Prefetch"), printed, receipt)


@requires_windows_pwsh
class HostSlowLj92CovariateR6ModuleTests(unittest.TestCase):
    """r6 (adversary-e658ad7c.json A2): the receipt-bound reading is bound to the invocation that printed its job id (the receipt's jobId member)."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)

    def tearDown(self) -> None:
        self._td.cleanup()

    def test_r6_a2_a_receipt_of_another_job_binds_no_reading(self) -> None:
        # the receipt's jobId must be one non-empty plain string, ordinal-equal to the job id the caller names: another job (an earlier invocation of the same cell), a letter-case or
        # trailing variant, an absent, null or array member, or a caller naming no job id or an empty one, reads no value. RED on 4f727ef9 (no job id was compared: every row read it)
        other = R5_IDENT_JSON.replace(R5_JOB, R5_JOB.replace("20261219000000", "20261218235959"))
        cases = [("match", R5_IDENT_JSON, R5_SUBJECT_PS, True),
                 ("another job", other, R5_SUBJECT_PS, False),
                 ("upper case", R5_IDENT_JSON.replace(R5_JOB, R5_JOB.upper()), R5_SUBJECT_PS, False),
                 ("trailing blank", R5_IDENT_JSON.replace(R5_JOB, R5_JOB + " "), R5_SUBJECT_PS, False),
                 ("absent", R5_IDENT_JSON.replace(',"jobId":"' + R5_JOB + '"', ""), R5_SUBJECT_PS, False),
                 ("null", R5_IDENT_JSON.replace('"' + R5_JOB + '"', "null"), R5_SUBJECT_PS, False),
                 ("array", R5_IDENT_JSON.replace('"' + R5_JOB + '"', '["' + R5_JOB + '"]'), R5_SUBJECT_PS, False),
                 ("caller names none", R5_IDENT_JSON, R5_SUBJECT_PS.replace(f"; jobId = '{R5_JOB}'", ""), False),
                 ("caller names empty", R5_IDENT_JSON, R5_SUBJECT_PS.replace(f"jobId = '{R5_JOB}'", "jobId = ''"), False)]
        calls = []
        for i, (_, ident, subj, _) in enumerate(cases):
            p, sha = r5_receipt(self.tmp / f"j{i}", '"lj92Prefetch":"' + R5_LINE + '"', ident=ident)
            calls.append(f"[pscustomobject]@{{ v = (Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {subj}).receiptLj92 }}")
        got = module_json(VENUE_CHAIN, ", ".join(calls))
        self.assertEqual([g["v"] for g in got], [R5_LINE if ok else None for *_, ok in cases], list(zip([c[0] for c in cases], got)))


@requires_windows_pwsh
class HostSlowLj92CovariateR6RunnerTests(unittest.TestCase):
    """r6 (adversary-e658ad7c.json A1, A2) through the lease batch: a CRLF spec copy keeps its genuine reading; another invocation's receipt is no reading."""

    setUp = tvlb.VenueLeaseBatchRunnerTests.setUp
    _init_case = tvlb.VenueLeaseBatchRunnerTests._init_case
    batch_cmd = tvlb.VenueLeaseBatchRunnerTests.batch_cmd
    batches = tvlb.VenueLeaseBatchRunnerTests.batches
    events_raw = tvlb.VenueLeaseBatchRunnerTests.events_raw
    _mirror_with_bad_sidecar = tvlb.VenueLeaseBatchRunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def crlf_copies(self, specs: list[Path], eol: bytes = b"\r\n") -> list[Path]:
        # the fixture specs are one line, so each copy is the same JSON written one member per line (indent 1) with `eol` line ends
        out = []
        for i, s in enumerate(specs):
            p = self.tmp / f"eol{len(eol)}-{i}-{s.name}"
            p.write_bytes(json.dumps(json.loads(s.read_text(encoding="utf-8")), indent=1).encode("utf-8").replace(b"\n", eol))
            out.append(p)
        return out

    def test_r6_a1_its_input_a_crlf_spec_copy_keeps_its_genuine_reading(self) -> None:
        # adversary-e658ad7c.json A1, its input: the leg records its spec's LF-normalized sha256 (Get-DvLegSpecSha256), the batch compared the RAW judged bytes' digest, so a CRLF spec copy lost
        # every genuine reading and the next same-cell row its reference. RED on 4f727ef9: (True, None, 0) twice
        specs = self.crlf_copies(self.cell[:2])
        self.assertIn(b"\r\n", specs[0].read_bytes())
        r = self.run_batch(specs, "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, 27.43, 0), (True, 31.91, 1)], b["legs"])

    def test_r6_a1_class_a_crlf_and_an_lf_copy_of_one_spec_are_one_cell(self) -> None:
        # the cell carries the same normalized digest the identity checks, so the LF spec and its CRLF copy (one workload) pool together. RED on 4f727ef9: the CRLF leg read nothing
        [lf] = self.crlf_copies(self.cell[:1], b"\n")
        [crlf] = self.crlf_copies(self.cell[1:2])
        self.assertIn(b"\r\n", crlf.read_bytes())
        self.assertEqual(crlf.read_bytes().replace(b"\r\n", b"\n"), lf.read_bytes())
        r = self.run_batch([lf, crlf],"-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["counted"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [(True, 27.43, 0), (True, 31.91, 1)], b["legs"])

    def test_r6_a2_its_input_another_invocations_receipt_is_new_to_the_run_and_still_no_reading(self) -> None:
        # adversary-e658ad7c.json A2, its input: a genuine same-cell receipt that supplied NO reading in this run (leg 1 is INVALID: no measurement, so its sha is not in the run's set, as
        # an earlier batch's receipt is not) forwarded by leg 2 with its own job id and PASS. RED on 4f727ef9: leg 2 recorded 27.430 and leg 3 took it as its sole reference
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="INVALID,PASS,PASS", FAKE_LEG_REPLAY="0,1,0")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        rows = [(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(rows, [("INVALID", None, 0), ("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])
        self.assertIn("receipt", b["legs"][1]["hostSpeedReason"], b["legs"][1])


@requires_windows_pwsh
class HostSlowLj92CovariateR6LegTests(tde.RunnerHarness, unittest.TestCase):
    """r6 (adversary-e658ad7c.json A2): the real leg writes the job id it printed into the receipt it hashes (jobId)."""

    def setUp(self) -> None:
        self.make_harness()

    def test_r6_the_receipt_binds_the_printed_job_id(self) -> None:
        for mode in ("retracted", None):
            with self.subTest(mode=mode):
                proc, receipt, _ = (self.run_leg("ultra-magnus", self.write_spec(), main_mode=mode) if mode else self.run_leg("ultra-magnus", self.write_spec()))
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                jobs = [j for j in re.findall(r"(?m)^DVE_JOB_ID=(.*?)\r?$", proc.stdout) if not j.endswith("-health")]
                self.assertTrue(jobs, proc.stdout)
                self.assertEqual(receipt.get("jobId"), jobs[-1], receipt)


@requires_windows_pwsh
class HostSlowLj92CovariateR7LocationPremiseTests(unittest.TestCase):
    """r7 (DISTINGUISH adversary-e658ad7c.json A3): a venue run log carries NO Qt location, so refusing a location path that holds `=` (DualVenueRunner.psm1
    $script:DvGenuineLocation) never turns a release-build reading unreadable. CrashForensics::writeLogLine appends LogLineField.h locationSuffix(ctx.file, ctx.line), which is
    empty when ctx.file is null (tests/console/test_log_line_field.cpp), and Qt fills QMessageLogContext's file only in a debug build or under QT_MESSAGELOGCONTEXT. The venue
    build is a release build (tools/build-release.ps1 compiles Makefile.Release). Measured: two Bachelor run logs (314 lines, 2026-12-08) end no line with a location.
    These rows pin that premise, so a build change that brings locations into venue logs goes RED here and reopens A3 instead of hiding it."""

    REPO = Path(__file__).resolve().parents[2]
    # every build input a define could come from: qmake project files, CMake files and C/C++ sources and headers, and (r7 advisory adversary-117c2e92.json A5) every script or
    # workflow that can pass one on qmake's command line (tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1 runs qmake with its own arguments)
    BUILD_INPUT = re.compile(r"(?i)(\.(pro|pri|prf|cmake|c|cc|cpp|cxx|h|hh|hpp|hxx|inl|m|mm|ps1|psm1|cmd|bat|sh|yml|yaml)|(^|/)CMakeLists\.txt)\Z")

    def test_r7_no_build_input_asks_a_release_build_for_the_message_log_context(self) -> None:
        # QT_MESSAGELOGCONTEXT is the one switch that makes a release build record ctx.file (so the writer would append a location). RED by mutation: one line
        # `DEFINES += QT_MESSAGELOGCONTEXT` added to platform/qt/MLVApp.pro
        tracked = subprocess.run(["git", "-C", str(self.REPO), "ls-files", "-z"], capture_output=True, check=True).stdout.decode("utf-8").split("\0")
        inputs = [p for p in tracked if p and self.BUILD_INPUT.search(p)]
        self.assertGreater(len(inputs), 100, "the build-input census found too few files to mean anything")
        self.assertIn("platform/qt/MLVApp.pro", inputs)
        self.assertIn("tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1", inputs)
        hits =[p for p in inputs if (self.REPO / p).is_file() and b"QT_MESSAGELOGCONTEXT" in (self.REPO / p).read_bytes()]
        self.assertEqual(hits, [], "a build input defines QT_MESSAGELOGCONTEXT: venue logs would carry Qt locations, and adversary-e658ad7c.json A3 is live again")

    def test_r7_the_venue_build_compiles_the_release_makefile(self) -> None:
        # a debug build records ctx.file. The venue build's make call names Makefile.Release, and no qmake project file switches the build to debug
        build = (self.REPO / "tools" / "build-release.ps1").read_text(encoding="utf-8")
        self.assertIn("@('-f', 'Makefile.Release', \"-j$Jobs\")", build)
        self.assertNotRegex(build, r"(?i)Makefile\.Debug")
        # (A5 sibling: the venue compile jobs build the release target too, never a debug one)
        for job in ("tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1", "tools/profiling/bachelor/playback-attr-3-cuda-compile-job.ps1"):
            text = (self.REPO / job).read_text(encoding="utf-8")
            self.assertIn("'release'", text, job)
            self.assertEqual(re.findall(r"(?i)Makefile\.Debug|CONFIG\s*\+?=\s*debug\b|['\"]debug['\"]", text), [], job)
        for pro in ("platform/qt/MLVApp.pro",):
            text = (self.REPO / pro).read_text(encoding="utf-8", errors="replace")
            self.assertEqual(re.findall(r"(?im)^\s*CONFIG\s*\+?=.*\bdebug\b.*$", text), [], pro)

    def test_r7_a3_its_input_is_refused_and_the_release_log_reads(self) -> None:
        # adversary-e658ad7c.json A3, its input: a location whose path holds `=` (`C:/build=fast/session/...`). The reader cannot tell it from body text with a
        # second session word, so it refuses (never a reading, never a forged one). Controls: the same tail with no `=` reads, and the release log (no location) reads
        readers = HostSlowLj92CovariateR4Pass9Tests.readers
        self.assertEqual(readers(" (C:/build=fast/session/platform/qt/MainWindow.cpp:12404)"), [None, None, True, None])
        self.assertEqual(readers(" (C:/build-fast/session/platform/qt/MainWindow.cpp:12404)"), ["99.000", 1, False, 27.43])
        self.assertEqual(readers(""), ["99.000", 1, False, 27.43])


R7_START = "playback_smoke.start session=3 worker_threads=8 "


def r7_start_reads(tails: list[str]) -> list[dict]:
    """Get-DvSmokeSessionLineRead -Marker start over the measured marker, its summary and one start record `R7_START + tail`: (found, unreadable, worker_threads) per tail."""
    calls = ", ".join(f"$(Get-DvSmokeSessionLineRead -LogText {ps_str(R3_MARK + R3_SUM + R7_START + t + chr(10))} -Marker 'start' | ForEach-Object {{ [pscustomobject]@{{ f = [bool]$_.found; u = [bool]$_.unreadable; w = $_.fields['worker_threads'] }} }})"
                      for t in tails)
    return module_json(DV_RUNNER, calls)


@requires_windows_pwsh
class HostSlowLj92CovariateR7ModuleTests(unittest.TestCase):
    """r7 (adversary-117c2e92.json A1, A4): an app-echoed env value names no session word; a receipt binds a reading only when its own outcome is PASS or FAIL."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)

    def tearDown(self) -> None:
        self._td.cleanup()

    def test_r7_a1_its_input_an_env_value_session_keeps_the_start_record(self) -> None:
        # adversary-117c2e92.json A1, its input: an inherited MLVAPP_PLAYBACK_SCOPE_INTERVAL_MS=session, which the app echoes as `env_playback_scope_interval_ms=session`. RED on 117c2e92:
        # the record named `session` twice and read unreadable (no worker_threads), so Get-DvWorkerThreadsEvidence turned a valid leg INVALID. Controls: a second session FIELD (its own
        # token), a key in another case, a key glued to text before it, and an env value that is a session field on its own token are still refused
        got = r7_start_reads(["env_playback_scope_interval_ms=session", "env_playback_scope_interval_ms=session=4", "env_omp_num_threads=x(session)y",
                              "env_playback_scope_interval_ms=150 session=4", "ENV_PLAYBACK_SCOPE_INTERVAL_MS=session", "xenv_playback=session", "env_a=1 x(session=4)", ""])
        self.assertEqual([(g["f"], g["u"], g["w"]) for g in got],
                         [(True, False, "8"), (True, False, "8"), (True, False, "8"),
                          (True, True, None), (True, True, None), (True, True, None), (True, True, None), (True, False, "8")], got)

    def test_r7_a1_property_a_start_record_is_readable_iff_it_names_session_once_outside_env_values(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): generated start records against an exact oracle written from the writer's grammar, not the reader's regex: the record is
        # space-separated fields (LogLineField.h fieldValue maps every space in a value to `_`), a field whose key is `env_<name>` carries the variable's text as its value, and the record
        # is the measured session's iff the word `session` (bounded by any non-[A-Za-z0-9_] character, ASCII case folded) appears exactly once in it once env values are set aside
        rng = random.Random(20261219 + 7)
        values = ["session", "150", "session=4", "x(session)", "a.session.b", "Session", "unset", "s_session", "session_x"]
        extras = ["", "session=4", "SESSION=4", "ENV_A=session", "x(session=4)", "note=session", "env_b=session", "envx=session"]

        def oracle(tail: str) -> bool:
            text = R7_START + tail
            kept = []
            for tok in text.split(" "):
                m = re.match(r"(env_[A-Za-z0-9_]+)=", tok)
                kept.append(m.group(1) + "=" if m else tok)
            joined = " ".join(kept)
            return len(re.findall(r"(?<![A-Za-z0-9_])session(?![A-Za-z0-9_])", joined, re.IGNORECASE)) == 1

        tails = []
        for _ in range(24):
            parts = [f"env_playback_scope_interval_ms={rng.choice(values)}"]
            e = rng.choice(extras)
            if e:
                parts.insert(rng.randint(0, 1), e)
            tails.append(" ".join(parts))
        got = r7_start_reads(tails)
        want = [oracle(t) for t in tails]
        self.assertTrue(any(want) and not all(want), "the generator must cover both outcomes")
        for t, g, w in zip(tails, got, want):
            with self.subTest(tail=t):
                self.assertEqual((g["u"], g["w"]), (False, "8") if w else (True, None))

    def test_r7_a4_a_receipt_whose_own_outcome_is_no_measurement_binds_no_reading(self) -> None:
        # adversary-117c2e92.json A4: a receipt that binds the line and the identity but whose own outcome is not PASS/FAIL (INVALID, UNRESOLVED, absent, null, an array, another case, a
        # member spelled `Outcome`) reads no value, whatever the leg printed. RED on 117c2e92: every row read the line
        # r7 pass 2 (adversary-acdca376.json A3): and the receipt's outcome must be the one the caller saw printed (the subject's `outcome`): a FAIL receipt behind a printed PASS, the
        # reverse, and a caller naming no outcome read nothing; a FAIL receipt behind a printed FAIL reads
        base = R5_IDENT_JSON.replace('"outcome":"PASS",', "")
        subj_fail = R5_SUBJECT_PS.replace("outcome = 'PASS'", "outcome = 'FAIL'")
        subj_none = R5_SUBJECT_PS.replace("; outcome = 'PASS'", "")
        self.assertNotEqual(subj_fail, R5_SUBJECT_PS)
        self.assertNotEqual(subj_none, R5_SUBJECT_PS)
        cases = [("PASS", '"outcome":"PASS",' + base, R5_SUBJECT_PS, True), ("FAIL printed FAIL", '"outcome":"FAIL",' + base, subj_fail, True),
                 ("FAIL printed PASS", '"outcome":"FAIL",' + base, R5_SUBJECT_PS, False), ("PASS printed FAIL", '"outcome":"PASS",' + base, subj_fail, False),
                 ("caller names none", '"outcome":"PASS",' + base, subj_none, False), ("INVALID", '"outcome":"INVALID",' + base, R5_SUBJECT_PS, False),
                 ("UNRESOLVED", '"outcome":"UNRESOLVED",' + base, R5_SUBJECT_PS, False), ("absent", base, R5_SUBJECT_PS, False), ("null", '"outcome":null,' + base, R5_SUBJECT_PS, False),
                 ("array", '"outcome":["PASS"],' + base, R5_SUBJECT_PS, False), ("lower", '"outcome":"pass",' + base, R5_SUBJECT_PS, False),
                 ("Outcome member", '"Outcome":"PASS",' + base, R5_SUBJECT_PS, False)]
        calls = []
        for i, (_, ident, subj, _) in enumerate(cases):
            p, sha = r5_receipt(self.tmp / f"o{i}", '"lj92Prefetch":"' + R5_LINE + '"', ident=ident)
            calls.append(f"[pscustomobject]@{{ v = (Get-VenueLegHostLoad -ReceiptPath {ps_str(str(p))} -PlannedLegType playback -ExpectReceiptSha256 '{sha}' -WithReceiptLj92 -ReceiptLj92Subject {subj}).receiptLj92 }}")
        got = module_json(VENUE_CHAIN, ", ".join(calls))
        self.assertEqual([g["v"] for g in got], [R5_LINE if ok else None for *_, ok in cases], list(zip([c[0] for c in cases], got)))


@requires_windows_pwsh
class HostSlowLj92CovariateR7RunnerTests(unittest.TestCase):
    """r7 (adversary-117c2e92.json A2, A4) through the lease batch: the job id is the child's stdout one; a receipt whose own outcome is INVALID is no reading."""

    setUp = HostSlowLj92CovariateR6RunnerTests.setUp
    _init_case = HostSlowLj92CovariateR6RunnerTests._init_case
    batch_cmd = HostSlowLj92CovariateR6RunnerTests.batch_cmd
    batches = HostSlowLj92CovariateR6RunnerTests.batches
    events_raw = HostSlowLj92CovariateR6RunnerTests.events_raw
    _mirror_with_bad_sidecar = HostSlowLj92CovariateR6RunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def test_r7_a2_its_input_a_stderr_job_id_binds_no_earlier_receipt(self) -> None:
        # adversary-117c2e92.json A2, its input: leg 1's genuine receipt (its own outcome PASS) supplied no reading (it printed INVALID), and leg 2 forwards that receipt's path, sha256
        # and line with its own job id and PASS on stdout, then names leg 1's job on STDERR. RED on 117c2e92: the merged-stream job id was leg 1's, so leg 2 recorded 27.430 and leg 3
        # took it as its reference
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="INVALID,PASS,PASS", FAKE_LEG_REPLAY="0,1,0", FAKE_LEG_STDERR_JOB="0,1,0", FAKE_LEG_RECEIPT_OUTCOME='json:"PASS",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        rows = [(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(rows, [("INVALID", None, 0), ("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])
        # (the row's jobId is the stdout one: leg 2's own job, never leg 1's)
        self.assertNotEqual(b["legs"][1]["jobId"], b["legs"][0]["jobId"], b["legs"])

    def test_r7_a4_its_input_a_receipt_whose_own_outcome_is_invalid_is_no_reading(self) -> None:
        # adversary-117c2e92.json A4, its input: FAKE_LEG_LJ92=27.430, printed PASS, the receipt's own outcome INVALID (identity and quiet result bound). RED on 117c2e92: counted with 27.430
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_RECEIPT_OUTCOME='json:"INVALID",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])

    def test_r7_p2_a1_its_input_a_second_stdout_job_id_binds_no_earlier_receipt(self) -> None:
        # adversary-acdca376.json A1, its input: the A2 fixture above with leg 1's job id printed on STDOUT after leg 2's own. RED on acdca376: the last stdout id (leg 1's) bound leg 1's
        # unused receipt, so leg 2 recorded 27.430 and leg 3 saw refN=1. Two playback ids on stdout name no one job: no reading
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="INVALID,PASS,PASS", FAKE_LEG_REPLAY="0,1,0", FAKE_LEG_STDOUT_JOB="0,1,0", FAKE_LEG_RECEIPT_OUTCOME='json:"PASS",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        rows = [(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(rows, [("INVALID", None, 0), ("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])

    def test_r7_p2_a3_its_input_a_fail_receipt_behind_a_printed_pass_is_no_reading(self) -> None:
        # adversary-acdca376.json A3, its input: FAKE_LEG_OUTCOMES=PASS,PASS with the first receipt's own outcome FAIL. RED on acdca376: leg 1 recorded 27.430 and leg 2 took it as its
        # reference. Control: the second leg (receipt and stdout both PASS) reads
        r = self.run_batch(self.cell[:2], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="PASS,PASS", FAKE_LEG_RECEIPT_OUTCOME='json:"FAIL",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])


@requires_windows_pwsh
class HostSlowLj92CovariateR7Pass2ModuleTests(unittest.TestCase):
    """r7 pass 2 (adversary-acdca376.json A5, A2): the env exemption holds in the start record only; the batch's job set ignores letter case."""

    def test_r7_p2_a5_its_input_an_env_field_in_an_overlap_record_is_counted_whole(self) -> None:
        # adversary-acdca376.json A5, its input verbatim: an overlap record with `env_playback_scope_interval_ms=session=4` (no such field is written there). RED on acdca376: 27.430.
        # Siblings: the summary, conform and pace readers refuse it too; the start record (control) keeps the exemption
        tail = " env_playback_scope_interval_ms=session=4"
        log = ("playback_smoke.measured_session id=3\nplayback_smoke.overlap_summary session=3 raw_prefetch_decoders=4 raw_prefetch_worker_decodes=1000 "
               "raw_prefetch_worker_lj92_ms_avg=27.430 raw_prefetch_worker_lj92_ms_max=60.000" + tail + "\n")
        self.assertIsNone(lj92_avgs([ps_str(log)])[0]["ms"])
        self.assertEqual(HostSlowLj92CovariateR4Pass9Tests.readers(tail), [None, None, True, None])
        got = r7_start_reads(["env_playback_scope_interval_ms=session=4"])
        self.assertEqual([(g["u"], g["w"]) for g in got], [(False, "8")], got)

    def test_r7_p2_a2_the_batch_job_set_ignores_letter_case(self) -> None:
        # adversary-acdca376.json A2: `dve-x` and `DVE-x` resolve to one <jobId>.result.json on the Windows share, so the once-per-job set compares ignoring case. RED on acdca376: Ordinal
        text = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        decl = re.findall(r"(?m)^\$hostSpeedJobIds = (.*)$", text)
        self.assertEqual(decl, ["[System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)"], decl)
        got = ps_json("$s = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase); [bool[]]@($s.Add('dve-a-lb0123456789ab'), $s.Add('DVE-a-lb0123456789ab'))")
        self.assertEqual(got, [True, False])


@requires_windows_pwsh
class HostSlowLj92CovariateR7LegTests(tde.RunnerHarness, unittest.TestCase):
    """r7 (adversary-117c2e92.json A3): the receipt names a playback job only once the leg printed it."""

    def setUp(self) -> None:
        self.make_harness()

    def test_r7_a3_its_input_a_health_only_receipt_names_no_playback_job(self) -> None:
        # adversary-117c2e92.json A3, its input: -HealthOnly on a healthy venue prints only the -health probe id, so its UNRESOLVED receipt's jobId is null. RED on 117c2e92: it named the
        # never-submitted playback stem. Sibling: a generator refusal before the health probe names none either. Control: a full run names the job it printed (R6LegTests)
        for label, kw in (("health-only", dict(extra=["-HealthOnly"])), ("generator refusal", dict(gen_refusal="PLAYBACK_ATTR3_UNIT_REFUSAL"))):
            with self.subTest(label):
                proc, receipt, _ = self.run_leg("ultra-magnus", self.write_spec(), **kw)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIsNotNone(receipt, proc.stdout)
                self.assertNotIn(receipt.get("outcome"), ("PASS", "FAIL"), receipt)
                jobs = [j for j in re.findall(r"(?m)^DVE_JOB_ID=(.*?)\r?$", proc.stdout) if not j.endswith("-health")]
                self.assertEqual(jobs, [], proc.stdout)
                self.assertIn("jobId", receipt)
                self.assertIsNone(receipt["jobId"], receipt)


R8_JOB_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}")


def r8_job_ids_oracle(text: str) -> list[str]:
    """The job ids a leg child printed, from the writer's framing: a line ends at CRLF, a bare CR or LF (the run-log rule, DualVenueRunner.psm1 $script:DvLogLineBreak), and a line that
    starts `DVE_JOB_ID=` (exact case) names the text after it, trailing blanks and tabs dropped; an id that is no plain file name is kept as ''; distinct, in order."""
    out: list[str] = []
    for line in re.split(r"\r\n|\r|\n", text):
        m = re.fullmatch(r"DVE_JOB_ID=(.*?)[ \t]*", line, re.S)
        if not m:
            continue
        v = m.group(1) if R8_JOB_ID.fullmatch(m.group(1)) else ""
        if v not in out:
            out.append(v)
    return out


def r8_job_ids(texts: list[str]) -> list[str]:
    """Get-VenueRemoteJobIds over each text (handed over as base64 UTF-8, so a bare CR survives the command line): the ids joined with `|`, with their count."""
    import base64
    calls = ", ".join("$(" + f"$v = @(Get-VenueRemoteJobIds -Text ([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{base64.b64encode(t.encode('utf-8')).decode('ascii')}'))))"
                      + "; [pscustomobject]@{ n = $v.Count; j = ($v -join '|') })" for t in texts)
    return [(g["n"], g["j"]) for g in module_json(VENUE_CHAIN, calls)]


@requires_windows_pwsh
class HostSlowLj92CovariateR8ModuleTests(unittest.TestCase):
    """r8 (adversary-922f572f.json A1, A3): a job id after a bare CR is a job id; a lj92 reading is consumed only before the absolute end."""

    def test_r8_a1_its_input_a_job_id_after_a_bare_cr_is_read(self) -> None:
        # adversary-922f572f.json A1, its input: the earlier job's id on an LF-framed line and the current one after `notice<CR>`. RED on 922f572f: the `(?m)^` match saw one id only
        old, new = "dve-hs-cell-bachelor-cpu-20261218235959-lb0123456789ab", "dve-hs-cell-bachelor-cpu-20261219000000-lb0123456789ab"
        got = r8_job_ids([f"DVE_JOB_ID={old}\nnotice\rDVE_JOB_ID={new}\n", f"DVE_JOB_ID={old}\r\nDVE_JOB_ID={new}\r\n", f"DVE_JOB_ID={old}\n"])
        self.assertEqual(got, [(2, f"{old}|{new}"), (2, f"{old}|{new}"), (1, old)])

    def test_r8_a1_property_job_ids_match_the_writers_framing(self) -> None:
        # FIX-ROUND-CLASS-SWEEP-1 item 4 (a parser defect): generated stdout texts (every line break the writer can emit, blanks, other keys, other spellings, unusable ids) against the
        # exact oracle above, written from the framing rule and not from the reader's regex. RED on 922f572f: every text with a bare CR before an id disagrees
        rng = random.Random(20261219 + 8)
        ids = ["dve-a-lb0123456789ab", "dve-b-lb0123456789ab", "dve-a-lb0123456789ab-health", "a b", "..\\x", "-rf", ""]
        lines = ["DVE_JOB_ID={id}", "DVE_JOB_ID={id} \t", "notice\rDVE_JOB_ID={id}", "dve_job_id={id}", " DVE_JOB_ID={id}", "DVE_OUTCOME=PASS", "x DVE_JOB_ID={id}", "DVE_JOB_ID{id}"]
        breaks = ["\n", "\r\n", "\r"]
        texts = []
        for _ in range(40):
            parts = [rng.choice(lines).format(id=rng.choice(ids)) + rng.choice(breaks) for _ in range(rng.randint(1, 5))]
            texts.append("".join(parts))
        want = [(len(o), "|".join(o)) for o in map(r8_job_ids_oracle, texts)]
        self.assertTrue(any("\rDVE_JOB_ID=" in t for t in texts), "the generator must cover the bare-CR framing")
        got = r8_job_ids(texts)
        for t, g, w in zip(texts, got, want):
            with self.subTest(text=t):
                self.assertEqual(g, w)

    def test_r8_a3_timing_sweep_a_reading_is_consumed_only_before_the_end(self) -> None:
        # TIMING-BOUND-SWEEP-TEST-BEFORE-LEGS-1: adversary-922f572f.json A3's shape (the caller's guard passed at 11:59:59.990Z against a 12:00:00Z end, then a suspension). The one
        # consumption helper is swept on a fake clock (VenueChain.psm1 VenueTestUtcNowScript) from 1000 ms before the end to 1000 ms after it in 25 ms steps (81 instants), with a reading
        # and without one: the reading comes back iff the instant is before the end. RED on 922f572f: the helper does not exist (the batch read $hl.receiptLj92 with no check)
        steps = list(range(-1000, 1001, 25))
        body = ("$D = [DateTime]::new(2026, 12, 19, 12, 0, 0, [DateTimeKind]::Utc); $r = [pscustomobject]@{ receiptLj92 = '" + R5_LINE + "' }; $n = [pscustomobject]@{ receiptLj92 = $null }; "
                + ", ".join(f"$(& (Get-Module VenueChain) {{ param($t) $script:VenueTestUtcNowScript = {{ $t }}.GetNewClosure() }} $D.AddMilliseconds({ms}); "
                            f"[pscustomobject]@{{ ms = {ms}; r = (Get-VenueReceiptLj92BeforeDeadline -Standing $r -DeadlineUtc $D); n = (Get-VenueReceiptLj92BeforeDeadline -Standing $n -DeadlineUtc $D) }})"
                            for ms in steps))
        got = module_json(VENUE_CHAIN, body)
        self.assertEqual(len(got), 81)
        self.assertEqual([(g["ms"], g["r"], g["n"]) for g in got], [(ms, R5_LINE if ms < 0 else None, None) for ms in steps])

    def test_r8_a3_the_batch_reads_the_reading_only_through_the_deadline_helper(self) -> None:
        # adversary-922f572f.json A3 and its siblings (:3473 the bound read, the tag that consumes the reading, :3502 the pool insertion): each goes through the helper the sweep above pins,
        # after the host-load guard; no raw $hl.receiptLj92 read is left. RED on 922f572f: the helper is never called
        text = (tvtg.DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        call = "Get-VenueReceiptLj92BeforeDeadline -Standing $hl -DeadlineUtc $deadline"
        self.assertNotIn("$hl.receiptLj92", text)
        self.assertNotIn("$hl.PSObject.Properties['receiptLj92']", text)
        guard = text.index("$hl = Limit-VenueHostLoadToDeadline -Standing $hl -DeadlineUtc $deadline")
        uses = [m.start() for m in re.finditer(re.escape(call), text)]
        self.assertEqual(len(uses), 3, uses)
        tag = text.index("$hs = Get-VenueHostSpeedTag", guard)
        pool = text.index("$hostSpeedPool.Add(", guard)
        self.assertTrue(guard < uses[0] < uses[1] < tag < uses[2], (guard, uses, tag))
        pool_line = text[text.rindex("\n", 0, pool):text.index("\n", pool)]
        self.assertIn(call, pool_line)


@requires_windows_pwsh
class HostSlowLj92CovariateR8RunnerTests(unittest.TestCase):
    """r8 (adversary-922f572f.json A1, A2) through the lease batch: a job any earlier leg printed binds no reading; a job id after a bare CR is a second job."""

    setUp = HostSlowLj92CovariateR6RunnerTests.setUp
    _init_case = HostSlowLj92CovariateR6RunnerTests._init_case
    batch_cmd = HostSlowLj92CovariateR6RunnerTests.batch_cmd
    batches = HostSlowLj92CovariateR6RunnerTests.batches
    events_raw = HostSlowLj92CovariateR6RunnerTests.events_raw
    _mirror_with_bad_sidecar = HostSlowLj92CovariateR6RunnerTests._mirror_with_bad_sidecar
    omit_backend = False
    run_batch = UnpacedCpuStartHeatRunnerTests.run_batch
    log = UnpacedCpuStartHeatRunnerTests.log
    leg_lines = HostSlowLj92CovariateRunnerTests.leg_lines
    setUpClass = classmethod(HostSlowLj92CovariateRunnerTests.setUpClass.__func__)
    tearDownClass = classmethod(HostSlowLj92CovariateRunnerTests.tearDownClass.__func__)

    def test_r8_a2_its_input_a_job_an_earlier_leg_printed_binds_no_reading(self) -> None:
        # adversary-922f572f.json A2, its input verbatim: leg 1 (INVALID, so it supplied no reading) prints its job; leg 2 prints only that job (FAKE_LEG_REPLAY=2) and forwards its receipt
        # (own outcome PASS). RED on 922f572f: leg 2 recorded 27.430 and leg 3 read refN=1
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="INVALID,PASS,PASS", FAKE_LEG_REPLAY="0,2,0", FAKE_LEG_RECEIPT_OUTCOME='json:"PASS",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        rows = [(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(rows, [("INVALID", None, 0), ("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])
        self.assertIn("earlier leg", b["legs"][1]["hostSpeedReason"], b["legs"][1])

    def test_r8_a1_its_input_a_job_id_after_a_bare_cr_makes_the_job_ambiguous(self) -> None:
        # adversary-922f572f.json A1, its input: as A2 above, and leg 2 also prints its OWN job id after `notice<CR>`. RED on 922f572f: the hidden id left one stdout job, leg 1's, so
        # leg 2 recorded 27.430 and leg 3 read refN=1
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_SLOW},{LJ92_NORMAL_WINDOWED}",
                           FAKE_LEG_OUTCOMES="INVALID,PASS,PASS", FAKE_LEG_REPLAY="0,2,0", FAKE_LEG_STDOUT_JOB="0,cr,0", FAKE_LEG_RECEIPT_OUTCOME='json:"PASS",same')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        rows = [(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]]
        self.assertEqual(rows, [("INVALID", None, 0), ("PASS", None, 0), ("PASS", 31.91, 0)], b["legs"])

    def test_r8_control_three_genuine_legs_still_read_and_pool(self) -> None:
        # control: three legs, each printing only its own job, read and pool as before (leg 3 has two references)
        r = self.run_batch(self.cell[:3], "-ThermalWaitCapSec", "0", FAKE_HEAT="0", FAKE_MEAN="60.0", FAKE_LEG_LJ92=f"{LJ92_NORMAL},{LJ92_NORMAL},{LJ92_NORMAL_WINDOWED}")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        [b] = self.batches()
        self.assertEqual([(l["outcome"], l["lj92PrefetchMs"], l["hostSpeedRefN"]) for l in b["legs"]], [("PASS", 27.43, 0), ("PASS", 27.43, 1), ("PASS", 31.91, 2)], b["legs"])


if __name__ == "__main__":
    unittest.main()
