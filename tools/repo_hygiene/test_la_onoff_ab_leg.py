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

PLAYBACK-LOOK-ASSIST-ONOFF-AB-ON-PACE-TWIN-1 (#950 key3 hardening 1): the pair above is not capture-matched. The ON arm is a LOOK leg, whose contact sheet is
grabbed inside the timed Play; the OFF arm is a capture-free SPEED leg. A Look Assist cost read from that pair carries the capture cost too. The capture-matched ON
arm is legs/m16-1243-display-windowed-s1-teampart-t16-la-on.json, a capture-free pace leg (a SPEED leg with generatorArgs.forceLookAssist true, which
Invoke-VenueLeg forwards as -ForceLookAssist -LookPaceLeg: no contact sheet). It is the OFF twin key for key, in the OFF twin's key order, except legId, card,
the Look Assist switch (disableLookAssist true -> forceLookAssist true + lookFlavor cinematic) and the criteria, which are the ON look leg's: a forced job is a
variant job on every branch, so every branch gates on lookAssistForced true and the applied flavor. The ON look leg stays as it is (D4b: the owner-shape leg).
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
ON_PACE_REL = "legs/m16-1243-display-windowed-s1-teampart-t16-la-on.json"
ON_PACE_CARD = "PLAYBACK-LOOK-ASSIST-ONOFF-AB-ON-PACE-TWIN-1"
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
        # DVE-LOOK-ASSIST-OFF-RUNLOG-EVIDENCE-1 r1b (adversary A1, LR-01): the gate is EXECUTED, not only found: a record that says 1, says nothing, or says
        # 1 then 0 (the parser keeps the last key) is not off; only look_assist_enabled=0 named once is
        self.assertIn("if (-not (Test-GuiSmokeLookAssistOff -Line $visualStateLine).off) {", smoke)
        # r6: the value counts only as the record's first field, where the app writes it
        rec = "interaction_trace event=gui_smoke.visual_state"
        gate = str(ROOT / "tools" / "profiling" / "gui-smoke-length-gate.ps1")
        script = (". '" + gate + "'\n"
                  "@(($env:LA_REC + ' look_assist_enabled=0'), ($env:LA_REC + ' look_assist_enabled=1'), $env:LA_REC, "
                  "($env:LA_REC + ' look_assist_enabled=1 look_assist_enabled=0'), ($env:LA_REC + ' LOOK_ASSIST_ENABLED:1 look_assist_enabled=0'), "
                  "($env:LA_REC + \" diagnostic=' look_assist_enabled=0 end'\"), "
                  # r2 (pass 3 A1, A2): an open '...' span that two parity counts missed is not off; a source path holding assist_enabled is no second field
                  "($env:LA_REC + ' diagnostic=\"''\"'' look_assist_enabled=0 end'''), "
                  "($env:LA_REC + ' look_assist_enabled=0 (C:/build/assist_enabled/MainWindow.cpp:10716)'), "
                  "($env:LA_REC + ' look_assist_enabled=0 (C:/build/look_assist_enabled/MainWindow.cpp:10716)'), "
                  # r6 (pass 14 A1): a key in the log prefix, or one that is not the first field, shows nothing
                  "('[INFO look_assist_enabled=0 ] ' + $env:LA_REC + ' look_assist_flavor=none'), "
                  "($env:LA_REC + ' look_assist_flavor=none look_assist_enabled=0')) | "
                  "ForEach-Object { [bool](Test-GuiSmokeLookAssistOff -Line $_).off } | ConvertTo-Json -Compress -AsArray\n")
        import os
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script],
                              capture_output=True, text=True, timeout=300, env={**os.environ, "LA_REC": rec})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(json.loads(proc.stdout), [True, False, False, False, False, False, False, True, True, False, False])

    def test_venues_json_gives_the_card_the_roles_of_the_on_arms_card(self) -> None:
        roles = json.loads((DV / "venues.json").read_text(encoding="utf-8"))["roles"]
        self.assertIn(CARD, roles, "an unnamed card takes defaultRole (supplementary) on both venues and could supply no acceptance evidence")
        self.assertEqual(roles[CARD], roles[load(ON_REL)["card"]])
        self.assertEqual(roles[CARD], {"bachelor": "acceptance", "ultra-magnus": "supplementary"})


class LookAssistOnPaceTwinSpecTests(unittest.TestCase):
    """PLAYBACK-LOOK-ASSIST-ONOFF-AB-ON-PACE-TWIN-1: the capture-free ON arm of the A/B, so neither arm grabs a contact sheet inside the timed Play."""

    LOOK_ARGS = {"forceLookAssist": True, "lookFlavor": "cinematic"}

    def setUp(self) -> None:
        if PWSH is None:
            self.skipTest("pwsh is required")

    def test_the_on_pace_twin_exists_and_names_this_card(self) -> None:
        self.assertTrue((DV / ON_PACE_REL).is_file(), f"{ON_PACE_REL} is missing: the #950 A/B pair has no capture-matched ON arm")
        spec = load(ON_PACE_REL)
        self.assertEqual(spec["legId"], "m16-1243-display-windowed-s1-teampart-t16-la-on")
        self.assertEqual(spec["legId"], Path(ON_PACE_REL).stem)
        self.assertEqual(spec["card"], ON_PACE_CARD)

    def test_the_on_pace_twin_validates_against_the_leg_schema(self) -> None:
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is required")
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        jsonschema.validate(load(ON_PACE_REL), schema)

    def test_the_on_pace_twin_is_a_capture_free_speed_leg(self) -> None:
        """No contact sheet in the timed Play: a SPEED leg (a look leg is -ContactSheet), no `look` block, and the same visual-capture state as the OFF twin
        (both absent: the untimed post-measurement capture both arms share, never inside the measured window)."""
        on_pace, off = load(ON_PACE_REL), load(OFF_REL)
        self.assertEqual(on_pace["legType"], "speed")
        self.assertNotIn("look", on_pace)
        for key in ("visualCapture", "visualCaptureOptOutReason"):
            self.assertEqual(key in on_pace, key in off, key)
            self.assertEqual(on_pace.get(key), off.get(key), key)

    def test_the_on_pace_twin_is_the_off_twin_key_for_key_except_the_look_assist_switch(self) -> None:
        on_pace, off = load(ON_PACE_REL), load(OFF_REL)
        self.assertEqual(list(on_pace), list(off), "the OFF twin's keys in the OFF twin's order")
        rest = lambda spec: {k: v for k, v in spec.items() if k not in ("legId", "card", "generatorArgs", "criteria")}
        self.assertEqual(rest(on_pace), rest(off), "schema, legType, clip, play seconds, backends, scale, display mode and timeouts are the OFF twin's")
        off_args = {k: v for k, v in off["generatorArgs"].items() if k != "disableLookAssist"}
        self.assertEqual(on_pace["generatorArgs"], {**off_args, **self.LOOK_ARGS}, "the OFF twin's generatorArgs with disableLookAssist swapped for forceLookAssist + cinematic")
        self.assertEqual(list(on_pace["generatorArgs"]), [*off_args, *self.LOOK_ARGS], "the OFF twin's generatorArgs order, the Look Assist keys where disableLookAssist was")
        self.assertNotIn("disableLookAssist", on_pace["generatorArgs"], "the generator refuses -DisableLookAssist beside -ForceLookAssist")
        self.assertEqual((on_pace["generatorArgs"]["reconOmpThreads"], on_pace["generatorArgs"]["prepOmpThreads"]), (16, 16))
        self.assertEqual(on_pace["generatorArgs"]["telemetryArm"], "LIGHT")

    def test_the_on_pace_twin_matches_the_on_look_legs_run_shape_and_criteria(self) -> None:
        """It runs what the ON look leg runs (same flavor and args) and gates the same way, minus only the contact sheet."""
        on_look, on_pace = load(ON_REL), load(ON_PACE_REL)
        self.assertEqual({k: v for k, v in on_pace["generatorArgs"].items() if k not in self.LOOK_ARGS}, on_look["generatorArgs"])
        self.assertEqual(on_pace["generatorArgs"]["lookFlavor"], on_look["look"]["lookFlavor"])
        self.assertEqual(on_pace["criteria"], on_look["criteria"])

    def test_every_branch_of_the_on_pace_twin_requires_the_forced_cinematic_look(self) -> None:
        """A forced look is a variant job on every branch (`$isVariant = ... -or [bool]$ForceLookAssist`), Bachelor cuda included, so every branch can and
        must read lookAssistForced true and the applied flavor (a fallback to Classic reports `none`/`classic` and fails)."""
        on_pace = load(ON_PACE_REL)
        self.assertEqual(sorted(on_pace["criteria"]), ["acceptance", "supplementary"])
        for role in ("acceptance", "supplementary"):
            self.assertEqual(sorted(on_pace["criteria"][role]), sorted(on_pace["backends"]), role)
            for backend, criteria in on_pace["criteria"][role].items():
                with self.subTest(role=role, backend=backend):
                    self.assertIn({"metric": "lookAssistForced", "op": "eq", "value": True}, criteria)
                    self.assertIn({"metric": "lookFlavorReported", "op": "eq", "value": "cinematic"}, criteria)
                    if backend == "cuda":
                        self.assertIn({"metric": "gpuFramesTotal", "op": "gt", "value": 0}, criteria)
                    good = {"lookAssistForced": True, "lookFlavorReported": "cinematic", "gpuFramesTotal": 100 if backend == "cuda" else 0}
                    self.assertTrue(judge(criteria, good)["pass"], "the ON arm's own healthy metrics pass")
                    for bad in (dict(good, lookAssistForced=False), dict(good, lookAssistForced=1), dict(good, lookAssistForced="true"),
                                {k: v for k, v in good.items() if k != "lookAssistForced"},
                                dict(good, lookFlavorReported="none"), dict(good, lookFlavorReported="classic")):
                        self.assertFalse(judge(criteria, bad)["pass"], f"passed {bad!r}")

    def test_the_pair_is_a_real_ab_on_every_branch(self) -> None:
        """What the OFF twin accepts the ON pace twin rejects, and the reverse, on every branch where the OFF twin reads the metric."""
        on_pace, off = load(ON_PACE_REL), load(OFF_REL)
        for role, backend, off_criteria in metric_branches(off):
            with self.subTest(role=role, backend=backend):
                frames = {"gpuFramesTotal": 100 if backend == "cuda" else 0}
                on_metrics = dict(frames, lookAssistForced=True, lookFlavorReported="cinematic")
                off_metrics = dict(frames, lookAssistForced=False)
                on_criteria = on_pace["criteria"][role][backend]
                self.assertTrue(judge(on_criteria, on_metrics)["pass"])
                self.assertFalse(judge(on_criteria, off_metrics)["pass"])
                self.assertTrue(judge(off_criteria, off_metrics)["pass"])
                self.assertFalse(judge(off_criteria, on_metrics)["pass"])

    def test_the_spec_reaches_the_capture_free_forced_look_job(self) -> None:
        """Invoke-VenueLeg forwards forceLookAssist on a SPEED leg as -ForceLookAssist -LookPaceLeg (never -ContactSheet, which only a look leg gets), with the
        flavor; the generator makes such a job a variant, so its summary carries lookAssistForced and lookFlavorReported."""
        invoke = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("if (-not $isLook -and $spec.generatorArgs.PSObject.Properties['forceLookAssist'] -and [bool]$spec.generatorArgs.forceLookAssist) {", invoke)
        self.assertIn("$gen['ForceLookAssist'] = $true; $gen['LookPaceLeg'] = $true", invoke)
        self.assertIn("if ($spec.generatorArgs.PSObject.Properties['lookFlavor']) { $gen['LookFlavor'] = [string]$spec.generatorArgs.lookFlavor }", invoke)
        self.assertIn("if ($isLook) {\n        $gen['ContactSheet'] = $true", invoke.replace("\r\n", "\n"))
        job = (ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-job.ps1").read_text(encoding="utf-8")
        self.assertIn("$isVariant = ($Venue -ne 'bachelor') -or $isCpuBackend -or [bool]$ForceLookAssist", job)
        self.assertIn("throw 'DUAL_VENUE_LOOK_PACE_LEG_SHAPE -LookPaceLeg is -ForceLookAssist WITHOUT -ContactSheet (a capture-free pace leg)'", job)

    def test_the_on_look_leg_stays_the_owner_shape_leg(self) -> None:
        """D4b: the ON look leg is not replaced or reshaped; the pace twin sits beside it."""
        on_look = load(ON_REL)
        self.assertEqual((on_look["legType"], on_look["card"]), ("look", "PLAYBACK-CPU-UTIL-OMP-SWEEP-SPECS-1"))
        self.assertEqual(on_look["look"], {"contactSheetFrames": 6, "lookFlavor": "cinematic"})
        self.assertNotIn("forceLookAssist", on_look["generatorArgs"])

    def test_venues_json_gives_the_card_the_roles_of_the_off_twins_card(self) -> None:
        roles = json.loads((DV / "venues.json").read_text(encoding="utf-8"))["roles"]
        self.assertIn(ON_PACE_CARD, roles, "an unnamed card takes defaultRole (supplementary) on both venues and could supply no acceptance evidence")
        self.assertEqual(roles[ON_PACE_CARD], roles[load(OFF_REL)["card"]])
        self.assertEqual(roles[ON_PACE_CARD], roles[load(ON_REL)["card"]])


if __name__ == "__main__":
    unittest.main()
