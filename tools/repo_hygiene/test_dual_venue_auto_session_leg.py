"""PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1: the auto-session leg (legType "auto-session") and this card's legset.

A speed or look leg runs the app with --gui-smoke-playback and an export leg runs its headless batch, so on neither is main.cpp's normal_gui true and
playback_backend::applyAtStartup never runs: no such leg can show the Playback Backend setting's Auto default resolving. The auto-session leg runs the app's own auto-session smoke instead, on a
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
    run_pwsh,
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
    # r4 (adversary-fb9fd8e3 A1): the app's own format (PlaybackBackend.cpp: probe_ms .arg(probe.ms, 0, 'f', 3); probeToken(NotProbed) = "notprobed")
    "auto": 'playback_backend setting=auto stale=0 probe=usable probe_ms=14.000 effective=cuda applied=backend reason="cuda usable"',
    "cpu": 'playback_backend setting=cpu stale=0 probe=notprobed probe_ms=0.000 effective=cpu applied=none reason="setting cpu"',
}
# r7 (adversary-4573fab7 A5): the app's own field (PlaybackInfoLabelPolicy.h pipelineField, separator " · "; badges from MainWindowGpuPreviewPolicy.h)
DOT = " · "
PIPELINE = {"auto": f"CUDA (Auto): GPU Tex NR processing{DOT}GPU display", "cpu": f"CPU: CPU processing{DOT}CPU display"}
# r8 (adversary-79f89c23 A1): the app's next field is the scale word (PlaybackInfoLabelPolicy.h compose: pipeline, scale, debayer; Toggles.scale defaults on),
# and the owner shape plays scale 1, so the honest field carries " · Full"; a field without it no longer proves the owner shape
FULL = f"{DOT}Full"


def clip_report(token: str, **over: str) -> str:
    # look= is the status label the app shows (LookLabelPolicy.h text(): "Look: " + flavorDisplayName(flavor)), so a cinematic session reads "Look: Cinematic"
    f = {"row": "0", "clip": CLIP, "look": '"Look: Cinematic"', "fallback": "0", "fullscreen": "1", "landed_session_clips": "1/1", "graded_thumbnails": "1/1",
         "pipeline": f'"{PIPELINE[token]}{FULL}"', "source_frames": "600", "fps": "23.976", "dropped": "0"}
    f.update(over)
    return "auto_session_smoke.clip_report " + " ".join(f"{k}={v}" for k, v in f.items() if v is not None)


def summary(**over: str) -> str:
    # MainWindow.cpp: clips_tested fallbacks total_dropped landed_session_clips=a/n graded_thumbnails=b/n zero_source_frames
    f = {"clips_tested": "1", "fallbacks": "0", "total_dropped": "0", "landed_session_clips": "1/1", "graded_thumbnails": "1/1", "zero_source_frames": "0"}
    f.update(over)
    return "auto_session_smoke.summary " + " ".join(f"{k}={v}" for k, v in f.items() if v is not None)


def begin(**over: str) -> str:
    # MainWindow.cpp: auto_session_smoke.begin dir= imported= target_clips= play_sec= flavor= (dir is the run-local clip view directory, a placeholder here)
    f = {"dir": "C:/run/clipview", "imported": "1", "target_clips": "1", "play_sec": "25", "flavor": "cinematic"}
    f.update(over)
    return "auto_session_smoke.begin " + " ".join(f"{k}={v}" for k, v in f.items() if v is not None)


def run_log(token: str, backend: str | None = "default", report: str | None = "default", summ: str | None = "default", extra: tuple[str, ...] = (),
            start: str | None = "default") -> str:
    lines = [] if start is None else [begin() if start == "default" else start]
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


# r6 (adversary-fb9fd8e3 A5): the source window the reader needs, 23.976 fps (23976 thousandths), so the floor is max(20, ceil(9/10 x 25 x 23.976)) = 540
# source frames (adversary-ff5bdbac A3: the job's claimed clip length never lowers it)
WINDOW_ARGS = "-NativeFpsMilli 23976"
EVIDENCE_CALL = ("Get-DvAutoSessionEvidence -Backend ([string]$c.backend) -LogText ([string]$c.log) -ClipFileName ([string]$c.clip) "
                 f"-AppExitCode $c.exit -ThumbCount ([int]$c.thumbs) -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}")


def run_cases(cases: list[dict]):
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / "cases.json"
        path.write_text(json.dumps(cases), encoding="utf-8")
        return run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json -NoEnumerate\n"
                             f"@($cases | ForEach-Object {{ $c = $_; $e = {EVIDENCE_CALL}; "
                             # (adversary-ddbc1624 A11: a case may force the evidence verdict to probe the outcome rule alone)
                             "if ($c.forceVerdict) { $e = [pscustomobject]@{ verdict = [string]$c.forceVerdict; invalid = @(); failures = @(); metrics = $e.metrics } }; "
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
                self.assertEqual(spec["autoSession"], {"lookFlavor": "cinematic", "nativeFpsMilli": 23976})   # Look Assist ON, cinematic (D4b); r6 (adversary-93f4d3e9 A2): the clip's native fps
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
            # adversary-ddbc1624 A5: a bare string backend is read through @(...) as a one-element list by every consumer, so it is checked too
            "auto as a bare string on a look leg": dict(look, backends="auto"),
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
        # adversary-ddbc1624 A2: the chain refuses a planned auto-session cell at planning, before it queues, probes or claims
        chain_text = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"Get-DvAutoSessionRunRefusal -Spec \$eSpec", chain_text)), 1)
        self.assertLess(chain_text.index("Get-DvAutoSessionRunRefusal -Spec $eSpec"), chain_text.index("$plan.Add([pscustomobject]@{ name = ('{0:00}-{1}-{2}' -f $e.seq"))
        # adversary-ddbc1624 A3: the setting token binds on the leg, chain and batch, so a planned auto cell reaches the typed refusal, never a binding error
        for name, text in (("Invoke-VenueLeg.ps1", leg_text), ("Invoke-VenueChain.ps1", chain_text), ("Invoke-VenueLeaseBatch.ps1", batch_text)):
            # r4 (adversary-fb9fd8e3 A10): case-sensitive, so a spelling that binds is one the set planner's -ceq cell filter selects ('AUTO' is a binding error)
            self.assertIn("[ValidateSet('cuda', 'cpu', 'auto', IgnoreCase = $false)][string]$Backend", text, name)

    def test_r4_adversary_fb9fd8e3_a10_an_uppercase_backend_does_not_bind(self) -> None:
        # (only spellings that fail at binding are invoked: nothing runs; the lowercase token binds, pinned statically above)
        proc, got = run_pwsh_json(f"$r = [ordered]@{{}}; foreach ($b in 'AUTO', 'Cpu') {{ try {{ $null = & '{DV / 'Invoke-VenueLeg.ps1'}' -LegSet playback-backend-auto-proof -PlanOnly -Backend $b -ErrorAction Stop 6>$null; $r[$b] = 'bound' }} "
                                  "catch { $r[$b] = $(if ($_.FullyQualifiedErrorId -like 'ParameterArgumentValidationError*') { 'binding' } else { 'other: ' + ($_.Exception.Message -replace '\\s+', ' ') }) } }; $r | ConvertTo-Json -Compress")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual((got["AUTO"], got["Cpu"]), ("binding", "binding"), got)

    def test_r4_adversary_fb9fd8e3_a2_the_chain_refuses_an_auto_session_leg_on_both_routes_from_the_planned_bytes(self) -> None:
        text = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        # the set route judges the bytes the planner hashed: one read, the planned sha256, an unreadable or unparsable spec refused (never a $null that skips the refusal)
        set_block = text[text.index("foreach ($e in $sp.plan) {"):text.index("} else {", text.index("foreach ($e in $sp.plan) {"))]
        self.assertNotIn("catch { $null }\n        $eAutoRefusal", set_block)
        self.assertIn("if ($eSha -cne [string]$e.specSha256) { Stop-Usage \"DVE_LEG_SPEC_CHANGED", set_block)
        self.assertIn("if ($null -eq $eSpec) { Stop-Usage", set_block)
        self.assertEqual(set_block.count("ReadAllBytes($e.specPath)"), 1)
        self.assertNotIn("ReadAllText($e.specPath)", set_block)
        # the scalar route refuses before the leg is appended to the plan
        scalar = text[text.index("foreach ($ref in $LegSpec) {"):]
        self.assertLess(scalar.index("Get-DvAutoSessionRunRefusal -Spec $sSpec"), scalar.index("$plan.Add("))
        self.assertIn("$sSpec = try { $specText | ConvertFrom-Json", scalar)

    def test_r4_adversary_fb9fd8e3_a4_the_window_is_bounded_on_both_sides(self) -> None:
        good = leg("m16-1243-backend-auto-session-fullscreen-s1")
        got = self.shape({"p1": dict(good, playSeconds=1), "p19": dict(good, playSeconds=19), "p121": dict(good, playSeconds=121), "p25.5": dict(good, playSeconds=25.5),
                          "absent": {k: v for k, v in good.items() if k != "playSeconds"}, "p20": dict(good, playSeconds=20), "p120": dict(good, playSeconds=120)})
        for label in ("p1", "p19", "p121", "p25.5", "absent"):
            with self.subTest(case=label):
                self.assertIn("playSeconds", str(got[label]["shape"]), got[label])
        for label in ("p20", "p120"):
            with self.subTest(case=label):
                self.assertIsNone(got[label]["shape"], got[label])
        # sibling (leg-spec.schema.json's auto-session rule): the schema bounds the same window
        import jsonschema
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        for value, ok in ((19, False), (20, True), (120, True), (121, False)):
            with self.subTest(schema_play_seconds=value):
                if ok:
                    jsonschema.validate(dict(good, playSeconds=value), schema)
                else:
                    with self.assertRaises(jsonschema.ValidationError):
                        jsonschema.validate(dict(good, playSeconds=value), schema)

    def test_r4_adversary_fb9fd8e3_a9_a_hashed_record_with_a_repeated_member_is_refused(self) -> None:
        rows = {"dup": '{"schema":"mlv-app/dual-venue-um-run/v1","exitCode":9,"exitCode":0,"resultToken":"AUTO_SESSION_TIMEOUT","resultToken":"AUTO_SESSION_CAPTURED"}',
                "dup case": '{"exitCode":0,"ExitCode":9}', "nested dup": '{"a":{"b":1,"b":2}}', "not json": '{"a":', "array": '[1]',
                "clean": '{"schema":"mlv-app/dual-venue-um-run/v1","exitCode":0,"resultToken":"AUTO_SESSION_CAPTURED"}'}
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "rows.json"
            path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json("$rows = Get-Content -Raw -LiteralPath $env:DVE_ROWS -Encoding utf8 | ConvertFrom-Json; $m = Get-Module DualVenueRunner; $o = [ordered]@{}\n"
                                      "foreach ($p in $rows.PSObject.Properties) { $r = & $m { param($t) ConvertFrom-DvAutoSessionJsonStrict -Text $t -Name 'um-run.json' } $p.Value; "
                                      "$o[$p.Name] = [ordered]@{ problem = $r.problem; exitCode = $(if ($null -ne $r.value) { $r.value.exitCode } else { $null }) } }; $o | ConvertTo-Json -Compress", DVE_ROWS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for label in ("dup", "dup case", "nested dup", "not json", "array"):
            with self.subTest(case=label):
                self.assertTrue(str(got[label]["problem"]).startswith("EVIDENCE_UNPARSABLE: um-run.json"), got[label])
        self.assertEqual((got["clean"]["problem"], got["clean"]["exitCode"]), (None, 0), got["clean"])
        # both hashed JSON records of the auto-session receipt branch go through the strict parse
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        start = text.index("function Test-DvAutoSessionReceiptValid {")
        body = text[start:text.index("\nfunction ", start + 10)]
        # r7 (adversary-4573fab7 A6): and the offline contract spec, the third hashed JSON the branch reads
        self.assertEqual(body.count("ConvertFrom-DvAutoSessionJsonStrict -Text"), 3, "um-run.json, summary.json and the offline leg spec")
        self.assertNotIn("ConvertFrom-Json -NoEnumerate -ErrorAction Stop } catch { $Invalid.Add('EVIDENCE_UNPARSABLE: um-run.json", body)

    def test_r4_adversary_fb9fd8e3_a12_the_nonzero_terminal_needs_a_nonzero_app_exit(self) -> None:
        cases = {
            # the adversary's input: a short session (source_frames 19, a FAIL) with app exit 0 under AUTO_SESSION_EXIT_NONZERO
            "short session exit 0": {"log": run_log("auto", report=clip_report("auto", source_frames="19")), "exit": 0},
            # control: zero source frames, app exit 2 (the app's own rule) is the product FAIL the terminal names
            "zero source frames exit 2": {"log": run_log("auto", report=clip_report("auto", source_frames="0"), summ=summary(zero_source_frames="1")), "exit": 2},
        }
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cs = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json; $o = [ordered]@{}\n"
                                      "foreach ($p in $cs.PSObject.Properties) { $c = $p.Value; $e = Get-DvAutoSessionEvidence -Backend 'auto' -LogText ([string]$c.log) -ClipFileName 'CLIPVIEW_A' "
                                      f"-AppExitCode $c.exit -ThumbCount 1 -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}; $r = Get-DvAutoSessionOutcome -ResultToken 'AUTO_SESSION_EXIT_NONZERO' -ExitCode 1 -Evidence $e -Criteria @(); "
                                      "$o[$p.Name] = [ordered]@{ verdict = $e.verdict; outcome = $r.outcome; detail = $r.detail } }; $o | ConvertTo-Json -Compress", DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(got["short session exit 0"]["verdict"], "FAIL", got)
        self.assertEqual(got["short session exit 0"]["outcome"], "INVALID", got)
        self.assertIn("contradicts the run", got["short session exit 0"]["detail"])
        self.assertEqual((got["zero source frames exit 2"]["verdict"], got["zero source frames exit 2"]["outcome"]), ("FAIL", "FAIL"), got)

    def test_r4_adversary_fb9fd8e3_a8_the_receipt_token_must_be_one_of_the_contract_specs_backends(self) -> None:
        # Test-DvAutoSessionReceiptValid with the committed Auto-only spec as the offline contract and a 'cpu' receipt: BACKEND_MISMATCH, whatever the evidence
        spec_bytes = (DV / "legs" / "m16-1243-backend-auto-session-fullscreen-s1.json").read_bytes()
        with tempfile.TemporaryDirectory() as d:
            sp = Path(d) / "spec.bin"
            sp.write_bytes(spec_bytes)
            proc, got = run_pwsh_json("$m = Get-Module DualVenueRunner; $bytes = [IO.File]::ReadAllBytes($env:DVE_SPEC); $o = [ordered]@{}\n"
                                      "foreach ($b in 'cpu', 'auto') { $o[$b] = & $m { param($bytes, $b) $inv = [System.Collections.Generic.List[string]]::new(); $inc = [System.Collections.Generic.List[string]]::new(); "
                                      "$rcpt = [pscustomobject]@{ autoSession = [pscustomobject]@{}; subject = [pscustomobject]@{ backend = $b; legSpecSha256 = (Get-DvLegSpecSha256 $bytes) }; evidence = [pscustomobject]@{}; venue = [pscustomobject]@{ name = 'x'; role = 'acceptance' } }; "
                                      "$null = Test-DvAutoSessionReceiptValid -Receipt $rcpt -Production $false -CommittedSpec $null -AllowOffline $true -OfflineLegSpecBytes $bytes -EvidenceDir '' -Invalid $inv -Incomplete $inc -Unbound @() -Outcome 'PASS' -Mode 'offline-test'; "
                                      "@($inv | Where-Object { $_.StartsWith('BACKEND_MISMATCH') }) } $bytes $b }; $o | ConvertTo-Json -Compress -Depth 4", DVE_SPEC=str(sp))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertTrue(any("not one of the leg spec's backends" in x for x in (got["cpu"] if isinstance(got["cpu"], list) else [got["cpu"]])), got)
        self.assertFalse(got["auto"], got)

    def test_adversary_ddbc1624_a10_the_receipt_branch_reads_each_file_once_and_never_throws_on_a_read(self) -> None:
        """A10: a hashed file that cannot be read is a typed INCOMPLETE, and um-run.json is parsed from the very bytes it was hashed from (no second read)."""
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        start = text.index("function Test-DvAutoSessionReceiptValid {")
        body = text[start:text.index("\nfunction ", start + 10)]
        reads = [ln for ln in body.splitlines() if "ReadAllBytes(" in ln or "OpenRead(" in ln]
        self.assertGreaterEqual(len(reads), 2, reads)
        for ln in reads:
            self.assertIn("try {", ln, f"an unguarded read in the auto-session receipt branch: {ln.strip()}")
        self.assertNotIn("Get-DvSha256OfFile", body, "um-run.json must be hashed from the bytes that are parsed, not re-read")
        self.assertIn("EVIDENCE_UNREADABLE", body)

    def test_r4_a10_class_no_function_hashes_a_file_and_then_reads_it_again(self) -> None:
        """r4 (A10 class sweep, hash-then-reread): no function of the module hashes a path with Get-DvSha256OfFile (one open) and then reads the SAME path
        again (ReadAllBytes / ReadAllText / OpenRead): bytes swapped between the two reads would be parsed unhashed. The export receipt branch did this with
        um-run.json (Test-DvExportReceiptValid); the auto-session branch was fixed in r2."""
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        starts = [m.start() for m in re.finditer(r"(?m)^function [A-Za-z0-9-]+", text)] + [len(text)]
        hits = []
        for a, b in zip(starts, starts[1:]):
            body = text[a:b]
            name = body.split(None, 2)[1].split("(")[0].split("{")[0]
            for var in sorted(set(re.findall(r"Get-DvSha256OfFile \$([A-Za-z0-9_.]+)", body))):
                if re.search(r"(?:ReadAllBytes|ReadAllText|OpenRead)\(\$" + re.escape(var) + r"\)", body):
                    hits.append(f"{name}: ${var}")
        self.assertEqual(hits, [], "a function hashes a file and then re-reads it; hash the bytes it parses (Get-DvSha256OfBytes)")
        # the export branch hashes um-run.json from the bytes it parses, read once
        start = text.index("function Test-DvExportReceiptValid {")
        body = text[start:text.index("\nfunction ", start + 10)]
        self.assertEqual(len(re.findall(r"ReadAllBytes\(\$umFile\)", body)), 1, "um-run.json is read exactly once in the export receipt branch")
        self.assertIn("Get-DvSha256OfBytes $umBytes", body)

    def test_adversary_ddbc1624_a4_the_planner_refuses_an_auto_session_spec_off_its_shape(self) -> None:
        good = leg("m16-1243-backend-auto-session-fullscreen-s1")
        name = good["legId"]
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "legs").mkdir()
            (root / "legsets").mkdir()
            cases = {"control": good, "route token, scale 2, windowed": dict(good, backends=["cuda"], scaleFactor=2, displayMode="windowed")}
            out = {}
            for label, spec in cases.items():
                (root / "legs" / f"{name}.json").write_text(json.dumps(spec), encoding="utf-8", newline="")
                (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "auto-x", "card": CARD, "clipId": "M16-1243",
                                                                     "legs": [f"legs/{name}.json"]}), encoding="utf-8")
                proc, got = run_pwsh_json(f"Import-Module '{DV / 'VenueChain.psm1'}' -Function Get-VenuePlannedLegType -DisableNameChecking\n"
                                          f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1; [ordered]@{{ refused = $false; cells = @($p.cells | ForEach-Object {{ $_.cellId }}); message = '' }} | ConvertTo-Json -Compress }} "
                                          "catch { [ordered]@{ refused = $true; cells = @(); message = [string]$_.Exception.Message } | ConvertTo-Json -Compress }")
                self.assertIsNotNone(got, proc.stdout + proc.stderr)
                out[label] = got
        self.assertEqual((out["control"]["refused"], out["control"]["cells"]), (False, ["auto-auto-session-s1"]), out)
        self.assertTrue(out["route token, scale 2, windowed"]["refused"], out)
        self.assertIn("is not a valid auto-session leg", out["route token, scale 2, windowed"]["message"])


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
            "auto effective cpu": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=unavailable probe_ms=9.000 effective=cpu applied=none reason="cuda unavailable"')),
            "auto applied none": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=usable probe_ms=9.000 effective=cuda applied=none reason="cuda usable"')),
            "auto probe suppressed": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=suppressed probe_ms=0.000 effective=cpu applied=none reason="probe suppressed"')),
            "auto probe timed out": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=notprobed probe_ms=5000.000 effective=cpu applied=none reason="probe timed out"')),
            "auto stale": case("auto", run_log("auto", backend='playback_backend setting=auto stale=1 probe=usable probe_ms=9.000 effective=cuda applied=backend reason="cuda usable"')),
            "cpu effective cuda": case("cpu", run_log("cpu", backend='playback_backend setting=cpu stale=0 probe=usable probe_ms=9.000 effective=cuda applied=backend reason="cuda usable"')),
            "cpu seeded auto": case("cpu", run_log("cpu", backend=BACKEND_LINE["auto"])),
            # ---- 1d: INVALID (the evidence cannot decide)
            "unmanaged automation run": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=notprobed probe_ms=0.000 effective=unmanaged applied=none reason="automation run"')),
            "unmanaged gpu env": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=notprobed probe_ms=0.000 effective=unmanaged applied=none reason="gpu backend set in the environment"')),
            "unmanaged gpu flag": case("auto", run_log("auto", backend='playback_backend setting=auto stale=0 probe=notprobed probe_ms=0.000 effective=unmanaged applied=none reason="gpu flag on the command line"')),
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
            # r7 (adversary-4573fab7 A7): the summary is the app's tally of the one clip report, so each FAIL row carries the coherent pair the app writes
            "fallback": case("auto", run_log("auto", report=clip_report("auto", fallback="1"), summ=summary(fallbacks="1"))),
            "not full screen": case("auto", run_log("auto", report=clip_report("auto", fullscreen="0"))),
            "zero source frames": case("auto", run_log("auto", report=clip_report("auto", source_frames="0"), summ=summary(zero_source_frames="1")), exit_code=2),
            "auto pipeline on cpu": case("auto", run_log("auto", report=clip_report("auto", pipeline=f'"CPU (Auto: cuda unavailable): CPU processing{DOT}CPU display{FULL}"'))),
            "cpu pipeline on cuda": case("cpu", run_log("cpu", report=clip_report("cpu", pipeline=f'"CUDA (Auto): GPU Tex NR processing{DOT}GPU display{FULL}"'))),
            # r7 (adversary-4573fab7 A5): a badge the app never writes, or no display half, names no backend
            "A5 unknown cuda badge": case("auto", run_log("auto", report=clip_report("auto", pipeline='"CUDA (Auto): GPU nonsense processing"'))),
            "A5 unknown cpu badge": case("cpu", run_log("cpu", report=clip_report("cpu", pipeline='"CPU: CPU nonsense processing"'))),
            "A5 cuda badge without display": case("auto", run_log("auto", report=clip_report("auto", pipeline='"CUDA (Auto): GPU Tex NR processing"'))),
            "clips tested 2": case("auto", run_log("auto", summ=summary(clips_tested="2"))),
            "summary fallbacks": case("auto", run_log("auto", report=clip_report("auto", fallback="1"), summ=summary(fallbacks="1"))),
            "summary zero source frames": case("auto", run_log("auto", report=clip_report("auto", source_frames="-1"), summ=summary(zero_source_frames="1")), exit_code=2),
            # ---- adversary-ddbc1624 rows (r2 fix iteration 1)
            # A6: the session start binds the leg (one begin, imported/target 1, play_sec = playSeconds, flavor = lookFlavor)
            "A6 begin absent": case("auto", run_log("auto", start=None)),
            "A6 begin play_sec 1": case("auto", run_log("auto", start=begin(play_sec="1"))),
            "A6 begin flavor classic": case("auto", run_log("auto", start=begin(flavor="classic"))),
            "A6 begin imported 2": case("auto", run_log("auto", start=begin(imported="2"))),
            "A6 two begins": case("auto", run_log("auto", extra=(begin(),))),
            # A7: fields are consumed whole and the Qt location suffix is ignored
            "A7 reason with trailing garbage": case("auto", run_log("auto", backend=BACKEND_LINE["auto"].replace('"cuda usable"', '"cuda usable"garbage'))),
            "A7 clip with trailing quote": case("auto", run_log("auto", report=clip_report("auto", clip=f'{CLIP}"OTHER"'))),
            "A7 probe_ms garbage": case("auto", run_log("auto", backend=BACKEND_LINE["auto"].replace("probe_ms=14.000", "probe_ms=garbage"))),
            "A7 bare pipeline prefix": case("auto", run_log("auto", report=clip_report("auto", pipeline='"CUDA (Auto): "'))),
            # (the clip_report line carries the adversary's legal location suffix as its ONE suffix, as the app's log line does)
            "A7 location suffix control": case("auto", "\n".join([rec(BACKEND_LINE["auto"], 0), rec(begin(), 1),
                                                                   "[2026-12-13T03:00:02.000Z] [info] [main] " + clip_report("auto") + " (C:/rig source_frames=0/qt/MainWindow.cpp:32120)",
                                                                   rec(summary(), 3)]) + "\n"),
            # A8: exit 2 exactly when zero_source_frames > 0, else 0; anything else contradicts the summary
            "A8 exit 2 with clean summary and a fullscreen failure": case("auto", run_log("auto", report=clip_report("auto", fullscreen="0")), exit_code=2),
            "A8 exit 0 with zero source frames": case("auto", run_log("auto", report=clip_report("auto", source_frames="0"), summ=summary(zero_source_frames="1")), exit_code=0),
            # A9: the summary's final grade ratios must be 1/1 too
            "A9 summary graded 0/1": case("auto", run_log("auto", summ=summary(graded_thumbnails="0/1"))),
            "A9 summary landed 0/1": case("auto", run_log("auto", summ=summary(landed_session_clips="0/1"))),
            "A9 summary grades absent": case("auto", run_log("auto", summ=summary(landed_session_clips=None, graded_thumbnails=None))),
            # A11: only an explicit PASS verdict reaches the criteria
            "A11 unknown verdict": dict(case("auto", run_log("auto")), forceVerdict="UNKNOWN"),
            # ---- r3: the rest of adversary-ddbc1624 A6 (the look label is the leg's flavor; source_frames meets the 20-frame floor)
            "A6r look label classic": case("auto", run_log("auto", report=clip_report("auto", look='"Look: Classic"'))),
            "A6r look label without the Look prefix": case("auto", run_log("auto", report=clip_report("auto", look='"Cinematic"'))),
            "A6r look label off": case("auto", run_log("auto", report=clip_report("auto", look='"Look: Off"'))),
            "A6r look label baseline while not fallen back": case("auto", run_log("auto", report=clip_report("auto", look='"Look: Baseline"'))),
            "A6r fallback control": case("auto", run_log("auto", report=clip_report("auto", fallback="1", look='"Look: Baseline (fallback)"'), summ=summary(fallbacks="1"))),
            "A6r source frames 1": case("auto", run_log("auto", report=clip_report("auto", source_frames="1"))),
            "A6r source frames 19": case("auto", run_log("auto", report=clip_report("auto", source_frames="19"))),
            "A6r source frames 20": case("auto", run_log("auto", report=clip_report("auto", source_frames="20"))),
            "A6r cpu look label classic": case("cpu", run_log("cpu", report=clip_report("cpu", look='"Look: Classic"'))),
            # the adversary's input verbatim: begin play_sec=1 flavor=classic, look "Look: Classic", source_frames=1, exit 0, one thumbnail
            "A6r adversary input": case("auto", run_log("auto", start=begin(dir="C:\\clipview", play_sec="1", flavor="classic"),
                                                        report=clip_report("auto", look='"Look: Classic"', source_frames="1"))),
            # ---- r4: adversary-fb9fd8e3 rows
            # A1: the app writes probe_ms with three decimals (the PASS premises above now use that format); an integer is not the app's record
            "A1r cpu notprobed 0.000": case("cpu", run_log("cpu", backend='playback_backend setting=cpu stale=0 probe=notprobed probe_ms=0.000 effective=cpu applied=none reason="setting cpu"')),
            "A1r integer probe_ms": case("auto", run_log("auto", backend=BACKEND_LINE["auto"].replace("probe_ms=14.000", "probe_ms=14"))),
            # A3: a Qt location whose path holds parentheses and a key=value text is cut whole; it never supplies a field
            "A3r paren location supplies source_frames": case("auto", "\n".join([rec(BACKEND_LINE["auto"], 0), rec(begin(), 1),
                "[2026-12-13T03:00:02.000Z] [info] [main] " + clip_report("auto", source_frames=None) + " (C:/build (Qt)/rig source_frames=600 qt/MainWindow.cpp:32120)",
                rec(summary(), 3)]) + "\n"),
            "A3r paren location honest companion": case("auto", "\n".join([rec(BACKEND_LINE["auto"], 0), rec(begin(), 1),
                "[2026-12-13T03:00:02.000Z] [info] [main] " + clip_report("auto") + " (C:/build (Qt)/rig source_frames=600 qt/MainWindow.cpp:32120)",
                rec(summary(), 3)]) + "\n"),
            # A13: the CUDA (Auto) label over a CPU-processed, CPU-displayed session names no CUDA backend
            "A13r auto label over cpu processing": case("auto", run_log("auto", report=clip_report("auto", pipeline=f'"CUDA (Auto): CPU processing{DOT}CPU display{FULL}"'))),
            "A13r cpu label over gpu processing": case("cpu", run_log("cpu", report=clip_report("cpu", pipeline=f'"CPU: GPU Tex NR processing{DOT}GPU display{FULL}"'))),
            "A13r auto label gpu badge with qualifier control": case("auto", run_log("auto", report=clip_report("auto", pipeline=f'"CUDA (Auto): GPU RB processing - scopes active{DOT}GPU display{FULL}"'))),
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

    def test_adversary_ddbc1624_rows_fail_closed(self) -> None:
        for label, reason in (("A6 begin absent", "SESSION_UNBOUND"), ("A6 begin play_sec 1", "SESSION_UNBOUND"), ("A6 begin flavor classic", "SESSION_UNBOUND"),
                              ("A6 begin imported 2", "SESSION_UNBOUND"), ("A6 two begins", "SESSION_UNBOUND"),
                              ("A7 reason with trailing garbage", "BACKEND_LINE_UNREADABLE"), ("A7 clip with trailing quote", "CLIP_REPORT_UNREADABLE"),
                              ("A7 probe_ms garbage", "BACKEND_LINE_UNREADABLE"),
                              ("A8 exit 2 with clean summary and a fullscreen failure", "APP_EXIT_CONTRADICTS_SUMMARY"),
                              ("A8 exit 0 with zero source frames", "APP_EXIT_CONTRADICTS_SUMMARY"),
                              ("A9 summary graded 0/1", "LOOK_ASSIST_NOT_PROVEN_ON"), ("A9 summary landed 0/1", "LOOK_ASSIST_NOT_PROVEN_ON"),
                              ("A9 summary grades absent", "LOOK_ASSIST_NOT_PROVEN_ON")):
            with self.subTest(case=label):
                self.verdict(label, "INVALID", reason)
        with self.subTest(case="A7 bare pipeline prefix"):
            self.verdict("A7 bare pipeline prefix", "FAIL")
        with self.subTest(case="A7 location suffix control"):
            r = self.got["A7 location suffix control"]
            self.assertEqual((r["verdict"], r["outcome"]), ("PASS", "PASS"), r)
            self.assertEqual(r["metrics"]["clipReportSourceFrames"], 600, r)
        with self.subTest(case="A11 unknown verdict"):
            self.assertEqual(self.got["A11 unknown verdict"]["outcome"], "INVALID", self.got["A11 unknown verdict"])

    def test_r3_the_look_label_is_the_legs_flavor_and_source_frames_meet_the_floor(self) -> None:
        # adversary-ddbc1624 A6 (rest): a non-empty look label is not enough; it must be the label the app shows for the leg's flavor
        for label in ("A6r look label classic", "A6r look label without the Look prefix", "A6r look label off", "A6r look label baseline while not fallen back",
                      "A6r cpu look label classic"):
            with self.subTest(case=label):
                self.verdict(label, "INVALID", "LOOK_LABEL_NOT_FLAVOR")
        with self.subTest(case="A6r fallback control"):
            # a session that fell back shows the baseline label: that is the product FAIL (fallback), not an unreadable label
            self.verdict("A6r fallback control", "FAIL", "fallback=1")
        # r6 (adversary-fb9fd8e3 A5): 20 source frames meets the absolute floor but not the requested window (540 at 25 s x 23.976 fps), so it FAILs too
        for label in ("A6r source frames 1", "A6r source frames 19", "A6r source frames 20"):
            with self.subTest(case=label):
                self.verdict(label, "FAIL", "is under the required 540 source frames")
        with self.subTest(case="A6r adversary input"):
            r = self.got["A6r adversary input"]
            self.assertEqual(r["verdict"], "INVALID", r)
            self.assertNotEqual(r["outcome"], "PASS", r)
            for reason in ("SESSION_UNBOUND", "LOOK_LABEL_NOT_FLAVOR"):
                self.assertTrue(any(reason in x for x in r["invalid"]), f"no {reason} in {r}")

    def test_r3_the_committed_source_frames_criterion_is_the_reader_floor(self) -> None:
        # adversary-ddbc1624 A6 siblings (both specs' acceptance and supplementary rows): the committed criterion repeats the reader's floor, never "> 0"
        for name, token in SESSION_LEGS.items():
            for role in ("acceptance", "supplementary"):
                with self.subTest(leg=name, role=role):
                    rows = [c for c in leg(name)["criteria"][role][token] if c["metric"] == "clipReportSourceFrames"]
                    self.assertEqual(rows, [{"metric": "clipReportSourceFrames", "op": "ge", "value": 20}])

    def test_r3_the_auto_session_block_compares_spec_and_receipt_tokens_ordinally(self) -> None:
        # r3 (PREV fast-suites FAIL ResidueR2SiblingReaderTests, DualVenueRunner.psm1 `$Outcome -cin @('PASS', 'FAIL')`) and its siblings in this card's block (the
        # autoSession field names and the autoSession.files names a receipt carries): no -cin / -cnotin, every membership test goes through Test-DvOrdinalIn
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        start = text.index("# PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1: the AUTO-SESSION leg")
        end = text.index("\nfunction ", text.index("function Test-DvAutoSessionReceiptValid") + 1)
        self.assertEqual(re.findall(r"-c(?:not)?in\b[^\n]{0,60}", text[start:end]), [])

    def test_r4_adversary_fb9fd8e3_reader_rows(self) -> None:
        # A1: the app's own record format passes on both arms; an integer probe_ms is not the app's record
        for label in ("auto pass", "cpu pass", "A1r cpu notprobed 0.000"):
            with self.subTest(case=label):
                r = self.got[label]
                self.assertEqual((r["verdict"], r["outcome"]), ("PASS", "PASS"), r)
        with self.subTest(case="A1r integer probe_ms"):
            self.verdict("A1r integer probe_ms", "INVALID", "BACKEND_LINE_UNREADABLE")
        # A3: the location's source_frames text never stands in for the body field, and the honest record is not made ambiguous by it
        with self.subTest(case="A3r paren location supplies source_frames"):
            self.verdict("A3r paren location supplies source_frames", "INVALID", "CLIP_REPORT_UNREADABLE: the clip_report has no source_frames")
        with self.subTest(case="A3r paren location honest companion"):
            r = self.got["A3r paren location honest companion"]
            self.assertEqual((r["verdict"], r["outcome"]), ("PASS", "PASS"), r)
            self.assertEqual(r["metrics"]["clipReportSourceFrames"], 600, r)
        # A13: the backend is read from the label AND the processing badge
        for label in ("A13r auto label over cpu processing", "A13r cpu label over gpu processing"):
            with self.subTest(case=label):
                self.verdict(label, "FAIL", "the pipeline field names another backend")
        with self.subTest(case="A13r auto label gpu badge with qualifier control"):
            r = self.got["A13r auto label gpu badge with qualifier control"]
            self.assertEqual((r["verdict"], r["metrics"]["pipelineBackend"]), ("PASS", "cuda"), r)

    def test_the_owner_shape_and_the_pipeline_backend_fail_closed(self) -> None:
        for label in ("fallback", "not full screen", "zero source frames", "auto pipeline on cpu", "cpu pipeline on cuda", "clips tested 2", "summary fallbacks",
                      "summary zero source frames", "A5 unknown cuda badge", "A5 unknown cpu badge", "A5 cuda badge without display"):
            with self.subTest(case=label):
                self.verdict(label, "FAIL")


# --- r6: adversary-fb9fd8e3 A5 (source window), A6 (settings store) and A7 (clip view and thumbnail binding) ----------------------------------------
CLIP_ID = "M16-1243"
VIEW = f"{CLIP_ID}.VIEW"     # synthetic run-local clip view name: the leg's clipId, a dot and a placeholder extension (never an owner clip file name)
THUMB = f"thumbs/thumb_00_{CLIP_ID}.png"


def png_1x1() -> bytes:
    import struct
    import zlib

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(b"\x00\xff\x00\x00"))
            + chunk(b"IEND", b""))


def required_frames_oracle(play: int, fps_milli: int) -> int:
    """max(20, ceil(9/10 x play x fps)) with fps = fps_milli / 1000, in exact rationals (adversary-ff5bdbac A3: no clip-length term)."""
    from fractions import Fraction
    import math
    return max(20, math.ceil(Fraction(9, 10) * Fraction(play * fps_milli, 1000)))


SEED = {"auto": "", "cpu": "[Playback]\nBackend=cpu\n"}
AFTER = {"auto": "[Playback]\nBackend=auto\n", "cpu": "[Playback]\nBackend=cpu\n"}


def receipt_case(token: str, **over) -> dict:
    summ = {"schema": "auto-session-job.v1", "legType": "auto-session", "clipId": CLIP_ID, "backend": token, "declaredVenue": "bachelor", "venue": "bachelor",
            "buildManifestSha256": "a" * 64, "result": "AUTO_SESSION_CAPTURED", "lookFlavor": "cinematic", "appArguments": [],
            "settingsSeed": "cpu" if token == "cpu" else "", "clipViewName": VIEW, "appExitCode": 0, "nativeFpsMilli": 23976, "clipFrameCount": 1200}
    summ.update(over.pop("summary", {}))
    for k in over.pop("drop", ()):
        summ.pop(k, None)
    c = {"backend": token, "summary": summ, "log": run_log(token, report=clip_report(token, clip=over.pop("clip", VIEW), **over.pop("report", {}))),
         "seed": SEED[token], "after": AFTER[token], "thumbs": [THUMB], "unlisted": [], "outcome": "PASS", "subjectFlavor": "cinematic",
         "um": {"schema": "mlv-app/dual-venue-um-run/v1", "exitCode": 0, "resultToken": "AUTO_SESSION_CAPTURED"}}
    c.update(over)
    return c


RECEIPT_CALL = r"""
$m = Get-Module DualVenueRunner
$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json -NoEnumerate
$out = [ordered]@{}
foreach ($c in $cases) {
    $out[[string]$c.label] = & $m { param($c)
        $dir = [string]$c.dir
        $specBytes = [IO.File]::ReadAllBytes([string]$c.spec)
        $spec = [Text.Encoding]::UTF8.GetString($specBytes) | ConvertFrom-Json
        $files = [ordered]@{}
        foreach ($n in @($c.listed)) { $files[[string]$n] = Get-DvSha256OfBytes ([IO.File]::ReadAllBytes((Join-Path (Join-Path $dir 'auto-session') ([string]$n -replace '/', '\')))) }
        $sum = Get-Content -Raw -LiteralPath (Join-Path $dir 'auto-session\summary.json') -Encoding utf8 | ConvertFrom-Json
        # the receipt's metrics are the reader's own over the same inputs (a parameter the reader does not take is left out, so the fixture runs on any head)
        $cmd = Get-Command Get-DvAutoSessionEvidence
        $p = @{ Backend = [string]$c.backend; LogText = (Get-Content -Raw -LiteralPath (Join-Path $dir 'auto-session\run.log') -Encoding utf8); ClipFileName = [string]$sum.clipViewName
                AppExitCode = $sum.appExitCode; ThumbCount = [int]$c.boundThumbs; PlaySeconds = $spec.playSeconds; LookFlavor = [string]$spec.autoSession.lookFlavor
                NativeFpsMilli = $spec.autoSession.nativeFpsMilli }
        foreach ($k in @($p.Keys)) { if (-not $cmd.Parameters.ContainsKey($k)) { $p.Remove($k) } }
        $ev = Get-DvAutoSessionEvidence @p
        $rcpt = [pscustomobject]@{
            autoSession = [pscustomobject]@{ files = [pscustomobject]$files; backendLine = $ev.backendLine }
            subject = [pscustomobject]@{ backend = $(if ($null -ne $c.PSObject.Properties['subjectBackend']) { , $c.PSObject.Properties['subjectBackend'].Value } else { [string]$c.backend }); legSpecSha256 = (Get-DvLegSpecSha256 $specBytes); clipId = 'M16-1243'; buildManifestSha256 = ('a' * 64); lookFlavor = [string]$c.subjectFlavor }
            evidence = [pscustomobject]@{ umRunJsonSha256 = (Get-DvSha256OfBytes ([IO.File]::ReadAllBytes((Join-Path $dir 'um-run.json')))) }
            venue = [pscustomobject]@{ name = 'bachelor'; role = 'acceptance' }
            metrics = (ConvertFrom-Json (ConvertTo-Json $ev.metrics -Depth 8 -Compress)) }
        $inv = [System.Collections.Generic.List[string]]::new(); $inc = [System.Collections.Generic.List[string]]::new()
        $r = Test-DvAutoSessionReceiptValid -Receipt $rcpt -Production $false -CommittedSpec $null -AllowOffline $true -OfflineLegSpecBytes $specBytes -EvidenceDir $dir `
            -Invalid $inv -Incomplete $inc -Unbound @() -Outcome ([string]$c.outcome) -Mode 'offline-test'
        [ordered]@{ status = $r.status; reasons = @($r.reasons); evidence = $ev.verdict }
    } $c
}
$out | ConvertTo-Json -Compress -Depth 6
"""


@requires_windows_pwsh
class AutoDefaultVenueProofR6Tests(unittest.TestCase):
    """r6: adversary-fb9fd8e3 A5, A6 and A7, each from the adversary's own input, plus the honest controls."""

    def test_r6_a5_required_source_frames_matches_the_fraction_oracle(self) -> None:
        """A5 property: the reader's floor is max(20, ceil(9/10 x min(playSeconds x nativeFps, clipFrameCount))) for generated inputs, against Fraction."""
        import random
        rng = random.Random(20261214)
        rows = [(25, 23976), (25, 24000), (20, 1000), (120, 1000000), (20, 10000), (20, 1), (25, 1000)]
        rows += [(rng.randint(20, 120), rng.choice([rng.randint(1, 1000000), rng.choice([23976, 24000, 25000, 29970, 30000, 50000, 59940, 60000])])) for _ in range(400)]
        # exact multiples (the ceiling must not round an exact quotient up): 9 x W divisible by 10000
        rows += [(20, 50000), (100, 10000), (40, 25000)]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "rows.json"
            path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json("$rows = Get-Content -Raw -LiteralPath $env:DVE_ROWS -Encoding utf8 | ConvertFrom-Json -NoEnumerate; $m = Get-Module DualVenueRunner\n"
                                      "@($rows | ForEach-Object { $r = $_; & $m { param($r) Get-DvAutoSessionRequiredSourceFrames -PlaySeconds ([long]$r[0]) -NativeFpsMilli ([long]$r[1]) } $r }) "
                                      "| ConvertTo-Json -Compress -AsArray", DVE_ROWS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(len(got), len(rows), got)
        for row, value in zip(rows, got):
            with self.subTest(row=row):
                self.assertEqual(value, required_frames_oracle(*row))
        # out-of-range or non-integer inputs give no floor (the reader fails closed on it)
        bad = [("0", "23976"), ("25", "0"), ("25", "1000001"), ("121", "23976"), ("25", "23976.0"), ("25", "'23976'"), ("25", "$null")]
        script = "$m = Get-Module DualVenueRunner; @(" + ", ".join(
            f"(& $m {{ $v = Get-DvAutoSessionRequiredSourceFrames -PlaySeconds {a} -NativeFpsMilli {b}; $null -eq $v }})" for a, b in bad) + ") | ConvertTo-Json -Compress -AsArray"
        proc, got = run_pwsh_json(script)
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(got, [True] * len(bad), list(zip(bad, got or [])))

    def test_r6_a5_the_reader_floor_is_the_requested_window(self) -> None:
        cases = {
            # the adversary's input: play_sec=25, source_frames=20, 23.976 fps, exit 0, on both arms
            "auto 20 frames": ("auto", "20", "23976"), "cpu 20 frames": ("cpu", "20", "23976"),
            "auto 539 frames": ("auto", "539", "23976"), "auto 540 frames": ("auto", "540", "23976"),
            # adversary-ff5bdbac A3: the reader takes no clip length, so no claimed short clip lowers the floor (r6 first fix took min(window, clip))
            "short clip 90": ("auto", "90", "23976"),
            # the window inputs are unknown or out of range: no PASS
            "fps absent": ("auto", "600", "$null"), "fps zero": ("auto", "600", "0"),
        }
        script = ["$m = Get-Module DualVenueRunner; $o = [ordered]@{}"]
        for label, (tok, frames, fps) in cases.items():
            log = run_log(tok, report=clip_report(tok, source_frames=frames)).replace("'", "''")
            script.append(f"$e = Get-DvAutoSessionEvidence -Backend '{tok}' -LogText '{log}' -ClipFileName 'CLIPVIEW_A' -AppExitCode 0 -ThumbCount 1 -PlaySeconds 25 "
                          f"-LookFlavor 'cinematic' -NativeFpsMilli {fps}; "
                          f"$o['{label}'] = [ordered]@{{ verdict = $e.verdict; reasons = @($e.invalid) + @($e.failures); required = $e.metrics.requiredSourceFrames }}")
        script.append("$o | ConvertTo-Json -Compress -Depth 4")
        proc, got = run_pwsh_json("\n".join(script))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for label in ("auto 20 frames", "cpu 20 frames", "auto 539 frames", "short clip 90"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "FAIL", got[label])
                self.assertTrue(any("is under the required 540 source frames" in x for x in got[label]["reasons"]), got[label])
        self.assertEqual((got["auto 540 frames"]["verdict"], got["auto 540 frames"]["required"]), ("PASS", 540), got["auto 540 frames"])
        for label in ("fps absent", "fps zero"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("SOURCE_WINDOW_UNKNOWN") for x in got[label]["reasons"]), got[label])

    def receipts(self, cases: dict) -> dict:
        png = png_1x1()
        payload = []
        with tempfile.TemporaryDirectory() as d:
            for i, (label, c) in enumerate(cases.items()):
                root = Path(d) / f"c{i}"
                ev = root / "auto-session"
                (ev / "thumbs").mkdir(parents=True)
                (root / "um-run.json").write_text(json.dumps(c["um"]), encoding="utf-8")
                (ev / "summary.json").write_text(json.dumps(c["summary"]), encoding="utf-8")
                (ev / "run.log").write_text(c["log"], encoding="utf-8", newline="")
                listed = ["summary.json", "run.log"]
                for name, text in (("settings-seed.ini", c["seed"]), ("settings-after.ini", c["after"])):
                    if text is not None:
                        (ev / name).write_text(text, encoding="utf-8", newline="")
                        listed.append(name)
                for t in c["thumbs"]:
                    (ev / t).write_bytes(png)
                    listed.append(t)
                listed = [n for n in listed if n not in c["unlisted"]]
                spec = DV / "legs" / ("m16-1243-backend-auto-session-fullscreen-s1.json" if c["backend"] == "auto" else "m16-1243-backend-cpu-session-fullscreen-s1.json")
                if "spec_text" in c:   # r7 (adversary-4573fab7 A6): the exact spec bytes the runner ran (an ambiguous spec, a root array)
                    spec = root / "spec.json"
                    spec.write_text(c["spec_text"], encoding="utf-8", newline="")
                payload.append({"label": label, "dir": str(root), "spec": str(spec), "backend": c["backend"], "listed": listed, "outcome": c["outcome"],
                                "boundThumbs": c.get("boundThumbs", 1), "subjectFlavor": c["subjectFlavor"],
                                **({"subjectBackend": c["subjectBackend"]} if "subjectBackend" in c else {})})
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(payload), encoding="utf-8")
            proc, got = run_pwsh_json(RECEIPT_CALL, DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        return got

    def assert_reason(self, got: dict, label: str, status: str, prefix: str) -> None:
        r = got[label]
        self.assertEqual(r["status"], status, f"{label}: {r}")
        self.assertTrue(any(str(x).startswith(prefix) for x in r["reasons"]), f"{label}: no '{prefix}' in {r}")

    def test_r6_a5_a6_a7_receipt_rows(self) -> None:
        cases = {
            # the honest controls verify on both arms
            "auto control": receipt_case("auto"), "cpu control": receipt_case("cpu"),
            # A6: both settings files listed and hashed, settingsSeed present, the seed INI is the token's, the post-run store holds only the token
            "A6 settings files unlisted, seed absent": receipt_case("auto", unlisted=["settings-seed.ini", "settings-after.ini"], drop=["settingsSeed"]),
            "A6 seed ini unlisted": receipt_case("auto", unlisted=["settings-seed.ini"]),
            "A6 after ini unlisted": receipt_case("cpu", unlisted=["settings-after.ini"]),
            "A6 settingsSeed absent": receipt_case("auto", drop=["settingsSeed"]),
            "A6 auto seed ini holds Backend=auto": receipt_case("auto", seed="[Playback]\nBackend=auto\n"),
            "A6 cpu seed ini contrary": receipt_case("cpu", seed="[Playback]\nBackend=cuda\n"),
            "A6 cpu seed ini empty": receipt_case("cpu", seed=""),
            "A6 cpu seed ini extra key": receipt_case("cpu", seed="[Playback]\nBackend=cpu\nPrefetch=1\n"),
            "A6 cpu seed ini repeated key": receipt_case("cpu", seed="[Playback]\nBackend=cpu\nBackend=cpu\n"),
            "A6 auto after ini contrary": receipt_case("auto", after="[Playback]\nBackend=cuda\n"),
            "A6 cpu after ini lost the setting": receipt_case("cpu", after="[General]\nx=1\n"),
            "A6 after ini unreadable line": receipt_case("auto", after="[Playback]\nBackend\n"),
            "A6 auto after ini without the key control": receipt_case("auto", after="[General]\nx=1\n"),
            # A7: the adversary's input (clip view OTHER, an unrelated row-99 thumbnail) and its single-field variants
            "A7 adversary input": receipt_case("auto", summary={"clipViewName": "OTHER.VIEW"}, clip="OTHER.VIEW", thumbs=["thumbs/thumb_99_UNRELATED.png"], boundThumbs=0),
            "A7 view of another clip": receipt_case("auto", summary={"clipViewName": "OTHER.VIEW"}, clip="OTHER.VIEW"),
            "A7 view without an extension": receipt_case("auto", summary={"clipViewName": CLIP_ID}, clip=CLIP_ID),
            "A7 view with a prefix": receipt_case("auto", summary={"clipViewName": "X" + VIEW}, clip="X" + VIEW),
            "A7 thumbnail of another row": receipt_case("auto", thumbs=["thumbs/thumb_01_M16-1243.png"], boundThumbs=0),
            "A7 thumbnail of another clip": receipt_case("cpu", thumbs=["thumbs/thumb_00_UNRELATED.png"], boundThumbs=0),
            "A7 clip report row 1": receipt_case("auto", report={"row": "1"}),
            # A5 wiring: the receipt branch passes the window to the reader (adversary-93f4d3e9 A2: the spec's native fps; the summary's is not read, so a
            # summary without it still verifies)
            "A5 summary fps absent control": receipt_case("auto", drop=["nativeFpsMilli"]),
            "A5 adversary input as PASS": receipt_case("auto", report={"source_frames": "20"}),
            "A5 adversary input as FAIL control": receipt_case("auto", report={"source_frames": "20"}, outcome="FAIL"),
            # ---- adversary-ff5bdbac (r6 pass 1)
            # A3: a short capture under a summary that claims a 22-frame clip is still under the 540-frame window floor
            "ff A3 claimed short clip": receipt_case("auto", summary={"clipFrameCount": 22}, report={"source_frames": "20"}),
            # A4: QSettings reads INI keys case-insensitively on Windows, so a lowercase spelling is the same key
            "ff A4 lowercase contrary after": receipt_case("auto", after="[playback]\nbackend=cpu\n"),
            "ff A4 lowercase appended after": receipt_case("auto", after="[Playback]\nBackend=auto\n[playback]\nbackend=cpu\n"),
            # A9: the subject's flavor is the spec's
            "ff A9 subject flavor classic": receipt_case("auto", subjectFlavor="classic"),
            # A11: a soft hyphen inside the capture terminal is another token (culture comparison ignores U+00AD)
            "ff A11 soft-hyphen terminal": receipt_case("auto", summary={"result": "AUTO_SESSION_CAPTU­RED"},
                                                       um={"schema": "mlv-app/dual-venue-um-run/v1", "exitCode": 0, "resultToken": "AUTO_SESSION_CAPTU­RED"}),
        }
        got = self.receipts(cases)
        with self.subTest(case="ff A3 claimed short clip"):
            self.assert_reason(got, "ff A3 claimed short clip", "INVALID", "OUTCOME_NOT_DERIVED: the auto-session evidence and the leg's criteria derive FAIL")
        for label in ("ff A4 lowercase contrary after", "ff A4 lowercase appended after"):
            with self.subTest(case=label):
                self.assert_reason(got, label, "INVALID", "AUTO_SESSION_SETTINGS_AFTER_MISMATCH: settings-after.ini")
        with self.subTest(case="ff A9 subject flavor classic"):
            self.assert_reason(got, "ff A9 subject flavor classic", "INVALID", "AUTO_SESSION_SUBJECT_MISMATCH")
        with self.subTest(case="ff A11 soft-hyphen terminal"):
            self.assertNotEqual(got["ff A11 soft-hyphen terminal"]["status"], "VERIFIED_OFFLINE_TEST", got["ff A11 soft-hyphen terminal"])
        for label in ("auto control", "cpu control", "A6 auto after ini without the key control", "A5 adversary input as FAIL control"):
            with self.subTest(case=label):
                self.assertEqual((got[label]["status"], got[label]["reasons"]), ("VERIFIED_OFFLINE_TEST", []), got[label])
        with self.subTest(case="A6 settings files unlisted, seed absent"):
            r = got["A6 settings files unlisted, seed absent"]
            self.assertNotEqual(r["status"], "VERIFIED_OFFLINE_TEST", r)
            for want in ("EVIDENCE_ABSENT: auto-session/settings-seed.ini", "EVIDENCE_ABSENT: auto-session/settings-after.ini", "AUTO_SESSION_SEED_MISMATCH"):
                self.assertTrue(any(str(x).startswith(want) for x in r["reasons"]), f"no {want} in {r}")
        self.assert_reason(got, "A6 seed ini unlisted", "INCOMPLETE", "EVIDENCE_ABSENT: auto-session/settings-seed.ini")
        self.assert_reason(got, "A6 after ini unlisted", "INCOMPLETE", "EVIDENCE_ABSENT: auto-session/settings-after.ini")
        self.assert_reason(got, "A6 settingsSeed absent", "INVALID", "AUTO_SESSION_SEED_MISMATCH")
        for label in ("A6 auto seed ini holds Backend=auto", "A6 cpu seed ini contrary", "A6 cpu seed ini empty", "A6 cpu seed ini extra key", "A6 cpu seed ini repeated key"):
            with self.subTest(case=label):
                self.assert_reason(got, label, "INVALID", "AUTO_SESSION_SEED_MISMATCH: settings-seed.ini")
        for label in ("A6 auto after ini contrary", "A6 cpu after ini lost the setting", "A6 after ini unreadable line"):
            with self.subTest(case=label):
                self.assert_reason(got, label, "INVALID", "AUTO_SESSION_SETTINGS_AFTER_MISMATCH: settings-after.ini")
        for label in ("A7 adversary input", "A7 view of another clip", "A7 view without an extension", "A7 view with a prefix"):
            with self.subTest(case=label):
                self.assert_reason(got, label, "INVALID", "AUTO_SESSION_CLIP_VIEW_NOT_BOUND")
        for label in ("A7 adversary input", "A7 thumbnail of another row", "A7 thumbnail of another clip"):
            with self.subTest(case=label):
                self.assert_reason(got, label, "INVALID", "AUTO_SESSION_THUMB_NOT_BOUND")
        with self.subTest(case="A7 clip report row 1"):
            self.assertNotEqual(got["A7 clip report row 1"]["status"], "VERIFIED_OFFLINE_TEST", got["A7 clip report row 1"])
            self.assertTrue(any("CLIP_REPORT_ROW_NOT_SESSION_ROW" in str(x) for x in got["A7 clip report row 1"]["reasons"]), got["A7 clip report row 1"])
        with self.subTest(case="A5 summary fps absent control"):
            self.assertEqual((got["A5 summary fps absent control"]["status"], got["A5 summary fps absent control"]["reasons"]), ("VERIFIED_OFFLINE_TEST", []), got["A5 summary fps absent control"])
        with self.subTest(case="A5 adversary input as PASS"):
            self.assert_reason(got, "A5 adversary input as PASS", "INVALID", "OUTCOME_NOT_DERIVED: the auto-session evidence and the leg's criteria derive FAIL")

    def test_r6_ff5bdbac_reader_rows(self) -> None:
        """adversary-ff5bdbac A6 (record order), A7 (a field forged inside a broken value), A8 (the GPU Preview badge is no CUDA) and A11 (soft hyphen)."""
        auto_lines = [BACKEND_LINE["auto"], begin(), clip_report("auto"), summary()]
        cases = {
            "control": ("auto", run_log("auto"), "AUTO_SESSION_CAPTURED"),
            "A6 records in reverse order": ("auto", "\n".join(rec(m, i) for i, m in enumerate(reversed(auto_lines))) + "\n", "AUTO_SESSION_CAPTURED"),
            "A6 summary before the clip report": ("auto", "\n".join(rec(m, i) for i, m in enumerate([auto_lines[0], auto_lines[1], auto_lines[3], auto_lines[2]])) + "\n", "AUTO_SESSION_CAPTURED"),
            "A7 forged row inside a broken value": ("auto", run_log("auto", report=clip_report("auto", row='1"bad" junk=" row=0 "garbage')), "AUTO_SESSION_CAPTURED"),
            "A7 trailing junk after the fields": ("auto", run_log("auto", report=clip_report("auto") + ' "junk'), "AUTO_SESSION_CAPTURED"),
            "A8 GPU Preview badge": ("auto", run_log("auto", report=clip_report("auto", pipeline=f'"CUDA (Auto): GPU Preview processing{DOT}CPU display{FULL}"')), "AUTO_SESSION_CAPTURED"),
            "A11 soft hyphen in the reason": ("auto", run_log("auto", backend=BACKEND_LINE["auto"].replace('"cuda usable"', '"cuda­usable"')), "AUTO_SESSION_CAPTURED"),
            "A11 soft hyphen in the terminal": ("auto", run_log("auto"), "AUTO_SESSION_CAPTU­RED"),
        }
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps({k: {"backend": a, "log": b, "token": t} for k, (a, b, t) in cases.items()}), encoding="utf-8")
            proc, got = run_pwsh_json("$cs = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json; $o = [ordered]@{}\n"
                                      "foreach ($p in $cs.PSObject.Properties) { $c = $p.Value; $e = Get-DvAutoSessionEvidence -Backend ([string]$c.backend) -LogText ([string]$c.log) "
                                      f"-ClipFileName 'CLIPVIEW_A' -AppExitCode 0 -ThumbCount 1 -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}; "
                                      "$r = Get-DvAutoSessionOutcome -ResultToken ([string]$c.token) -ExitCode 0 -Evidence $e -Criteria @(); "
                                      "$o[$p.Name] = [ordered]@{ verdict = $e.verdict; reasons = @($e.invalid) + @($e.failures); outcome = $r.outcome } }; $o | ConvertTo-Json -Compress -Depth 4",
                                      DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual((got["control"]["verdict"], got["control"]["outcome"]), ("PASS", "PASS"), got["control"])
        for label in ("A6 records in reverse order", "A6 summary before the clip report"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("SESSION_ORDER_UNBOUND") for x in got[label]["reasons"]), got[label])
        for label in ("A7 forged row inside a broken value", "A7 trailing junk after the fields"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("CLIP_REPORT_UNREADABLE: the clip_report is not") for x in got[label]["reasons"]), got[label])
        with self.subTest(case="A8 GPU Preview badge"):
            self.assertEqual(got["A8 GPU Preview badge"]["verdict"], "FAIL", got["A8 GPU Preview badge"])
            self.assertTrue(any("the pipeline field names another backend" in x for x in got["A8 GPU Preview badge"]["reasons"]), got["A8 GPU Preview badge"])
        for label in ("A11 soft hyphen in the reason", "A11 soft hyphen in the terminal"):
            with self.subTest(case=label):
                self.assertNotEqual(got[label]["outcome"], "PASS", got[label])

    def test_r6_ff5bdbac_a1_a2_a_backend_binds_only_to_a_leg_that_runs_it(self) -> None:
        """A1: a setting token ('auto') runs only on an auto-session leg, and an auto-session leg only on its own backends, refused before any probe or claim on
        the chain's and the batch's scalar routes and by the set planner. A2: the batch plan validator compares a backend ordinally."""
        auto, cpu = leg("m16-1243-backend-auto-session-fullscreen-s1"), leg("m16-1243-backend-cpu-session-fullscreen-s1")
        look = leg("m16-1243-backend-proof-cuda-display-fullscreen-s1")
        rows = {"look auto": (look, "auto"), "auto-session cpu": (auto, "cpu"), "cpu-session auto": (cpu, "auto"),
                "auto-session auto": (auto, "auto"), "cpu-session cpu": (cpu, "cpu"), "look cuda": (look, "cuda"), "look no backend": (look, "")}
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "rows.json"
            path.write_text(json.dumps({k: {"spec": s, "backend": b} for k, (s, b) in rows.items()}), encoding="utf-8")
            proc, got = run_pwsh_json("$rows = Get-Content -Raw -LiteralPath $env:DVE_ROWS -Encoding utf8 | ConvertFrom-Json; $m = Get-Module DualVenueRunner; $o = [ordered]@{}\n"
                                      "foreach ($p in $rows.PSObject.Properties) { $o[$p.Name] = & $m { param($r) Get-DvBackendPairRefusal -Spec $r.spec -Backend ([string]$r.backend) } $p.Value }; "
                                      "$o | ConvertTo-Json -Compress", DVE_ROWS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for label in ("look auto", "auto-session cpu", "cpu-session auto"):
            with self.subTest(case=label):
                self.assertTrue(str(got[label]).startswith("BAD_BACKEND: "), got)
        for label in ("auto-session auto", "cpu-session cpu", "look cuda", "look no backend"):
            with self.subTest(case=label):
                self.assertIsNone(got[label], got)
        # the set planner refuses a look spec that names the setting token (its shape predicate used to run for auto-session specs only)
        name = look["legId"]
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "legs").mkdir()
            (root / "legsets").mkdir()
            (root / "legs" / f"{name}.json").write_text(json.dumps(dict(look, backends=["auto"])), encoding="utf-8", newline="")
            (root / "legsets" / "x.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "auto-x", "card": CARD, "clipId": "M16-1243",
                                                                 "legs": [f"legs/{name}.json"]}), encoding="utf-8")
            proc, got = run_pwsh_json(f"Import-Module '{DV / 'VenueChain.psm1'}' -Function Get-VenuePlannedLegType -DisableNameChecking\n"
                                      f"try {{ $null = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'x.json'}' -Repeats 1; [ordered]@{{ refused = $false; message = '' }} | ConvertTo-Json -Compress }} "
                                      "catch { [ordered]@{ refused = $true; message = [string]$_.Exception.Message } | ConvertTo-Json -Compress }")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertTrue(got["refused"], got)
        self.assertIn("DVE_LEGSET_INVALID", got["message"])
        # both scalar routes call the pair refusal before the leg is planned (static: running them would reach a venue on the old code)
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        scalar = chain[chain.index("foreach ($ref in $LegSpec) {"):]
        self.assertLess(scalar.index("Get-DvBackendPairRefusal -Spec $sSpec -Backend $Backend"), scalar.index("$plan.Add("))
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        fn = batch[batch.index("function Get-ScalarLegShapeRefusal("):batch.index("\n}\n", batch.index("function Get-ScalarLegShapeRefusal("))]
        self.assertIn("Get-DvBackendPairRefusal -Spec $spec -Backend $PairBackend", fn)
        scalar_batch = batch[batch.index("    foreach ($ref in $LegSpec) {"):]
        self.assertIn("Get-ScalarLegShapeRefusal $path $Backend", scalar_batch[:scalar_batch.index("$plan.Add(")])
        # A2: the plan validator and the per-spec membership are ordinal (an uppercase CUDA is refused before any lease, as the leg's binder refuses it)
        self.assertNotIn("if ($be -notin @('cuda', 'cpu'))", batch)
        self.assertIn("if ($be -cnotmatch '^(?:cuda|cpu)\\z')", batch)
        self.assertNotIn("if ($Backend -notin @($spec.backends))", batch)
        self.assertIn("if (-not (Test-DvOrdinalIn $Backend @($spec.backends)))", batch)

    def test_r6_ff5bdbac_a11_terminal_tokens_compare_ordinally(self) -> None:
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"\$ResultToken -c(?:eq|ne) '", text), [], "a result token is compared with [string]::Equals(.., Ordinal)")
        self.assertNotIn("if ($ResultToken -in $script:CapturedResults)", text)

    def test_r6_93f4d3e9_reader_rows(self) -> None:
        """adversary-93f4d3e9 A1 (the app's begin record with a space in its unquoted dir= binds) and A3 (a record whose location is unreadable is refused,
        never dropped: an error, timeout, backend change or duplicate report hidden that way left a PASS)."""
        bad_loc = " (MainWindow.cpp: "
        def with_extra(line: str) -> str:
            lines = [BACKEND_LINE["auto"], begin(), clip_report("auto")]
            out = [rec(m, i) for i, m in enumerate(lines)]
            out.append("[2026-12-13T03:00:03.000Z] [info] [main] " + line + bad_loc)
            out.append(rec(summary(), 4))
            return "\n".join(out) + "\n"
        cases = {
            "A1 begin dir with a space": run_log("auto", start=begin(dir="C:/Venue Runs/clipview")),
            "A1 begin forged inside dir": run_log("auto", start="auto_session_smoke.begin dir=C:/x imported=1 target_clips=1 play_sec=25 flavor=cinematic imported=2 target_clips=1 play_sec=25 flavor=cinematic"),
            "A3 hidden error line": with_extra("auto_session_smoke.error reason=import_empty"),
            "A3 hidden backend change": with_extra("playback_backend opengl_fallback reason=device_lost"),
            "A3 hidden timeout": with_extra("auto_session_smoke.timeout completed=0"),
            "A3 hidden duplicate clip report": with_extra(clip_report("auto")),
        }
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cs = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json; $o = [ordered]@{}\n"
                                      "foreach ($p in $cs.PSObject.Properties) { $e = Get-DvAutoSessionEvidence -Backend 'auto' -LogText ([string]$p.Value) "
                                      f"-ClipFileName 'CLIPVIEW_A' -AppExitCode 0 -ThumbCount 1 -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}; "
                                      "$o[$p.Name] = [ordered]@{ verdict = $e.verdict; reasons = @($e.invalid) + @($e.failures) } }; $o | ConvertTo-Json -Compress -Depth 4",
                                      DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(got["A1 begin dir with a space"]["verdict"], "PASS", got["A1 begin dir with a space"])
        with self.subTest(case="A1 begin forged inside dir"):
            # the app writes its own fields LAST, so the trailing imported=2 is the session's: SESSION_UNBOUND, never the forged imported=1 in the dir text
            self.assertEqual(got["A1 begin forged inside dir"]["verdict"], "INVALID", got["A1 begin forged inside dir"])
            self.assertTrue(any("begin imported=2" in x for x in got["A1 begin forged inside dir"]["reasons"]), got["A1 begin forged inside dir"])
        for label in ("A3 hidden error line", "A3 hidden backend change", "A3 hidden timeout", "A3 hidden duplicate clip report"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("RECORD_UNREADABLE") for x in got[label]["reasons"]), got[label])

    def test_r6_93f4d3e9_a2_the_native_fps_is_the_committed_specs(self) -> None:
        """adversary-93f4d3e9 A2: the native fps the floor uses is the committed leg spec's autoSession.nativeFpsMilli, never the job summary's (a summary
        naming nativeFpsMilli=1 cut the floor from 540 to 20). The shape check requires it, whole, from 1000 (1 fps) to 1000000."""
        for name in SESSION_LEGS:
            with self.subTest(leg=name):
                self.assertEqual(leg(name)["autoSession"].get("nativeFpsMilli"), 23976, "M16-1243 plays at 23.976 fps")
        good = leg("m16-1243-backend-auto-session-fullscreen-s1")
        rows = {"no fps": dict(good, autoSession={"lookFlavor": "cinematic"}), "fps 1 milli": dict(good, autoSession={"lookFlavor": "cinematic", "nativeFpsMilli": 1}),
                "fps a double": dict(good, autoSession={"lookFlavor": "cinematic", "nativeFpsMilli": 23976.5}), "control": good}
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "specs.json"
            path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json("$s = Get-Content -Raw -LiteralPath $env:DVE_SPECS -Encoding utf8 | ConvertFrom-Json\n"
                                      "$o = [ordered]@{}; foreach ($p in $s.PSObject.Properties) { $o[$p.Name] = Get-DvLegSpecShapeRefusal -Spec $p.Value }; $o | ConvertTo-Json -Compress", DVE_SPECS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for label in ("no fps", "fps 1 milli", "fps a double"):
            with self.subTest(case=label):
                self.assertIsInstance(got[label], str, got)
        self.assertIsNone(got["control"], got)
        got = self.receipts({"fps claimed 1": receipt_case("auto", summary={"nativeFpsMilli": 1}, report={"source_frames": "20"})})
        self.assert_reason(got, "fps claimed 1", "INVALID", "OUTCOME_NOT_DERIVED: the auto-session evidence and the leg's criteria derive FAIL")

    def test_r6_a7_the_product_code_names_no_clip_extension(self) -> None:
        """Hub ruling (HUB-TICK 20261214T0804Z item 2): A7 binds the view by the spec's clipId; the auto-session block names no clip file extension literal."""
        text = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        start = text.index("# PLAYBACK-BACKEND-AUTO-DEFAULT-VENUE-PROOF-1: the AUTO-SESSION leg")
        end = text.index("\nfunction ", text.index("function Test-DvAutoSessionReceiptValid") + 1)
        ext = "." + "".join(chr(c) for c in (109, 108, 118))   # built at run time, so this file carries no literal either
        self.assertNotIn(ext, text[start:end].lower())


BEGIN_HEAD = "auto_session_smoke.begin dir="
BEGIN_PREFIX = "[2026-12-13T03:00:01.000Z] [info] [main] "


def begin_parse_oracle(msg: str) -> str | None:
    """r7 (adversary-ff5bdbac A5) brute-force oracle for the app's begin record, independent of the runner's scan: try EVERY place the Qt location could
    start (none, or a ` (` whose rest is `<non-empty path>:<digits>)` to the end) and keep each body whose last four space-separated words are the app's
    imported= target_clips= play_sec= flavor= fields (dir is everything before them, spaces and parentheses included). Exactly one body is the record;
    none or several is no record (the reader fails closed)."""
    if not msg.startswith(BEGIN_HEAD):
        return None
    rest = msg[len(BEGIN_HEAD):]
    ends = [len(rest)]
    if rest.endswith(")"):
        for j in range(len(rest) - 1):
            if rest.startswith(" (", j):
                inner = rest[j + 2:-1]
                k = inner.rfind(":")
                digits = inner[k + 1:] if k >= 0 else ""
                if k >= 1 and digits and all("0" <= ch <= "9" for ch in digits):
                    ends.append(j)
    bodies = set()
    for e in ends:
        words = rest[:e].split(" ")
        if len(words) < 5:
            continue
        if all(w.startswith(n) and '"' not in w for w, n in zip(words[-4:], ("imported=", "target_clips=", "play_sec=", "flavor="))):
            bodies.add(BEGIN_HEAD + rest[:e])
    return bodies.pop() if len(bodies) == 1 else None


@requires_windows_pwsh
class AutoDefaultVenueProofR7Tests(unittest.TestCase):
    """r7: adversary-ff5bdbac A5 (the app's begin record binds on a clip-view directory holding ` (`) and A10 (a set leg refused as not wired is its own
    typed outcome and never a leg that ran), each from the adversary's own input, plus the honest controls."""

    def evidence(self, cases: dict) -> dict:
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cs = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json; $o = [ordered]@{}\n"
                                      "foreach ($p in $cs.PSObject.Properties) { $e = Get-DvAutoSessionEvidence -Backend 'auto' -LogText ([string]$p.Value) "
                                      f"-ClipFileName 'CLIPVIEW_A' -AppExitCode 0 -ThumbCount 1 -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}; "
                                      "$o[$p.Name] = [ordered]@{ verdict = $e.verdict; reasons = @($e.invalid) + @($e.failures) } }; $o | ConvertTo-Json -Compress -Depth 4",
                                      DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        return got

    @staticmethod
    def log_with_begin_line(begin_line: str) -> str:
        """The honest auto log with its begin record written as the RAW line given (prefix included, location as given or none)."""
        return "\n".join([rec(BACKEND_LINE["auto"], 0), begin_line, rec(clip_report("auto"), 2), rec(summary(), 3)]) + "\n"

    def test_r7_ff5bdbac_a5_a_begin_dir_holding_a_parenthesis_binds(self) -> None:
        paren_dir = "C:/Runs/Proof (night)/view"
        cases = {
            # the adversary's input: the app-emitted record with its Qt location (MainWindow.cpp:32028)
            "A5 paren dir, located": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir) + " (C:/src/MainWindow.cpp:32028)"),
            "A5 paren dir, no location": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir)),
            "A5 paren dir, located in a path with parentheses": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir) + " (C:/build (Qt)/MainWindow.cpp:32028)"),
            "A5 a dir that reads like a location": self.log_with_begin_line(BEGIN_PREFIX + begin(dir="C:/Runs/x (a.cpp:1)") + " (MainWindow.cpp:101)"),
            "A5 paren dir, another play_sec": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir, play_sec="30") + " (MainWindow.cpp:101)"),
            "A5 paren dir, another flavor": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir, flavor="classic") + " (MainWindow.cpp:101)"),
            "A5 paren dir, unreadable location": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir) + " (MainWindow.cpp: "),
            # a location whose path holds a second copy of the four fields: two readings, so the record is ambiguous and binds nothing
            "A5 fields forged in the location": self.log_with_begin_line(BEGIN_PREFIX + begin(dir=paren_dir) + " (C:/src imported=1 target_clips=1 play_sec=25 flavor=cinematic (MainWindow.cpp:101)"),
            "A5 fields forged in the location, plain dir": self.log_with_begin_line(BEGIN_PREFIX + begin() + " (C:/src imported=1 target_clips=1 play_sec=25 flavor=cinematic (MainWindow.cpp:101)"),
        }
        got = self.evidence(cases)
        for label in ("A5 paren dir, located", "A5 paren dir, no location", "A5 paren dir, located in a path with parentheses", "A5 a dir that reads like a location"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "PASS", got[label])
        with self.subTest(case="another play_sec"):
            self.assertEqual(got["A5 paren dir, another play_sec"]["verdict"], "INVALID", got["A5 paren dir, another play_sec"])
            self.assertTrue(any(x.startswith("SESSION_UNBOUND: begin play_sec=30") for x in got["A5 paren dir, another play_sec"]["reasons"]), got["A5 paren dir, another play_sec"])
        with self.subTest(case="another flavor"):
            self.assertEqual(got["A5 paren dir, another flavor"]["verdict"], "INVALID", got["A5 paren dir, another flavor"])
            self.assertTrue(any(x.startswith("SESSION_UNBOUND: begin flavor=classic") for x in got["A5 paren dir, another flavor"]["reasons"]), got["A5 paren dir, another flavor"])
        for label in ("A5 paren dir, unreadable location", "A5 fields forged in the location", "A5 fields forged in the location, plain dir"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("RECORD_UNREADABLE") for x in got[label]["reasons"]), got[label])

    def test_r7_ff5bdbac_a5_the_begin_reading_matches_the_brute_force_oracle(self) -> None:
        """A5 property (FIX-ROUND-CLASS-SWEEP-1 item 4, a parser defect): generated begin records, with directories and locations built from spaces,
        parentheses, colons, digits and copies of the four fields, against the brute-force oracle above."""
        import random
        rng = random.Random(20261214)
        frags = ["C:/", "Runs", " ", "(", ")", "night", ":", "12", "/", "x.cpp", " (", ":7)", " imported=1 target_clips=1 play_sec=25 flavor=cinematic", " imported=", "flavor="]
        locs = ["", " (C:/src/MainWindow.cpp:32028)", " (C:/a (b)/M.cpp:1)", " (M.cpp: )", " (:1)", " (M.cpp:1) ", " (M.cpp:x)"]
        msgs = []
        for _ in range(400):
            d = "".join(rng.choice(frags) for _ in range(rng.randint(0, 6)))
            vals = [rng.choice(["1", "2", "25", "", "1(2"]) for _ in range(3)] + [rng.choice(["cinematic", "classic", "c(x"])]
            loc = rng.choice(locs) if rng.random() < 0.8 else " (" + "".join(rng.choice(frags) for _ in range(rng.randint(1, 4))) + ":" + str(rng.randint(0, 99)) + ")"
            msgs.append(f"{BEGIN_HEAD}{d} imported={vals[0]} target_clips={vals[1]} play_sec={vals[2]} flavor={vals[3]}{loc}")
        msgs += [BEGIN_HEAD + "C:/Runs/Proof (night)/view imported=1 target_clips=1 play_sec=25 flavor=cinematic (C:/src/MainWindow.cpp:32028)",
                 "auto_session_smoke.begin", "auto_session_smoke.begin dir=", "auto_session_smoke.beginx dir=a imported=1 target_clips=1 play_sec=25 flavor=c"]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "msgs.json"
            path.write_text(json.dumps(msgs), encoding="utf-8")
            proc, got = run_pwsh_json("$ms = Get-Content -Raw -LiteralPath $env:DVE_MSGS -Encoding utf8 | ConvertFrom-Json -NoEnumerate; $m = Get-Module DualVenueRunner\n"
                                      "@($ms | ForEach-Object { $x = $_; ,@(& $m { param($x) Get-DvAutoSessionBeginBody -Message $x } $x) }) | ConvertTo-Json -Compress -AsArray -Depth 3",
                                      DVE_MSGS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(len(got), len(msgs), got)
        unique = 0
        for msg, value in zip(msgs, got):
            want = begin_parse_oracle(msg)
            unique += want is not None
            with self.subTest(msg=msg):
                self.assertEqual(value[0] if value else None, want)
        self.assertGreater(unique, 50, "the generated rows exercise the bound case")
        self.assertGreater(len(msgs) - unique, 50, "the generated rows exercise the refused case")

    def test_r7_ff5bdbac_a10_a_set_leg_refused_as_not_wired_is_its_own_outcome_and_never_ran(self) -> None:
        """A10, the adversary's input: Invoke-VenueLeg -LegSet playback-backend-auto-proof -Backend auto (and cpu), not -PlanOnly. The child refuses
        AUTO_SESSION_ROUTE_NOT_WIRED before anything is generated or submitted; the set parent read that as NO_RECEIPT and counted it in `ran`. Offline: no
        venue table, a stub um-run that is never called, so nothing can reach a venue."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            stub = root / "um-run-stub.ps1"
            stub.write_text("throw 'the stub um-run must never be called'\n", encoding="utf-8")
            for token in ("auto", "cpu"):
                with self.subTest(token=token):
                    receipts = root / token / ".claude-state" / "receipts"
                    proc = run_pwsh(["-File", str(DV / "Invoke-VenueLeg.ps1"), "-LegSet", "playback-backend-auto-proof", "-Backend", token, "-Venue", "bachelor",
                                     "-SourceCommit", "a" * 40, "-BuildManifestSha256", "b" * 64, "-ReceiptRoot", str(receipts), "-OfflineTestMode",
                                     "-UmRunScript", str(stub), "-VenueTablePath", str(root / "no-venue-table.json"), "-ConsentPath", str(root / "no-consent.json"),
                                     "-Actor", "unit-test"])
                    out = proc.stdout.splitlines()
                    legs = [l for l in out if l.startswith("DVE_MATRIX_LEG ")]
                    self.assertEqual(len(legs), 1, proc.stdout + proc.stderr)
                    self.assertIn(f"cell={token}-auto-session-s1 ", legs[0])
                    self.assertIn("outcome=ROUTE_NOT_WIRED", legs[0], "the typed prelaunch refusal is its own outcome, not NO_RECEIPT\n" + proc.stdout)
                    self.assertIn("receipt=none", legs[0])
                    self.assertTrue(any(l.startswith("DVE_MATRIX_ROUTE_NOT_WIRED ") and f"cell={token}-auto-session-s1" in l for l in out), proc.stdout)
                    self.assertEqual(list(receipts.rglob("*.json")) if receipts.exists() else [], [], "no receipt is written for a leg that never ran")
                    text = Path(re.search(r"DVE_MATRIX_SUMMARY=(.+)", proc.stdout).group(1).strip()).read_text(encoding="utf-8")
                    row = next(l for l in text.splitlines() if l.startswith(f"| {token}-auto-session-s1 "))
                    self.assertIn("| 0/0 |", row, "the refused leg never ran, so it is not counted in `ran`")
                    self.assertTrue(row.endswith("ROUTE_NOT_WIRED x1 |"), row)

    def test_r7_ff5bdbac_a10_the_route_refusal_is_judged_at_planning_and_no_child_is_launched(self) -> None:
        """A10 / adversary-4573fab7 A9: the planner records each cell's route refusal from the planned bytes (Get-DvAutoSessionRunRefusal), and the set walk writes
        the ROUTE_NOT_WIRED row BEFORE it builds a child's arguments, so no child runs (one that failed before its own refusal read NO_RECEIPT); the outcome is
        left out of `ran` with the other prelaunch refusals."""
        leg_text = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        walk = leg_text[leg_text.index("    foreach ($entry in $setPlan.plan) {"):]
        self.assertLess(walk.index("$routeRefusal = "), walk.index("$childArgs = @("))
        self.assertLess(walk.index("$row.outcome = 'ROUTE_NOT_WIRED'"), walk.index("$childArgs = @("))
        runner = (DV / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        self.assertIn("routeRefusal = (Get-DvAutoSessionRunRefusal -Spec $s.spec)", runner)
        self.assertIn("@('SPEC_CHANGED', 'SPEC_UNREADABLE', 'ROUTE_NOT_WIRED') -cnotcontains [string]$_.outcome", runner)
        proc, got = run_pwsh_json(f"Import-Module '{DV / 'VenueChain.psm1'}' -Function Get-VenuePlannedLegType -DisableNameChecking\n"
                                  f"@((Get-DvLegSetPlan -LegSetPath '{LEGSET}' -Repeats 1).plan | ForEach-Object {{ [ordered]@{{ cell = $_.cellId; refused = [bool]$_.routeRefusal }} }}) | ConvertTo-Json -Compress -AsArray")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for e in got:
            with self.subTest(cell=e["cell"]):
                self.assertEqual(e["refused"], e["cell"].endswith("-auto-session-s1"), got)

    def test_r7_4573fab7_a9_a_set_leg_not_wired_is_typed_even_when_the_child_could_not_start(self) -> None:
        """adversary-4573fab7 A9, its input: the r7 offline set run with an existing venue table held open with FileShare.None. The child threw on the table read
        before its own refusal, so the row read NO_RECEIPT and 0/1."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            stub = root / "um-run-stub.ps1"
            stub.write_text("throw 'the stub um-run must never be called'\n", encoding="utf-8")
            table = root / "venue-table.json"
            table.write_text("{}", encoding="utf-8")
            receipts = root / ".claude-state" / "receipts"
            q = lambda s: "'" + str(s).replace("'", "''") + "'"
            script = (f"$fs = [IO.File]::Open({q(table)}, 'Open', 'Read', 'None'); try {{ & (Get-Process -Id $PID).Path -NoProfile -NonInteractive -File {q(DV / 'Invoke-VenueLeg.ps1')} "
                      f"-LegSet playback-backend-auto-proof -Backend auto -Venue bachelor -SourceCommit {'a' * 40} -BuildManifestSha256 {'b' * 64} -ReceiptRoot {q(receipts)} "
                      f"-OfflineTestMode -UmRunScript {q(stub)} -VenueTablePath {q(table)} -ConsentPath {q(root / 'no-consent.json')} -Actor unit-test }} finally {{ $fs.Dispose() }}")
            proc = run_pwsh(["-Command", script])
            legs = [l for l in proc.stdout.splitlines() if l.startswith("DVE_MATRIX_LEG ")]
            self.assertEqual(len(legs), 1, proc.stdout + proc.stderr)
            self.assertIn("outcome=ROUTE_NOT_WIRED", legs[0], proc.stdout + proc.stderr)
            text = Path(re.search(r"DVE_MATRIX_SUMMARY=(.+)", proc.stdout).group(1).strip()).read_text(encoding="utf-8")
            row = next(l for l in text.splitlines() if l.startswith("| auto-auto-session-s1 "))
            self.assertIn("| 0/0 |", row)

    def test_r7_4573fab7_a1_a_backend_with_a_hidden_character_never_binds(self) -> None:
        """adversary-4573fab7 A1: ValidateSet compares by culture and ignores U+00AD, so 'au<U+00AD>to' bound on the leg, chain and batch, and the set planner's
        -ceq filter selected the auto cell for it. Each entry script now refuses a value that is not exactly one token, ordinally, before anything else."""
        soft = "('au' + [char]0x00AD + 'to')"
        proc = run_pwsh(["-Command", f"& '{DV / 'Invoke-VenueLeg.ps1'}' -LegSet playback-backend-auto-proof -PlanOnly -Backend {soft}"])
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("DVE_BAD_BACKEND", proc.stdout + proc.stderr)
        self.assertFalse([l for l in proc.stdout.splitlines() if l.startswith("DVE_PLAN ")], proc.stdout)
        proc, got = run_pwsh_json(f"Import-Module '{DV / 'VenueChain.psm1'}' -Function Get-VenuePlannedLegType -DisableNameChecking\n"
                                  f"try {{ $p = Get-DvLegSetPlan -LegSetPath '{LEGSET}' -Repeats 1 -Backend {soft}; [ordered]@{{ refused = $false; cells = @($p.plan | ForEach-Object {{ $_.cellId }}) }} | ConvertTo-Json -Compress }} "
                                  "catch { [ordered]@{ refused = $true; cells = @() } | ConvertTo-Json -Compress }")
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertTrue(got["refused"], got)
        for name in ("Invoke-VenueLeg.ps1", "Invoke-VenueChain.ps1", "Invoke-VenueLeaseBatch.ps1"):
            with self.subTest(script=name):
                text = (DV / name).read_text(encoding="utf-8")
                guard = "if (-not [string]::IsNullOrEmpty($Backend) -and $Backend -cnotmatch '^(?:cuda|cpu|auto)\\z') { throw \"DVE_BAD_BACKEND"
                self.assertIn(guard, text)
                body = text[text.index("\n)\n") if "\n)\n" in text else 0:]
                self.assertLess(body.index(guard), body.index("$here = $PSScriptRoot") if "$here = $PSScriptRoot" in body else len(body))

    def test_r7_4573fab7_a2_a_route_leg_naming_the_setting_token_is_refused_before_any_probe(self) -> None:
        """adversary-4573fab7 A2: a look spec whose backends is ["auto"], run on the scalar chain with -Backend omitted (or cuda), skipped the pair check and was
        refused by the child only after the probe and the claim. The pair refusal now refuses a setting token the spec names whatever -Backend is, and the chain
        runs the leg's own shape check first."""
        look = leg("m16-1243-display-fullscreen-s1")
        rows = {"no backend": (dict(look, backends=["auto"]), ""), "cuda": (dict(look, backends=["cuda", "auto"]), "cuda"), "control": (look, "")}
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "rows.json"
            path.write_text(json.dumps({k: {"spec": s, "backend": b} for k, (s, b) in rows.items()}), encoding="utf-8")
            proc, got = run_pwsh_json("$rows = Get-Content -Raw -LiteralPath $env:DVE_ROWS -Encoding utf8 | ConvertFrom-Json; $m = Get-Module DualVenueRunner; $o = [ordered]@{}\n"
                                      "foreach ($p in $rows.PSObject.Properties) { $o[$p.Name] = & $m { param($r) Get-DvBackendPairRefusal -Spec $r.spec -Backend ([string]$r.backend) } $p.Value }; "
                                      "$o | ConvertTo-Json -Compress", DVE_ROWS=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        for label in ("no backend", "cuda"):
            with self.subTest(case=label):
                self.assertTrue(str(got[label]).startswith("BAD_BACKEND: "), got)
        self.assertIsNone(got["control"], got)
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        scalar = chain[chain.index("foreach ($ref in $LegSpec) {"):]
        self.assertLess(scalar.index("Get-DvLegSpecShapeRefusal -Spec $sSpec"), scalar.index("$plan.Add("))
        self.assertIn("-or $sOffRoute)", scalar)

    def test_r7_4573fab7_a3_a4_a7_reader_rows(self) -> None:
        """A3: a bare CR ends a record (an error CR-joined to the summary was cut away with its location). A4: a begin dir holding an emoji or a combining mark
        binds (the hidden-character refusal covers the compared fields, not the path). A7: the summary is the tally of the one clip report."""
        honest = run_log("auto")
        lines = honest.split("\n")
        err = "[2026-12-13T03:00:04.000Z] [info] [main] auto_session_smoke.error reason=import_empty (MainWindow.cpp:104)"
        cr_joined = "\n".join(lines[:-2]) + "\n" + lines[-2] + "\r" + err + "\n"
        cases = {
            "A3 error CR-joined to the summary": cr_joined,
            "A4 emoji in dir": self.log_with_begin_line(BEGIN_PREFIX + begin(dir="C:/Runs/Proof \U0001F3AC/view") + " (MainWindow.cpp:101)"),
            "A4 combining mark in dir": self.log_with_begin_line(BEGIN_PREFIX + begin(dir="C:/Runs/Cafe\u0301/view") + " (MainWindow.cpp:101)"),
            "A4 hidden char in a compared field": self.log_with_begin_line(BEGIN_PREFIX + begin(flavor="cine\u00admatic") + " (MainWindow.cpp:101)"),
            "A7 zero_source_frames=1 with 600 source frames": run_log("auto", summ=summary(zero_source_frames="1")),
            "A7 total_dropped=7 with a report dropped=0": run_log("auto", summ=summary(total_dropped="7")),
            "A7 fallbacks=1 with a report fallback=0": run_log("auto", summ=summary(fallbacks="1")),
            "control": honest,
        }
        got = self.evidence(cases)
        self.assertEqual(got["control"]["verdict"], "PASS", got["control"])
        for label in ("A4 emoji in dir", "A4 combining mark in dir"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "PASS", got[label])
        with self.subTest(case="A3"):
            r = got["A3 error CR-joined to the summary"]
            self.assertEqual(r["verdict"], "INVALID", r)
            self.assertTrue(any(x.startswith("AUTO_SESSION_ERROR") for x in r["reasons"]), r)
        with self.subTest(case="A4 hidden char in a compared field"):
            self.assertEqual(got["A4 hidden char in a compared field"]["verdict"], "INVALID", got["A4 hidden char in a compared field"])
        for label in ("A7 zero_source_frames=1 with 600 source frames", "A7 total_dropped=7 with a report dropped=0", "A7 fallbacks=1 with a report fallback=0"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
                self.assertTrue(any(x.startswith("SUMMARY_CONTRADICTS_CLIP_REPORT") for x in got[label]["reasons"]), got[label])

    def test_r7_84187fea_rows(self) -> None:
        """adversary-84187fea, each from its own input. A1: the app's pipeline field continues after the display half (` · Full | DF on (0 dropped) · 1920x1080`),
        and the r7 grammar anchored there, so the honest field read 'other'. A3: an unreadable or absent tally value is no agreement. A8: an empty dir is no
        directory the app opened (it exits before begin). A6/A7: the receipt's subject.backend must be a non-empty string. A10: settingsSeed compares ordinally.
        A2: the scalar chain also shape-checks a route spec carrying an autoSession field."""
        full = f"{DOT}Full | DF on (0 dropped){DOT}1920x1080"
        cases = {
            "A1 the app's whole field": run_log("auto", report=clip_report("auto", pipeline=f'"{PIPELINE["auto"]}{full}"')),
            "A1 a badge the app never writes, whole field": run_log("auto", report=clip_report("auto", pipeline=f'"CUDA (Auto): GPU nonsense processing{DOT}GPU display{full}"')),
            "A3 summary without total_dropped": run_log("auto", summ=summary(total_dropped=None)),
            "A3 report dropped unknown": run_log("auto", report=clip_report("auto", dropped="unknown")),
            "A8 empty dir": run_log("auto", start=begin(dir="")),
        }
        got = self.evidence(cases)
        self.assertEqual(got["A1 the app's whole field"]["verdict"], "PASS", got["A1 the app's whole field"])
        self.assertEqual(got["A1 a badge the app never writes, whole field"]["verdict"], "FAIL", got["A1 a badge the app never writes, whole field"])
        for label in ("A3 summary without total_dropped", "A3 report dropped unknown", "A8 empty dir"):
            with self.subTest(case=label):
                self.assertEqual(got[label]["verdict"], "INVALID", got[label])
        rc = {
            "auto control": receipt_case("auto"),
            "A6 empty subject backend": receipt_case("auto", subjectBackend=""),
            "A7 subject backend array": receipt_case("auto", subjectBackend=["auto"]),
            "A10 settingsSeed soft hyphen": receipt_case("auto", summary={"settingsSeed": "­"}),
        }
        got = AutoDefaultVenueProofR6Tests.receipts(self, rc)
        self.assertEqual(got["auto control"]["status"], "VERIFIED_OFFLINE_TEST", got["auto control"])
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A6 empty subject backend", "INVALID", "BACKEND_MISMATCH")
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A7 subject backend array", "INVALID", "BACKEND_MISMATCH")
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A10 settingsSeed soft hyphen", "INVALID", "AUTO_SESSION_SEED_MISMATCH")
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        self.assertIn("$null -ne $sSpec.PSObject.Properties['autoSession']", chain)

    def test_r7_4573fab7_a6_a8_receipt_rows(self) -> None:
        """A6: the contract spec is parsed strictly (a repeated nativeFpsMilli, a root array). A8: summary.json backend and the exit codes must BE a string and
        JSON integers (["auto"], "0", [0] cast to the expected values)."""
        spec_text = (DV / "legs" / "m16-1243-backend-auto-session-fullscreen-s1.json").read_text(encoding="utf-8")
        dup = spec_text.replace('"nativeFpsMilli": 23976 }', '"nativeFpsMilli": 23976, "nativeFpsMilli": 1000 }')
        self.assertNotEqual(dup, spec_text)
        cases = {
            "auto control": receipt_case("auto"),
            "A6 repeated nativeFpsMilli": receipt_case("auto", spec_text=dup, report={"source_frames": "25"}),
            "A6 root array": receipt_case("auto", spec_text="[" + spec_text + "]"),
            "A8 backend array": receipt_case("auto", summary={"backend": ["auto"]}),
            "A8 appExitCode string": receipt_case("auto", summary={"appExitCode": "0"}),
            "A8 um exitCode array": receipt_case("auto", um={"schema": "mlv-app/dual-venue-um-run/v1", "exitCode": [0], "resultToken": "AUTO_SESSION_CAPTURED"}),
        }
        got = AutoDefaultVenueProofR6Tests.receipts(self, cases)
        self.assertEqual(got["auto control"]["status"], "VERIFIED_OFFLINE_TEST", got["auto control"])
        for label in ("A6 repeated nativeFpsMilli", "A6 root array"):
            with self.subTest(case=label):
                self.assertNotEqual(got[label]["status"], "VERIFIED_OFFLINE_TEST", got[label])
                self.assertTrue(any(str(x).startswith("AUTO_SESSION_CONTRACT_ABSENT") for x in got[label]["reasons"]), got[label])
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A8 backend array", "INVALID", "AUTO_SESSION_SUMMARY_MISMATCH: auto-session/summary.json backend")
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A8 appExitCode string", "INVALID", "EVIDENCE_UNPARSABLE: auto-session/summary.json appExitCode")
        AutoDefaultVenueProofR6Tests.assert_reason(self, got, "A8 um exitCode array", "INVALID", "EVIDENCE_UNPARSABLE: um-run.json carries no 32-bit integer exitCode")

    # ---- r8 (NARROW FINAL): adversary-79f89c23 A1 (the scale word and the scopes qualifier) and A6 (the 'auto' criteria key on a route leg)
    def pipeline_verdicts(self, rows: list) -> list:
        """Get-DvAutoSessionEvidence over one honest run log per (arm token, pipeline field); returns each verdict and its typed reasons."""
        cases = [{"backend": t, "log": run_log(t, report=clip_report(t, pipeline=f'"{p}"'))} for t, p in rows]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "cases.json"
            path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cs = Get-Content -Raw -LiteralPath $env:DVE_CASES -Encoding utf8 | ConvertFrom-Json -NoEnumerate\n"
                                      "@($cs | ForEach-Object { $c = $_; $e = Get-DvAutoSessionEvidence -Backend ([string]$c.backend) -LogText ([string]$c.log) "
                                      f"-ClipFileName 'CLIPVIEW_A' -AppExitCode 0 -ThumbCount 1 -PlaySeconds 25 -LookFlavor 'cinematic' {WINDOW_ARGS}; "
                                      "[ordered]@{ verdict = $e.verdict; reasons = @($e.invalid) + @($e.failures) } }) | ConvertTo-Json -Compress -Depth 4 -AsArray",
                                      DVE_CASES=str(path))
        self.assertIsNotNone(got, proc.stdout + proc.stderr)
        self.assertEqual(len(got), len(rows), got)
        return got

    def test_r8_79f89c23_a1_the_owner_shape_needs_the_full_scale_word(self) -> None:
        """A1, the adversary's two inputs verbatim plus Full->Half and a Half field: the field after the display half is the app's scale word
        (PlaybackInfoLabelPolicy.h scaleField, PlaybackScaleLabel.h fractionWord), and the owner shape needs exactly `Full`; the scopes qualifier is the app's
        only after the CPU and GPU RB badges (MainWindowGpuPreviewPolicy.h mainWindowGpuPlaybackPipelineStatusBadgeLabel)."""
        auto = PIPELINE["auto"]
        rows = [
            ("auto", f"{auto}{DOT}Full->Quarter | DF on (0 dropped){DOT}1920x1080"),                  # A1 input 1 (verbatim)
            ("auto", f"CUDA (Auto): GPU Tex NR processing - scopes active{DOT}GPU display{DOT}INVALID TAIL"),   # A1 input 2 (verbatim)
            ("auto", f"{auto}{DOT}Full->Half | DF on (0 dropped){DOT}1920x1080"),
            ("auto", f"{auto}{DOT}Half | DF on (0 dropped){DOT}1920x1080"),
            ("auto", f"{auto}{DOT}Full | DF on (0 dropped){DOT}1920x1080"),                           # control: the app's whole field
            ("auto", f"{auto}"),                                                                         # no scale field
            ("auto", f"{auto} | DF on (0 dropped){DOT}1920x1080"),                                       # the scale toggle off: no scale field
            ("cpu", f"{PIPELINE['cpu']}{DOT}Full{DOT}AMaZE | DF on (0 dropped){DOT}1920x1080"),         # control: Full, then the debayer field
        ]
        got = self.pipeline_verdicts(rows)
        want = [("FAIL", "OWNER_SHAPE_SCALE_NOT_FULL"), ("INVALID", "PIPELINE_QUALIFIER_NOT_APP"), ("FAIL", "OWNER_SHAPE_SCALE_NOT_FULL"),
                ("FAIL", "OWNER_SHAPE_SCALE_NOT_FULL"), ("PASS", None), ("INVALID", "SCALE_NOT_PROVEN"), ("INVALID", "SCALE_NOT_PROVEN"), ("PASS", None)]
        for (token, field), r, (verdict, reason) in zip(rows, got, want):
            with self.subTest(field=field):
                self.assertEqual(r["verdict"], verdict, r)
                if reason is not None:
                    self.assertTrue(any(x.startswith(reason) for x in r["reasons"]), r)
        # the second input fails on its scale too: INVALID TAIL is no scale word
        self.assertTrue(any(x.startswith("SCALE_NOT_PROVEN") for x in got[1]["reasons"]), got[1])

    def test_r8_adversary_121ab585_a2_the_field_holds_at_most_the_apps_one_line_joint(self) -> None:
        """adversary-121ab585 A2 (input verbatim): compose joins at most two lines with one newline (PlaybackInfoLabelPolicy.h compose) and the run log folds
        that newline to " | " (LogLineField.h), so a field with a second joint is not the app's and its Full does not read."""
        rows = [("auto", f"CUDA (Auto): GPU Tex NR processing{DOT}GPU display{DOT}Full | DF off | DF on"),
                ("cpu", f"{PIPELINE['cpu']}{DOT}Full | DF on (0 dropped) | DF on"),
                ("auto", f"{PIPELINE['auto']}{DOT}Full | DF on (0 dropped){DOT}1920x1080")]   # control: one joint
        got = self.pipeline_verdicts(rows)
        for r in got[:2]:
            with self.subTest(r=r):
                self.assertEqual(r["verdict"], "INVALID", r)
                self.assertTrue(any(x.startswith("PIPELINE_LINES_NOT_APP") for x in r["reasons"]), r)
        self.assertEqual(got[2]["verdict"], "PASS", got[2])

    @staticmethod
    def pipeline_oracle(label: str, badge: str, scopes: bool, scale, joints: int = 0) -> tuple:
        """The verdict decided from the components the app composes the field from (not from the text)."""
        if scopes and badge not in ("CPU", "GPU RB"):
            return "INVALID", "PIPELINE_QUALIFIER_NOT_APP"
        if joints > 1:   # adversary-121ab585 A2: the app's twin has at most two lines, so at most one folded " | "
            return "INVALID", "PIPELINE_LINES_NOT_APP"
        if scale is None:
            return "INVALID", "SCALE_NOT_PROVEN"
        if scale != "Full":
            return "FAIL", "OWNER_SHAPE_SCALE_NOT_FULL"
        named = "cuda" if label == "CUDA (Auto)" and badge in ("GPU RB", "GPU Tex RB", "GPU Tex NR") else ("cpu" if label == "CPU" and badge == "CPU" else "other")
        if named != ("cuda" if label == "CUDA (Auto)" else "cpu"):
            return "FAIL", "the pipeline field names another backend"
        return "PASS", None

    def test_r8_79f89c23_a1_property_the_reader_agrees_with_the_component_oracle(self) -> None:
        """A1 property (FIX-ROUND-CLASS-SWEEP item 4): every field the app's composition can build from label x badge x qualifier x display x scale x tail,
        read by the reader, against the oracle that decides from the components."""
        import itertools
        badges = ("CPU", "GPU Preview", "GPU RB", "GPU Tex RB", "GPU Tex NR")
        scales = ("Full", "Half", "Quarter", "Eighth", "1/3", "Full->Quarter", "Half->Full", None)
        tails = ("", " | DF on (0 dropped)", f"{DOT}1920x1080", " | DF off | DF on")   # the last: adversary-121ab585 A2, a second line joint
        combos = list(itertools.product(("CUDA (Auto)", "CPU"), badges, (False, True), ("GPU", "CPU"), scales, tails))
        rows = []
        for label, badge, scopes, display, scale, tail in combos:
            field = f"{label}: {badge} processing{' - scopes active' if scopes else ''}{DOT}{display} display{'' if scale is None else DOT + scale}{tail}"
            rows.append(("auto" if label == "CUDA (Auto)" else "cpu", field))
        got = self.pipeline_verdicts(rows)
        wrong = []
        for (label, badge, scopes, display, scale, tail), (token, field), r in zip(combos, rows, got):
            verdict, reason = self.pipeline_oracle(label, badge, scopes, scale, tail.count(" | "))
            if r["verdict"] != verdict or (reason is not None and not any(x.startswith(reason) for x in r["reasons"])):
                wrong.append((field, verdict, reason, r))
        self.assertEqual(len(combos), 1280)
        self.assertEqual(wrong, [], f"{len(wrong)} of {len(combos)} disagree; first: {wrong[:3]}")

    def test_r8_79f89c23_a6_the_auto_criteria_key_is_refused_on_every_route_leg(self) -> None:
        """A6: 'auto' keys criteria only on an auto-session leg. The adversary's input (the look display spec, backends ["cuda"], both role maps keyed only
        'auto') and the same key on a speed and an export leg are refused by the schema AND by the runner's shape refusal; the committed specs still pass."""
        import jsonschema
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        rows = [{"metric": "gpuFramesTotal", "op": "gt", "value": 100}]
        look = leg("m16-1243-display-fullscreen-s1")
        speed = leg("m16-1457-native-windowed-s1")
        export = leg("m16-1243-export-prores")
        bad = {
            "A6 adversary input": dict(look, backends=["cuda"], criteria={"acceptance": {"auto": rows}, "supplementary": {"auto": rows}}),
            "speed leg, auto in acceptance": dict(speed, criteria=dict(speed["criteria"], acceptance=dict(speed["criteria"]["acceptance"], auto=rows))),
            "export leg, auto in supplementary": dict(export, criteria=dict(export["criteria"], supplementary=dict(export["criteria"]["supplementary"], auto=rows))),
        }
        good = {"look control": look, "speed control": speed, "export control": export, **{n: leg(n) for n in SESSION_LEGS}}
        for label, spec in bad.items():
            with self.subTest(case=label, route="schema"):
                with self.assertRaises(jsonschema.ValidationError):
                    jsonschema.validate(spec, schema)
        for label, spec in good.items():
            with self.subTest(case=label, route="schema"):
                jsonschema.validate(spec, schema)
        got = AutoDefaultVenueProofShapeTests.shape(self, {**bad, **good})
        for label in bad:
            with self.subTest(case=label, route="shape"):
                self.assertTrue(str(got[label]["shape"] or "").startswith("CRITERIA_SETTING_TOKEN"), got[label])
        for label in good:
            with self.subTest(case=label, route="shape"):
                self.assertIsNone(got[label]["shape"], got[label])


if __name__ == "__main__":
    unittest.main()
