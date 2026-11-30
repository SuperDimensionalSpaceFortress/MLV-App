"""PLAYBACK-LOOK-ASSIST-ONOFF-AB-1: the Look-Assist-OFF twin of the t16 windowed s1 -teampart leg.

The ON arm is legs/m16-1243-display-windowed-s1-teampart-t16.json (a look leg: Look Assist forced ON, cinematic flavor, contact sheet). The OFF arm is
legs/m16-1243-display-windowed-s1-teampart-t16-la-off.json. Owner rule D4b: a Look-Assist-OFF leg is allowed only as an isolation arm beside its ON arm.

WHAT IS PINNED
  * the OFF twin is the ON arm except the fields the generator forces to differ: legId, card, legType (a look leg is -ForceLookAssist -ContactSheet, which the
    generator refuses together with -DisableLookAssist, so the OFF arm is a SPEED leg), no `look` block, generatorArgs.disableLookAssist true, and the criteria;
    backends, scale, display mode, clip, play seconds, timeouts and every other generatorArgs key (telemetry arm, quiescence threshold, OMP 16 + 16) are equal;
  * its criteria FAIL CLOSED on the one metric the validator reads for the look (summary.json `lookAssistForced`, copied verbatim by Get-DvVerbatimMetrics and
    judged by Test-DvCriteria): true (a forced look), absent and non-boolean all fail; no lookFlavor criterion survives;
  * the OFF state itself is enforced by the job (the smoke runner's -DisableLookAssist gate), which the spec reaches through Invoke-VenueLeg's mapping;
  * venues.json gives the new card the roles of the ON arm's card, so the OFF leg can supply acceptance evidence on Bachelor.
"""

from __future__ import annotations

import json
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
PWSH = shutil.which("pwsh")
ON_REL = "legs/m16-1243-display-windowed-s1-teampart-t16.json"
OFF_REL = "legs/m16-1243-display-windowed-s1-teampart-t16-la-off.json"
CARD = "PLAYBACK-LOOK-ASSIST-ONOFF-AB-1"
BACHELOR_CUDA = ("acceptance", "cuda")   # the one branch whose job summary carries no lookAssistForced (the default, non-variant job)


def load(rel: str) -> dict:
    return json.loads((DV / rel).read_text(encoding="utf-8"))


def metric_branches(spec: dict):
    """(role, backend, criteria) of every branch whose job summary carries lookAssistForced (every branch but Bachelor cuda)."""
    for role in ("acceptance", "supplementary"):
        for backend, criteria in spec["criteria"][role].items():
            if (role, backend) != BACHELOR_CUDA:
                yield role, backend, criteria


def judge(criteria: list[dict], metrics: dict) -> dict:
    """Test-DvCriteria exactly as Invoke-VenueLeg calls it: {pass, informational, failures}."""
    script = ("Import-Module '" + str(DV / "DualVenueRunner.psm1") + "' -Force\n"
              "$c = $env:LA_CRITERIA | ConvertFrom-Json\n$m = $env:LA_METRICS | ConvertFrom-Json\n"
              "$v = Test-DvCriteria -Criteria $c -Metrics $m\n"
              "[pscustomobject]@{ pass = [bool]$v.pass; informational = [bool]$v.informational; failures = @($v.failures) } | ConvertTo-Json -Compress\n")
    import os
    env = dict(os.environ, LA_CRITERIA=json.dumps(criteria), LA_METRICS=json.dumps(metrics))
    proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script],
                          capture_output=True, text=True, timeout=300, env=env)
    if proc.returncode != 0:
        raise AssertionError(proc.stdout + proc.stderr)
    return json.loads(proc.stdout.strip().splitlines()[-1])


class LookAssistOffTwinSpecTests(unittest.TestCase):
    def setUp(self) -> None:
        if PWSH is None:
            self.skipTest("pwsh is required")

    def test_the_off_twin_exists_and_names_this_card(self) -> None:
        spec = load(OFF_REL)
        self.assertEqual(spec["legId"], "m16-1243-display-windowed-s1-teampart-t16-la-off")
        self.assertEqual(spec["legId"], Path(OFF_REL).stem)
        self.assertEqual(spec["card"], CARD)

    def test_the_off_twin_validates_against_the_leg_schema(self) -> None:
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is required")
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        jsonschema.validate(load(OFF_REL), schema)

    def test_the_off_twin_differs_from_the_on_arm_only_in_the_allowed_fields(self) -> None:
        on, off = load(ON_REL), load(OFF_REL)
        self.assertEqual(on["legType"], "look")
        self.assertEqual(off["legType"], "speed", "a look leg forces Look Assist ON, and the generator refuses -DisableLookAssist beside it")
        self.assertNotIn("look", off)
        self.assertIs(off["generatorArgs"]["disableLookAssist"], True)
        off_args = dict(off["generatorArgs"])
        off_args.pop("disableLookAssist")
        self.assertEqual(off_args, on["generatorArgs"], "every other generatorArgs key (LIGHT arm, quiescence threshold, OMP 16 + 16) is the ON arm's, in value")
        self.assertEqual(off_args["reconOmpThreads"], 16)
        self.assertEqual(off_args["prepOmpThreads"], 16)
        rest_off = {k: v for k, v in off.items() if k not in ("legId", "card", "legType", "generatorArgs", "criteria")}
        rest_on = {k: v for k, v in on.items() if k not in ("legId", "card", "legType", "generatorArgs", "criteria", "look")}
        self.assertEqual(rest_off, rest_on, "clip, play seconds, backends, scale, display mode and timeouts are the ON arm's")
        self.assertEqual(off["backends"], ["cuda", "cpu"])
        self.assertEqual(off["scaleFactor"], 1)
        self.assertEqual(off["displayMode"], "windowed")
        self.assertEqual([k for k in off if k not in ("look",)], [k for k in on if k not in ("look",)], "the ON arm's keys in the ON arm's order")

    def test_no_look_flavor_criterion_or_flavor_text_survives(self) -> None:
        off = load(OFF_REL)
        for role in ("acceptance", "supplementary"):
            for backend, criteria in off["criteria"][role].items():
                with self.subTest(role=role, backend=backend):
                    self.assertTrue(criteria, "a gating criterion list, never the informational empty list")
                    self.assertNotIn("lookFlavorReported", [c["metric"] for c in criteria])
        self.assertNotIn("cinematic", (DV / OFF_REL).read_text(encoding="utf-8").lower())

    def test_every_branch_that_can_read_the_metric_requires_look_assist_not_forced(self) -> None:
        """Adversary A1 on f0050a89: the job's summary.json carries `lookAssistForced` only for a VARIANT job (playback-attr-3-cuda-job.ps1
        `$isVariant = ($Venue -ne 'bachelor') -or $isCpuBackend -or [bool]$ForceLookAssist`). Bachelor + cuda (the acceptance/cuda branch) is the one default job:
        its summary has no such field, so a criterion on it would fail every healthy leg ("metric absent"). Every other branch (any cpu run, any other venue)
        is a variant and carries it. The acceptance/cuda branch gates on the frame counter alone; its OFF state is the job's own -DisableLookAssist gate."""
        off = load(OFF_REL)
        self.assertEqual(sorted(off["criteria"]), ["acceptance", "supplementary"])
        forced_off = {"metric": "lookAssistForced", "op": "eq", "value": False}
        for role in ("acceptance", "supplementary"):
            self.assertEqual(sorted(off["criteria"][role]), sorted(off["backends"]), role)
            for backend, criteria in off["criteria"][role].items():
                with self.subTest(role=role, backend=backend):
                    if (role, backend) == BACHELOR_CUDA:
                        self.assertNotIn("lookAssistForced", [c["metric"] for c in criteria])
                    else:
                        self.assertIn(forced_off, criteria)
        self.assertEqual(off["criteria"]["acceptance"]["cuda"], [{"metric": "gpuFramesTotal", "op": "gt", "value": 0}])
        self.assertIn({"metric": "gpuFramesTotal", "op": "gt", "value": 0}, off["criteria"]["supplementary"]["cuda"])

    def test_the_summary_field_is_only_emitted_by_variant_jobs(self) -> None:
        """The premise of the branch split above, pinned at the generator: a change that makes Bachelor cuda a variant (or drops the field) fails here."""
        job = (ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-job.ps1").read_text(encoding="utf-8")
        self.assertIn("$isVariant = ($Venue -ne 'bachelor') -or $isCpuBackend -or [bool]$ForceLookAssist", job)
        self.assertEqual(job.count("    lookAssistForced = $LookLeg"), 1)
        before_field = job[:job.index("    lookAssistForced = $LookLeg")]
        self.assertGreater(before_field.rindex("\nif ($isVariant) {"), before_field.rindex("\n}\n"), "the field is edited in by the last `if ($isVariant)` block")
        roles = json.loads((DV / "venues.json").read_text(encoding="utf-8"))["roles"][CARD]
        self.assertEqual(roles, {"bachelor": "acceptance", "ultra-magnus": "supplementary"}, "acceptance is Bachelor, supplementary is the other venue (a variant)")

    def test_criteria_reject_a_leg_whose_summary_says_look_assist_was_forced_on(self) -> None:
        off = load(OFF_REL)
        for role, backend, criteria in metric_branches(off):
            with self.subTest(role=role, backend=backend):
                good = {"lookAssistForced": False, "gpuFramesTotal": 100 if backend == "cuda" else 0}
                self.assertTrue(judge(criteria, good)["pass"], "the OFF arm's own healthy metrics pass")
                on = judge(criteria, dict(good, lookAssistForced=True))
                self.assertFalse(on["pass"])
                self.assertTrue(any(f.startswith("lookAssistForced eq False failed") for f in on["failures"]), on["failures"])
                absent = {k: v for k, v in good.items() if k != "lookAssistForced"}
                self.assertFalse(judge(criteria, absent)["pass"], "an absent metric is never a pass")
                self.assertFalse(judge(criteria, dict(good, lookAssistForced=None))["pass"])

    def test_a_healthy_bachelor_cuda_leg_passes_its_acceptance_criteria(self) -> None:
        """Adversary A1 on f0050a89: the default (non-variant) Bachelor cuda summary has gpuFramesTotal and no lookAssistForced; it must PASS, not 'metric absent'."""
        criteria = load(OFF_REL)["criteria"]["acceptance"]["cuda"]
        self.assertTrue(judge(criteria, {"gpuFramesTotal": 599, "cpuFrames": 0})["pass"])
        self.assertFalse(judge(criteria, {"gpuFramesTotal": 0, "cpuFrames": 599})["pass"])

    def test_a_non_boolean_look_assist_forced_is_never_the_boolean_false(self) -> None:
        """Adversary A1 on 2180ebe6: PowerShell's `0 -eq $false` and `'false' -eq $false` are true, so a summary whose lookAssistForced was 0, 0.0, "false", "False" or
        "FALSE" passed every OFF branch (Get-DvVerbatimMetrics copies any scalar). A criterion whose value is a boolean is met only by a real boolean."""
        off = load(OFF_REL)
        for role, backend, criteria in metric_branches(off):
            for bad in (0, 0.0, "false", "False", "FALSE", "", 1, "true"):
                with self.subTest(role=role, backend=backend, value=repr(bad)):
                    metrics = {"lookAssistForced": bad, "gpuFramesTotal": 100 if backend == "cuda" else 0}
                    verdict = judge(criteria, metrics)
                    self.assertFalse(verdict["pass"], f"lookAssistForced={bad!r} passed the OFF arm")
                    self.assertTrue(any("lookAssistForced" in f for f in verdict["failures"]), verdict["failures"])

    def test_every_boolean_valued_criterion_needs_a_real_boolean_whatever_the_op(self) -> None:
        """The class behind A1 (every caller of Test-DvCriteria: Invoke-VenueLeg, the export outcome, the receipt validator): eq and ne with a boolean value
        compare type and value; non-boolean metrics never pass, numeric and string criteria keep their coercive comparison."""
        cases = [
            ({"metric": "m", "op": "eq", "value": False}, {"m": False}, True), ({"metric": "m", "op": "eq", "value": False}, {"m": 0}, False),
            ({"metric": "m", "op": "eq", "value": False}, {"m": "false"}, False), ({"metric": "m", "op": "eq", "value": False}, {"m": True}, False),
            ({"metric": "m", "op": "eq", "value": True}, {"m": True}, True), ({"metric": "m", "op": "eq", "value": True}, {"m": 1}, False),
            ({"metric": "m", "op": "eq", "value": True}, {"m": "True"}, False),
            ({"metric": "m", "op": "ne", "value": True}, {"m": False}, True), ({"metric": "m", "op": "ne", "value": True}, {"m": 0}, False),
            ({"metric": "m", "op": "ne", "value": True}, {"m": "x"}, False), ({"metric": "m", "op": "ne", "value": True}, {"m": True}, False),
            ({"metric": "m", "op": "eq", "value": 0}, {"m": 0}, True), ({"metric": "m", "op": "eq", "value": 0}, {"m": 0.0}, True),
            ({"metric": "m", "op": "eq", "value": "cinematic"}, {"m": "cinematic"}, True), ({"metric": "m", "op": "ne", "value": 0}, {"m": 3}, True),
        ]
        for criterion, metrics, expected in cases:
            with self.subTest(criterion=criterion, metrics=metrics):
                self.assertEqual(judge([criterion], metrics)["pass"], expected)

    def test_the_on_arm_criteria_accept_what_the_off_arm_rejects(self) -> None:
        """The pair is a real A/B: the ON arm demands the forced look the OFF arm forbids."""
        on, off = load(ON_REL), load(OFF_REL)
        metrics = {"lookAssistForced": True, "gpuFramesTotal": 100, "lookFlavorReported": "cinematic"}
        self.assertTrue(judge(on["criteria"]["supplementary"]["cuda"], metrics)["pass"])
        self.assertFalse(judge(off["criteria"]["supplementary"]["cuda"], metrics)["pass"])
        self.assertTrue(judge(on["criteria"]["acceptance"]["cpu"], metrics)["pass"])
        self.assertFalse(judge(off["criteria"]["acceptance"]["cpu"], metrics)["pass"])

    def test_the_off_state_is_enforced_by_the_job_the_spec_reaches(self) -> None:
        mapping = "if ($spec.generatorArgs.PSObject.Properties['disableLookAssist'] -and [bool]$spec.generatorArgs.disableLookAssist) { $gen['DisableLookAssist'] = $true }"
        self.assertIn(mapping, (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8"))
        smoke = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertIn('$validationFailures += "GUI visual state did not have Look Assist disabled."', smoke)
        self.assertIn('$arguments += "--no-look-assist"', smoke)

    def test_venues_json_gives_the_card_the_roles_of_the_on_arms_card(self) -> None:
        roles = json.loads((DV / "venues.json").read_text(encoding="utf-8"))["roles"]
        self.assertIn(CARD, roles, "an unnamed card takes defaultRole (supplementary) on both venues and could supply no acceptance evidence")
        self.assertEqual(roles[CARD], roles[load(ON_REL)["card"]])
        self.assertEqual(roles[CARD], {"bachelor": "acceptance", "ultra-magnus": "supplementary"})


if __name__ == "__main__":
    unittest.main()
