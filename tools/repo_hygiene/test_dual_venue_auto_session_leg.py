"""PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1: the auto-session leg (legType "auto-session") and this card's legset.

Every other dual-venue leg runs the app with --gui-smoke-playback, so main.cpp's normal_gui is false and playback_backend::applyAtStartup never runs:
no such leg can show the Playback Backend setting's Auto default resolving. The auto-session leg runs the app's own auto-session smoke instead, on a
run-scoped settings store (fresh for the "auto" token, seeded Playback/Backend=cpu for the "cpu" control), and reads the app's run log FAIL CLOSED.

What is pinned here:
  * the two committed auto-session specs and the six cuda look twins of the display matrix (Look Assist forced on, cinematic), the legset that names
    them, and the venue role of the card;
  * the schema and the runner's shape refusal admit the committed auto-session specs and refuse every malformed one, and refuse a setting token
    ("auto") on every other leg type;
  * until the auto-session venue job is wired, the leg and both lease-batch preflights refuse an auto-session leg TYPED (AUTO_SESSION_ROUTE_NOT_WIRED),
    so its "cpu" token never falls through to the playback generator;
  * Get-DvAutoSessionEvidence, the one run-log reader, over hand-written TEXT: every PASS needs the line, and an absent, repeated, unmanaged or
    unreadable line is a typed INVALID (criteria rows 1d and the D4b Look Assist rows 1e of the card).
Every clip name in this file is the SYNTHETIC extension-free placeholder CLIPVIEW_A (hub ruling on r1 finding 6): the reader binds clip= to the clip
view name the job reports, so no test needs an owner clip name. No test launches MLVApp and no test opens a clip (owner rule 2026-10-11).
"""

from __future__ import annotations

import json
import re
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import (
    DV,
    ROOT,
    requires_windows_pwsh,
    run_pwsh_json,
)

CARD = "PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1"
SESSION_LEGS = {"m16-1243-backend-auto-session-fullscreen-s1": "auto", "m16-1243-backend-cpu-session-fullscreen-s1": "cpu"}
TWIN_LEGS = {f"m16-1243-backend-proof-cuda-display-{mode}-s{scale}": f"m16-1243-display-{mode}-s{scale}" for mode in ("fullscreen", "windowed") for scale in (1, 2, 4)}
LEGSET = DV / "legsets" / "playback-backend-auto-proof.json"
CLIP = "CLIPVIEW_A"   # synthetic clip view name (never an owner clip file name)


def leg(name: str) -> dict:
    return json.loads((DV / "legs" / f"{name}.json").read_text(encoding="utf-8"))


# --- fixture TEXT (hand-written; never real footage, never a real clip name) --------------------------------------------------
def rec(msg: str, n: int) -> str:
    return f"[2026-12-13T03:00:{n:02d}.000Z] [info] [main] {msg} (MainWindow.cpp:{100 + n})"


BACKEND_LINE = {
    "auto": 'playback_backend setting=auto stale=0 probe=usable probe_ms=14 effective=cuda applied=backend reason="cuda usable"',
    "cpu": 'playback_backend setting=cpu stale=0 probe=not_probed probe_ms=0 effective=cpu applied=none reason="setting cpu"',
}
PIPELINE = {"auto": "CUDA (Auto): GPU processing . Full", "cpu": "CPU: CPU processing . Full"}


def clip_report(token: str, **over: str) -> str:
    f = {"row": "0", "clip": CLIP, "look": '"Cinematic"', "fallback": "0", "fullscreen": "1", "landed_session_clips": "1/1", "graded_thumbnails": "1/1",
         "pipeline": f'"{PIPELINE[token]}"', "source_frames": "600", "fps": "23.976", "dropped": "0"}
    f.update(over)
    return "auto_session_smoke.clip_report " + " ".join(f"{k}={v}" for k, v in f.items() if v is not None)


def summary(**over: str) -> str:
    f = {"clips_tested": "1", "fallbacks": "0", "zero_source_frames": "0", "total_dropped": "0"}
    f.update(over)
    return "auto_session_smoke.summary " + " ".join(f"{k}={v}" for k, v in f.items() if v is not None)


def run_log(token: str, backend: str | None = "default", report: str | None = "default", summ: str | None = "default", extra: tuple[str, ...] = ()) -> str:
    lines = ["auto_session_smoke.begin clips=1 play_sec=25"]
    if backend is not None:
        lines.insert(0, BACKEND_LINE[token] if backend == "default" else backend)
    if report is not None:
        lines.append(clip_report(token) if report == "default" else report)
    lines.extend(extra)
    if summ is not None:
        lines.append(summary() if summ == "default" else summ)
    return "\n".join(rec(m, i) for i, m in enumerate(lines)) + "\n"


def case(token: str, log: str, exit_code=0, thumbs: int = 1, clip: str = CLIP, criteria: list | None = None) -> dict:
    return {"backend": token, "log": log, "exit": exit_code, "thumbs": thumbs, "clip": clip, "criteria": criteria}


EVIDENCE_CALL = ("Get-DvAutoSessionEvidence -Backend ([string]$c.backend) -LogText ([string]$c.log) -ClipFileName ([string]$c.clip) "
                 "-AppExitCode $c.exit -ThumbCount ([int]$c.thumbs)")


def run_cases(cases: list[dict]):
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / "cases.json"
        path.write_text(json.dumps(cases), encoding="utf-8")
        return run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json -NoEnumerate\n"
                             f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL}; "
                             "$o = Get-DvAutoSessionOutcome -ResultToken 'AUTO_SESSION_CAPTURED' -ExitCode 0 -Evidence $e -Criteria @($c.criteria); "
                             "[ordered]@{ verdict = $e.verdict; invalid = @($e.invalid); failures = @($e.failures); metrics = $e.metrics; outcome = $o.outcome; detail = $o.detail } }) "
                             "| ConvertTo-Json -Compress -Depth 8 -AsArray", DVE_CASES=str(path))


class AutoDefaultVenueProofSpecTests(unittest.TestCase):
    """Rows 1a and 3 of the card: the committed specs, twins, legset and venue role."""

    @classmethod
    def setUpClass(cls) -> None:
        import jsonschema   # the suite's schema validator (LegSpecSchemaTests uses the same)
        cls.jsonschema = jsonschema
        cls.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))

    def test_the_two_auto_session_specs_declare_the_new_arm(self) -> None:
        for name, token in SESSION_LEGS.items():
            with self.subTest(leg=name):
                spec = leg(name)
                self.jsonschema.validate(spec, self.schema)
                self.assertEqual(spec["legId"], name)
                self.assertEqual((spec["card"], spec["legType"], spec["clipId"], spec["playSeconds"], spec["backends"], spec["scaleFactor"]),
                                 (CARD, "auto-session", "M16-1243", 25, [token], 1))
                self.assertEqual(spec["autoSession"], {"lookFlavor": "cinematic"})   # Look Assist ON, cinematic (D4b)
                for key in ("look", "export", "displayMode", "generatorArgs", "visualCapture", "acceptedEffectiveScale"):
                    self.assertNotIn(key, spec)
                for role in ("acceptance", "supplementary"):
                    self.assertEqual(list(spec["criteria"][role]), [token])
                    metrics = {c["metric"] for c in spec["criteria"][role][token]}
                    self.assertFalse({m for m in metrics if "fps" in m.lower()}, "a correctness proof sets no fps goal (CUDA speedup DEFERRED)")
                    self.assertIn({"metric": "lookAssistOn", "op": "eq", "value": True}, spec["criteria"][role][token])
                    self.assertIn({"metric": "backendEffective", "op": "eq", "value": "cuda" if token == "auto" else "cpu"}, spec["criteria"][role][token])

    def test_the_schema_refuses_a_malformed_auto_session_spec_and_the_auto_token_elsewhere(self) -> None:
        good = leg("m16-1243-backend-auto-session-fullscreen-s1")
        look = leg("m16-1243-display-fullscreen-s1")
        bad = {
            "scale 2": dict(good, scaleFactor=2),
            "a display mode": dict(good, displayMode="windowed"),
            "generatorArgs": dict(good, generatorArgs={"telemetryArm": "LIGHT"}),
            "a look block": dict(good, look={"contactSheetFrames": 6, "lookFlavor": "cinematic"}),
            "a route token": dict(good, backends=["cuda"]),
            "no autoSession": {k: v for k, v in good.items() if k != "autoSession"},
            "an unknown flavor": dict(good, autoSession={"lookFlavor": "neon"}),
            "an unknown autoSession key": dict(good, autoSession={"lookFlavor": "cinematic", "playSec": 5}),
            "auto on a look leg": dict(look, backends=["auto"]),
            "autoSession on a look leg": dict(look, autoSession={"lookFlavor": "cinematic"}),
        }
        for label, spec in bad.items():
            with self.subTest(case=label), self.assertRaises(self.jsonschema.ValidationError):
                self.jsonschema.validate(spec, self.schema)

    def test_each_cuda_twin_is_its_display_matrix_source_on_cuda_with_this_card(self) -> None:
        for name, source_name in TWIN_LEGS.items():
            with self.subTest(leg=name):
                twin, source = leg(name), leg(source_name)
                self.jsonschema.validate(twin, self.schema)
                self.assertEqual(source["card"], "DUAL-VENUE-DISPLAY-MATRIX-1")
                self.assertEqual((twin["legId"], twin["card"], twin["backends"]), (name, CARD, ["cuda"]))
                expected = dict(source, legId=name, card=CARD, backends=["cuda"],
                                criteria={role: {"cuda": source["criteria"][role]["cuda"]} for role in ("acceptance", "supplementary")})
                self.assertEqual(twin, expected, "only legId, card, backends and the cuda-only criteria differ from the source")
                self.assertEqual((twin["legType"], twin["look"]["lookFlavor"]), ("look", "cinematic"))   # a look leg: Look Assist forced on (D4b)
                for role in ("acceptance", "supplementary"):
                    self.assertIn({"metric": "lookAssistForced", "op": "eq", "value": True}, twin["criteria"][role]["cuda"])

    def test_the_legset_names_the_session_legs_and_the_d4_cuda_cells_and_the_card_has_its_roles(self) -> None:
        legset = json.loads(LEGSET.read_text(encoding="utf-8"))
        self.assertEqual((legset["schema"], legset["legSet"], legset["card"], legset["clipId"]),
                         ("mlv-app/dual-venue-legset/v1", "playback-backend-auto-proof", CARD, "M16-1243"))
        self.assertEqual(sorted(legset["legs"]), sorted(f"legs/{n}.json" for n in (*SESSION_LEGS, *TWIN_LEGS)))
        venues = json.loads((DV / "venues.json").read_text(encoding="utf-8"))
        self.assertEqual(venues["roles"][CARD], {"bachelor": "acceptance", "ultra-magnus": "supplementary"})

    @requires_windows_pwsh
    def test_the_legset_plans_one_cell_per_session_token_and_per_d4_cuda_cell(self) -> None:
        proc, got = run_pwsh_json(f"@((Get-DvLegSetPlan -LegSetPath '{LEGSET}' -Repeats 1).plan | ForEach-Object {{ $_.cellId }}) | ConvertTo-Json -Compress -AsArray")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(sorted(got), sorted(["auto-auto-session-s1", "cpu-auto-session-s1", *(f"cuda-{m}-s{s}" for m in ("fullscreen", "windowed") for s in (1, 2, 4))]))


@requires_windows_pwsh
class AutoDefaultVenueProofShapeTests(unittest.TestCase):
    """The runner's shape refusal (the leg and the lease batch's preflight) and the typed not-wired refusal."""

    def shape(self, specs: dict) -> dict:
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "specs.json"
            path.write_text(json.dumps(specs), encoding="utf-8")
            proc, got = run_pwsh_json("$s = Get-Content -Raw -LiteralPath $env:DVE_SPECS -Encoding utf8 | ConvertFrom-Json\n"
                                      "$o = [ordered]@{}; foreach ($p in $s.PSObject.Properties) { $o[$p.Name] = [ordered]@{ shape = Get-DvLegSpecShapeRefusal -Spec $p.Value; "
                                      "run = Get-DvAutoSessionRunRefusal -Spec $p.Value } }; $o | ConvertTo-Json -Compress -Depth 4", DVE_SPECS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        return got

    def test_the_committed_specs_pass_the_shape_check_and_the_session_legs_are_refused_typed_until_wired(self) -> None:
        got = self.shape({n: leg(n) for n in (*SESSION_LEGS, *TWIN_LEGS, "m16-1243-display-fullscreen-s1", "m16-1243-export-prores")})
        for name, r in got.items():
            with self.subTest(leg=name):
                self.assertIsNone(r["shape"], r)
                if name in SESSION_LEGS:
                    self.assertTrue(str(r["run"]).startswith("AUTO_SESSION_ROUTE_NOT_WIRED: "), r)
                else:
                    self.assertIsNone(r["run"], r)

    def test_the_shape_check_refuses_a_malformed_auto_session_spec_and_the_auto_token_elsewhere(self) -> None:
        good = leg("m16-1243-backend-auto-session-fullscreen-s1")
        look = leg("m16-1243-display-fullscreen-s1")
        got = self.shape({
            "scale 2": dict(good, scaleFactor=2),
            "a display mode": dict(good, displayMode="windowed"),
            "generatorArgs": dict(good, generatorArgs={"telemetryArm": "LIGHT"}),
            "a route token": dict(good, backends=["cuda"]),
            "a token twice": dict(good, backends=["auto", "auto"]),
            "no autoSession": {k: v for k, v in good.items() if k != "autoSession"},
            "an unknown flavor": dict(good, autoSession={"lookFlavor": "neon"}),
            "auto on a look leg": dict(look, backends=["auto"]),
            "autoSession on a look leg": dict(look, autoSession={"lookFlavor": "cinematic"}),
        })
        for label, r in got.items():
            with self.subTest(case=label):
                self.assertIsInstance(r["shape"], str, f"{label} must be refused by the shape check: {r}")

    def test_the_leg_and_both_lease_batch_preflights_call_the_not_wired_refusal(self) -> None:
        leg_text = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        batch_text = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"Get-DvAutoSessionRunRefusal -Spec \$spec", leg_text)), 1)
        # the leg refuses before it picks a backend or a generator
        self.assertLess(leg_text.index("Get-DvAutoSessionRunRefusal"), leg_text.index("$isExport = ($spec.legType -ceq 'export')"))
        self.assertEqual(len(re.findall(r"Get-DvAutoSessionRunRefusal -Spec \$spec", batch_text)), 2, "Get-LegSpecRefusal and Get-ScalarLegShapeRefusal")


@requires_windows_pwsh
class AutoDefaultVenueProofEvidenceTests(unittest.TestCase):
    """Rows 1d and 1e of the card: the fail-closed run-log reader over hand-written text."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.criteria = {t: leg(n)["criteria"]["acceptance"][t] for n, t in SESSION_LEGS.items()}
        rows = {
            # ---- the PASS premises
            "auto pass": case("auto", run_log("auto")),
            "cpu pass": case("cpu", run_log("cpu")),
            # ---- 1d: the Auto leg's resolution (FAIL = the setting resolved to something else)
            "auto effective cpu": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=unavailable probe_ms=9 effective=cpu applied=none reason="cuda unavailable"')),
            "auto applied none": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=usable probe_ms=9 effective=cuda applied=none reason="cuda usable"')),
            "auto probe suppressed": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=suppressed probe_ms=0 effective=cpu applied=none reason="probe suppressed"')),
            "auto probe timed out": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=not_probed probe_ms=5000 effective=cpu applied=none reason="probe timed out"')),
            "auto stale": case("auto", run_log("auto", backend='playback_backend setting=auto stale=1 probe=usable probe_ms=9 effective=cuda applied=backend reason="cuda usable"')),
            "cpu effective cuda": case("cpu", run_log("cpu", backend='playback_backend setting=cpu stale=0 probe=usable probe_ms=9 effective=cuda applied=backend reason="cuda usable"')),
            "cpu seeded auto": case("cpu", run_log("cpu", backend=BACKEND_LINE["auto"])),
            # ---- 1d: INVALID (the evidence cannot decide)
            "unmanaged automation run": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=not_probed probe_ms=0 effective=unmanaged applied=none reason="automation run"')),
            "unmanaged gpu env": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=not_probed probe_ms=0 effective=unmanaged applied=none reason="gpu backend set in the environment"')),
            "unmanaged gpu flag": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=not_probed probe_ms=0 effective=unmanaged applied=none reason="gpu flag on the command line"')),
            "backend line absent": case("auto", run_log("auto", backend=None)),
            "two backend lines": case("auto", run_log("auto", extra=(BACKEND_LINE["cpu"],))),
            "backend field repeated": case("auto", run_log("auto", backend=BACKEND_LINE["auto"] + " effective=cpu")),
            "backend changed mid-session": case("auto", run_log("auto", extra=("playback_backend preset_changed from=cuda to=cpu",))),
            "clip report absent": case("auto", run_log("auto", report=None)),
            "two clip reports": case("auto", run_log("auto", extra=(clip_report("auto"),))),
            "clip not bound": case("auto", run_log("auto"), clip="CLIPVIEW_B"),
            "empty pipeline": case("auto", run_log("auto", report=clip_report("auto", pipeline='""'))),
            "error line": case("auto", run_log("auto", extra=("auto_session_smoke.error reason=import_empty",))),
            "no clips": case("auto", run_log("auto", report=None, summ=None, extra=("auto_session_smoke.error reason=no_clips",))),
            "timeout line": case("auto", run_log("auto", extra=("auto_session_smoke.timeout row=0",))),
            "summary absent": case("auto", run_log("auto", summ=None)),
            "no thumbnail": case("auto", run_log("auto"), thumbs=0),
            "exit unknown": case("auto", run_log("auto"), exit_code=None),
            "exit contradicts summary": case("auto", run_log("auto"), exit_code=1),
            # ---- 1e: D4b Look Assist ON, failing closed
            "look assist landed 0/1": case("auto", run_log("auto", report=clip_report("auto", landed_session_clips="0/1"))),
            "look assist landed absent": case("auto", run_log("auto", report=clip_report("auto", landed_session_clips=None))),
            "graded thumbnails 0/1": case("auto", run_log("auto", report=clip_report("auto", graded_thumbnails="0/1"))),
            "graded thumbnails absent": case("auto", run_log("auto", report=clip_report("auto", graded_thumbnails=None))),
            "empty look": case("auto", run_log("auto", report=clip_report("auto", look='""'))),
            # ---- the owner shape (FAIL)
            "fallback": case("auto", run_log("auto", report=clip_report("auto", fallback="1"))),
            "not full screen": case("auto", run_log("auto", report=clip_report("auto", fullscreen="0"))),
            "zero source frames": case("auto", run_log("auto", report=clip_report("auto", source_frames="0"))),
            "auto pipeline on cpu": case("auto", run_log("auto", report=clip_report("auto", pipeline='"CPU (Auto: cuda unavailable): CPU processing . Full"'))),
            "cpu pipeline on cuda": case("cpu", run_log("cpu", report=clip_report("cpu", pipeline='"CUDA (Auto): GPU processing . Full"'))),
            "clips tested 2": case("auto", run_log("auto", summ=summary(clips_tested="2"))),
            "summary fallbacks": case("auto", run_log("auto", summ=summary(fallbacks="1"))),
            "summary zero source frames": case("auto", run_log("auto", summ=summary(zero_source_frames="1"))),
        }
        for c in rows.values():
            c["criteria"] = cls.criteria[c["backend"]]
        cls.labels = list(rows)
        proc, got = run_cases(list(rows.values()))
        if got is None:
            raise AssertionError(proc.stdout + proc.stderr)
        cls.got = dict(zip(cls.labels, got))

    def verdict(self, label: str, expected: str, reason: str | None = None) -> None:
        r = self.got[label]
        self.assertEqual(r["verdict"], expected, f"{label}: {r}")
        self.assertNotEqual(r["outcome"], "PASS" if expected != "PASS" else "", f"{label}: {r}")
        if reason is not None:
            self.assertTrue(any(reason in x for x in (*r["invalid"], *r["failures"])), f"{label}: no '{reason}' in {r}")

    def test_the_premises_pass_and_meet_the_committed_criteria(self) -> None:
        for label, effective in (("auto pass", "cuda"), ("cpu pass", "cpu")):
            r = self.got[label]
            self.assertEqual((r["verdict"], r["outcome"]), ("PASS", "PASS"), r)
            self.assertEqual(r["metrics"]["backendEffective"], effective)
            self.assertIs(r["metrics"]["lookAssistOn"], True)
            self.assertIs(r["metrics"]["clipBound"], True)

    def test_every_committed_criterion_names_a_metric_the_reader_writes(self) -> None:
        metrics = self.got["auto pass"]["metrics"]
        for name in SESSION_LEGS:
            for role, per_backend in leg(name)["criteria"].items():
                for c in next(iter(per_backend.values())):
                    self.assertIn(c["metric"], metrics, f"{name} {role}: {c}")

    def test_a_setting_that_resolved_to_something_else_fails(self) -> None:
        for label in ("auto effective cpu", "auto applied none", "auto probe suppressed", "auto probe timed out", "auto stale", "cpu effective cuda", "cpu seeded auto"):
            with self.subTest(case=label):
                self.verdict(label, "FAIL")

    def test_an_undecidable_backend_record_is_invalid(self) -> None:
        for label, reason in (("unmanaged automation run", "BACKEND_START_UNMANAGED"), ("unmanaged gpu env", "BACKEND_START_UNMANAGED"),
                              ("unmanaged gpu flag", "BACKEND_START_UNMANAGED"), ("backend line absent", "BACKEND_LINE_ABSENT"),
                              ("two backend lines", "BACKEND_LINE_AMBIGUOUS"), ("backend field repeated", "BACKEND_LINE_AMBIGUOUS"),
                              ("backend changed mid-session", "BACKEND_CHANGED_MID_SESSION")):
            with self.subTest(case=label):
                self.verdict(label, "INVALID", reason)

    def test_an_undecidable_session_is_invalid(self) -> None:
        for label, reason in (("clip report absent", "CLIP_REPORT_ABSENT"), ("two clip reports", "CLIP_REPORT_AMBIGUOUS"), ("clip not bound", "CLIP_NOT_BOUND"),
                              ("empty pipeline", "PIPELINE_UNREADABLE"), ("error line", "AUTO_SESSION_ERROR"), ("no clips", "AUTO_SESSION_ERROR"),
                              ("timeout line", "AUTO_SESSION_TIMEOUT"), ("summary absent", "SUMMARY_ABSENT"), ("no thumbnail", "VISUAL_EVIDENCE_ABSENT"),
                              ("exit unknown", "APP_EXIT_UNKNOWN"), ("exit contradicts summary", "APP_EXIT_CONTRADICTS_SUMMARY")):
            with self.subTest(case=label):
                self.verdict(label, "INVALID", reason)

    def test_look_assist_on_is_proven_from_the_run_log_or_the_leg_is_invalid(self) -> None:
        for label in ("look assist landed 0/1", "look assist landed absent", "graded thumbnails 0/1", "graded thumbnails absent", "empty look"):
            with self.subTest(case=label):
                self.verdict(label, "INVALID", "LOOK_ASSIST_NOT_PROVEN_ON" if "absent" not in label else None)

    def test_the_owner_shape_and_the_pipeline_backend_fail_closed(self) -> None:
        for label in ("fallback", "not full screen", "zero source frames", "auto pipeline on cpu", "cpu pipeline on cuda", "clips tested 2", "summary fallbacks",
                      "summary zero source frames"):
            with self.subTest(case=label):
                self.verdict(label, "FAIL")


if __name__ == "__main__":
    unittest.main()
