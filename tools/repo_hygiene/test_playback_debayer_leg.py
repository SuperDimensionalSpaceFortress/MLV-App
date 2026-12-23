"""VENUE-LEG-PLAYBACK-DEBAYER-ARG-1: a venue leg can select the playback debayer (CPU Bilinear or AMaZE) and its receipt proves which one ran.

generatorArgs.playbackDebayer ("bilinear" | "amaze") -> Invoke-VenueLeg -> generator -PlaybackDebayer -> the smoke runner's EXISTING -PlaybackDebayer -> the app's
--playback-debayer. FAIL CLOSED: the leg is INVALID (PLAYBACK_DEBAYER_NOT_HONOURED) unless the app's own run log says the debayer was forced, is the one asked for and
stayed in effect, and that no measured frame came from another route, a reduced reconstruction or a proxy. Every refusal has its own typed reason.

The log lines below have the shape of real venue logs (a CPU and a CUDA M16-1243 scale-1 leg). Keys and shapes only: no footage is read and no app is launched.
"""

from __future__ import annotations

import hashlib
import json
import random
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.synthetic_mlv import FRAMES_30S_AT_23976, write_synthetic_mlv
from tools.repo_hygiene.test_dual_venue_evidence import (
    DEBAYER_LEGS,
    DV,
    FIXTURE_IDS,
    GENERATOR,
    MLV_EXT,
    ROOT,
    STUB_GENERATOR,
    EvidenceFactory,
    git,
    lf,
    requires_windows_pwsh,
    run_pwsh_evidence_cases,
    run_pwsh_json,
    run_pwsh_many,
)

KEY = "playbackDebayer"
SHY = chr(0xAD)   # a soft hyphen: culture-aware comparisons ignore it, so "ama<SHY>ze" equals "amaze" under -ceq
BAD_VALUES = ("AMaZE", "Amaze", "AMAZE", "Bilinear", "BILINEAR", "", " ", " amaze", "amaze ", "amaze\n", f"ama{SHY}ze", "auto", "receipt", "amaze-cached",
              1, 0, True, False, None, ["amaze"], [], {"value": "amaze"})
SMOKE_ANCHOR = "-UsePersistedPlaybackSettings "


def policy(forced: str = "1", request: str = "amaze", effective: str = "amaze", prefix: str = "") -> str:
    return (f"{prefix}interaction_trace event=gui_smoke.playback_policy playback_debayer_forced={forced} playback_debayer_request={request}"
            f" playback_debayer_effective={effective} playback_processing_request=subset playback_processing_selected=subset gpu_preview_processing_request=auto"
            " gpu_bilinear_debayer_request=auto gpu_amaze_debayer_request=auto gpu_amaze_texture_present_environment=0 playback_policy_active=1"
            " drop_frame_forced=0 drop_frame=1 scopes_during_playback=hide")


def session_records(backend: str = "cpu", engine: str = "1", session: int = 3, cpu_reduced: str = "0", gpu_reduced: str = "0", reuse_reduced: str = "0",
                    prep_reduced: str = "0", cpu_frames: str | None = None, preview: str = "0", readback: str = "0", texture: str | None = None, bilinear: str | None = None,
                    available: str = "900", prep_frames: str = "900", detail_frames: str = "900", splits: tuple[tuple[str, str], ...] = (("window", "899"),)) -> dict[str, str]:
    """The measured session's own records, keyed by what each one proves. `bilinear` is debayer_basic_u16_avx2_used_frames: the frames presented while Bilinear was the selected
    engine, so 900 of 900 on a Bilinear leg and 0 on an AMaZE one. `splits` (cuda only) is what the AMaZE presenter drew per path, the path's first present left out."""
    cpu_frames = cpu_frames if cpu_frames is not None else ("900" if backend == "cpu" else "0")
    texture = texture if texture is not None else ("0" if backend == "cpu" else "900")
    bilinear = bilinear if bilinear is not None else ("900" if engine == "0" else "0")
    records = {
        "route": (f"playback_smoke.gpu_summary session={session} cpu_frames={cpu_frames} gpu_preview_frames={preview} gpu_recon_readback_frames={readback}"
                  f" gpu_texture_readback_frames=0 gpu_texture_no_readback_frames={texture}"),
        "cpu_recon": (f"playback_smoke.cpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={cpu_reduced} full_recon_frames=900 recon_scale_last=1"
                      ' avg_fullres_fixes_ms=0.000 avg_downsample_ms=0.000 fallback_reason_last="debayered16 reduced recon: preview scale is not 2 or 4"'
                      " notch_frames=0 avg_notch_ms=0.000"),
        "gpu_recon": (f"playback_smoke.gpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={gpu_reduced} full_recon_frames=0 recon_scale_last=0"
                      ' session_scale=1 session_reason="preview scale 1 (full resolution)" fallback_reason_last="" clip_dims_busy_refusals=0 retained_outstanding=1'),
        "prep": (f"playback_smoke.prep_summary session={session} frames={prep_frames} cpu_route_frames=900 avg_playback_prep_worker_build_ms=39.265 fused8_frames=900"
                 f" reduced_frames={prep_reduced} playback_prep_reduced_factor=1 playback_prep_reduced_refusal_reason=scale_1 refusal_counts=scale_1:900"
                 " avg_playback_prep_region_image_set_pixmap_ms=3.193 avg_playback_prep_region_image_release_ms=0.004"),
        "reuse": (f"playback_smoke.debayered16_recon_reuse_summary session={session} scope=presented_frames debayered16_recon_consumed_frames=900"
                  ' debayered16_own_recon_frames=0 avg_recon_worker_llrawproc_ms=12.500 avg_render_llrawproc_ms=0.100 debayered16_fallback_reason_last="" refused_acquisition_failed=0'
                  " refused_gpu_playback_recon=0 refused_settings_changed_during_recon=0 refused_settings_changed_since_recon=0"
                  f" reduced_consumed_frames={reuse_reduced} honour_scale_refusal_last=scale_unsupported"
                  " honour_scale_refusal_counts=scale_unsupported:900"),
        "engine": (f"playback_smoke.debayer_detail_summary session={session} frames={detail_frames} avg_debayered_frame_ms=1.528 avg_debayer_exclusive_ms=1.400 avg_debayer_wb_prepare_ms=0.000"
                   f" avg_debayer_ca_ms=0.000 avg_debayer_kernel_ms=1.300 avg_debayer_wb_undo_ms=0.000 avg_debayer_pipeline_other_ms=0.128 debayer_engine_mode_last={engine}"
                   f" debayer_basic_u16_avx2_available_frames={available} debayer_basic_u16_avx2_used_frames={bilinear}"),
    }
    if backend == "cuda":
        for path, frames in splits:
            records[f"split {path}"] = (f"playback_smoke.texture_present_split session={session} path={path} frames={frames} painted={frames} first_wall_ms=12.166"
                                        " any_slip_events=0 any_slip_avg_draw_total_ms=0.000 any_slip_avg_amaze_kernel_ms=0.000 any_slip_avg_amaze_handoff_ms=0.000")
    return records


def frame_records(scales: list[int], session: int = 3) -> list[str]:
    """The per-present records a job that keeps the app's frame log on (a heavy leg) has: one per presented frame, index 1 to n."""
    return [f"playback_smoke.frame session={session} index={i} elapsed_ms={i * 40}.000 interval_ms=40.000 display_frame={i - 1} position={i - 1} serial={i} scale_request=1"
            f" scale_active={scale} processed8_ms=na still_drawing=0 prep_region_total_ms=0.000 prep_region_unattributed_ms=0.000 processed8_measured=0 processed16_measured=0"
            for i, scale in enumerate(scales, 1)]


def spec_for(value: object, backend: str = "cpu", scale: int = 1, **args: object) -> dict:
    return {"backends": [backend], "scaleFactor": scale, "generatorArgs": {KEY: value, **args}}


def run_log(policy_lines: list[str], records: dict[str, str], scale_active: str = "1", extra: list[str] | None = None, presented: str = "900") -> str:
    return "\n".join([*policy_lines, "playback_smoke.measured_session id=3", *records.values(), *(extra or []),
                      f"playback_smoke.summary session=3 reason=play-stop presented_frames={presented} scale_request_last=1 scale_active_last={scale_active}"
                      f' gui_fps_status_text="Playback: 23 fps" run_nonce={"ab" * 16}']) + "\n"


def bump(line: str) -> str:
    """The same record with one of its own facts changed (its first number after the session or id)."""
    if "playback_policy" in line:
        return line.replace("playback_debayer_forced=1", "playback_debayer_forced=0")
    if "measured_session" in line:
        return line.replace("id=3", "id=4")
    head, rest = line.split(" session=3 ", 1)
    return f"{head} session=3 " + re.sub(r"(?<==)([0-9]+)(?=\s|$)", lambda m: str(int(m.group(1)) + 1), rest, count=1)


def marker_of(line: str) -> str:
    return "gui_smoke.playback_policy" if "playback_policy" in line else line.split(" ", 1)[0]


def first_field(line: str) -> tuple[str, str]:
    """The record's head and its first field after the session."""
    head = "interaction_trace event=gui_smoke.playback_policy" if "playback_policy" in line else line.split(" ", 1)[0]
    fields = line[len(head) + 1:].split(" ")
    return head, fields[1] if fields[0].startswith("session=") else fields[0]


# one record -> the lines that take its place. Every one of these must refuse, whatever the record: the evidence is gone, doubled, contradicted, cut or not the app's own shape.
DAMAGE = {
    "gone": lambda l: [],
    "twice": lambda l: [l, l],
    "a conflicting copy first": lambda l: [bump(l), l],
    "a conflicting copy last": lambda l: [l, bump(l)],
    "an upper-case conflicting copy": lambda l: [l, bump(l).replace(marker_of(l), marker_of(l).upper())],
    "an upper-case marker": lambda l: [l.replace(marker_of(l), marker_of(l).upper())],
    "a conflicting copy naming two sessions": lambda l: [l, bump(l).replace(" session=3 ", " session=4 session=3 ") if " session=3 " in l else bump(l) + " session=4 session=3"],
    "a second session at the end": lambda l: [l + " session=4 session=3"],
    "its session in another spelling": lambda l: [l, bump(l).replace(" session=3 ", " session=03 ")] if " session=3 " in l else [l, bump(l).replace("=", "=+", 1)],
    "its first field twice": lambda l: [f"{l} {first_field(l)[1]}"],
    "its first field only in a bracket prefix": lambda l: [f"[ {first_field(l)[1]} ] " + l.replace(" " + first_field(l)[1], "", 1)],
    "its first field in another case": lambda l: [l.replace(first_field(l)[1], first_field(l)[1].upper(), 1)],
    "cut inside its last field": lambda l: [l[:l.rindex("=") + 1]],
    "cut before its last field": lambda l: [l[:l.rindex(" ")]],
    "inside another record": lambda l: ["run_metadata note " + l],
    "its last field behind a location": lambda l: [l[:l.rindex(" ")] + " (C:/build" + l[l.rindex(" "):] + "/x.cpp:12)"],
    "two spaces": lambda l: [l.replace(" ", "  ", 1)],
    "no value": lambda l: [l + " note="],
}


class PlaybackDebayerLegSpecTests(unittest.TestCase):
    """The schema, the six comparison legs and the runner's argument mapping."""

    def setUp(self) -> None:
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is required")
        self.jsonschema = jsonschema
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        self.leg = json.loads((DV / "legs" / "m16-1243-pace-cinematic-fullscreen-s1.json").read_text(encoding="utf-8"))

    def spec(self, value: object, backends: list[str], **over: object) -> dict:
        criteria = {role: {b: self.leg["criteria"][role][b] for b in backends} for role in self.leg["criteria"]}
        return dict(self.leg, backends=backends, criteria=criteria, generatorArgs=dict(self.leg["generatorArgs"], **{KEY: value}), **over)

    def test_the_schema_takes_exactly_the_two_values(self) -> None:
        for value, backends in (("bilinear", ["cpu"]), ("amaze", ["cpu"]), ("amaze", ["cuda"]), ("amaze", ["cuda", "cpu"])):
            with self.subTest(value=value, backends=backends):
                self.jsonschema.validate(self.spec(value, backends), self.schema)
        for value in BAD_VALUES:
            with self.subTest(refused=repr(value)):
                with self.assertRaises(self.jsonschema.ValidationError):
                    self.jsonschema.validate(self.spec(value, ["cpu"]), self.schema)

    def test_the_schema_refuses_cuda_bilinear_and_a_reduced_scale(self) -> None:
        for name, bad in (("cuda", self.spec("bilinear", ["cuda"])), ("cuda and cpu", self.spec("bilinear", ["cuda", "cpu"])),
                          ("scale 2", self.spec("amaze", ["cpu"], scaleFactor=2)), ("scale 4", self.spec("bilinear", ["cpu"], scaleFactor=4)),
                          ("accepted scale 2", self.spec("bilinear", ["cpu"], acceptedEffectiveScale={"cpu": 2})),
                          ("accepted scale 2 of the other backend", self.spec("amaze", ["cpu"], acceptedEffectiveScale={"cpu": 1, "cuda": 2}))):
            with self.subTest(refused=name):
                with self.assertRaises(self.jsonschema.ValidationError):
                    self.jsonschema.validate(bad, self.schema)
        self.jsonschema.validate(self.spec("amaze", ["cpu"], acceptedEffectiveScale={"cpu": 1}), self.schema)
        self.jsonschema.validate(self.spec("amaze", ["cpu"], scaleFactor=1.0, acceptedEffectiveScale={"cpu": 1.0}), self.schema)
        plain = dict(self.leg, acceptedEffectiveScale={"cpu": 2})
        self.jsonschema.validate(plain, self.schema)   # a leg that names no debayer keeps its override

    def test_the_six_comparison_legs_differ_only_in_what_is_compared(self) -> None:
        """Three arms, each paced and unpaced: M16-1243, fullscreen, scale 1, Look Assist ON, the same 25 s window. Each leg is its committed template except legId,
        card, playSeconds, backends (with that backend's criteria) and the key, so an arm differs from the next one only in the backend and the debayer."""
        self.assertEqual(len(DEBAYER_LEGS), 6)
        arms = set()
        for rel, source_rel in DEBAYER_LEGS.items():
            with self.subTest(leg=rel):
                leg = json.loads((DV / rel).read_text(encoding="utf-8"))
                source = json.loads((DV / source_rel).read_text(encoding="utf-8"))
                self.jsonschema.validate(leg, self.schema)
                self.assertEqual(leg["legId"], Path(rel).stem)
                backend = leg["backends"][0]
                value = leg["generatorArgs"][KEY]
                pace = "unpaced" if leg["generatorArgs"].get("unpaced") else "paced"
                self.assertEqual(leg["legId"], f"m16-1243-debayer-{backend}-{value}-{pace}-fullscreen-s1")
                arms.add((backend, value, pace))
                self.assertEqual((leg["clipId"], leg["displayMode"], leg["scaleFactor"], leg["playSeconds"], leg["legType"]), ("M16-1243", "fullscreen", 1, 25, "speed"))
                self.assertIs(leg["generatorArgs"]["forceLookAssist"], True)
                self.assertNotIn(KEY, source["generatorArgs"])
                source.update(legId=leg["legId"], card="VENUE-LEG-PLAYBACK-DEBAYER-ARG-1", playSeconds=25, backends=[backend],
                              generatorArgs=dict(source["generatorArgs"], **{KEY: value}),
                              criteria={role: {backend: source["criteria"][role][backend]} for role in source["criteria"]})
                self.assertEqual(leg, source)
        self.assertEqual(arms, {(b, v, p) for b, v in (("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")) for p in ("paced", "unpaced")})

    def test_no_other_leg_names_the_key_and_no_leg_set_gained_one(self) -> None:
        for path in sorted((DV / "legs").glob("*.json")):
            if "legs/" + path.name not in DEBAYER_LEGS:
                with self.subTest(leg=path.name):
                    self.assertNotIn(KEY, json.loads(path.read_text(encoding="utf-8")).get("generatorArgs") or {})
        for path in sorted((DV / "legsets").glob("*.json")):
            self.assertNotIn("m16-1243-debayer-", path.read_text(encoding="utf-8"), path.name)

    def test_the_smoke_runner_already_takes_both_values(self) -> None:
        smoke = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertRegex(smoke, r'\[ValidateSet\("[^)]*"\)\]\s+\[string\]\$PlaybackDebayer')
        self.assertIn('"--playback-debayer=$PlaybackDebayer"', smoke)


@requires_windows_pwsh
class PlaybackDebayerSpecRefusalTests(unittest.TestCase):
    """Get-DvLegSpecShapeRefusal: a bad value, an unsupported pair or a reduced scale is refused before a job is generated, for the leg and every batch preflight."""

    def refusals(self, specs: list[dict]) -> list[str | None]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "specs.json"
            path.write_text(json.dumps(specs), encoding="utf-8")
            proc, out = run_pwsh_json("$specs = Get-Content -Raw -LiteralPath $env:DVE_SPECS -Encoding utf8 | ConvertFrom-Json -NoEnumerate\n"
                                      "ConvertTo-Json -InputObject @($specs | ForEach-Object { [ordered]@{ r = (Get-DvLegSpecShapeRefusal -Spec $_) } }) -Compress",
                                      DVE_SPECS=str(path))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        return [row["r"] for row in out]

    @staticmethod
    def full(value: object, backends: object = ("cpu",), scale: object = 1) -> dict:
        return {"schema": "mlv-app/dual-venue-leg/v1", "legId": "unit", "legType": "speed", "backends": list(backends) if isinstance(backends, tuple) else backends,
                "scaleFactor": scale, "generatorArgs": {KEY: value}}

    def test_every_bad_value_is_refused_by_name_and_both_good_ones_pass(self) -> None:
        got = self.refusals([self.full(v) for v in BAD_VALUES])
        for value, refusal in zip(BAD_VALUES, got):
            with self.subTest(value=repr(value)):
                self.assertIsNotNone(refusal)
                self.assertIn('generatorArgs.playbackDebayer must be "bilinear" or "amaze"', refusal)
        self.assertEqual(self.refusals([self.full("bilinear"), self.full("amaze"), self.full("amaze", ("cuda",)), self.full("amaze", ("cuda", "cpu"))]), [None] * 4)
        absent = self.full("amaze")
        del absent["generatorArgs"][KEY]
        self.assertEqual(self.refusals([absent]), [None], "absent stays 'not asked for'")

    def test_bilinear_is_refused_by_name_on_anything_but_cpu(self) -> None:
        cases = [("cuda",), ("cuda", "cpu"), ("cpu", "cuda"), ("CUDA",), ("gl",), (), "cuda", None]
        for backends, refusal in zip(cases, self.refusals([self.full("bilinear", b) for b in cases])):
            with self.subTest(backends=backends):
                self.assertIsNotNone(refusal)
                self.assertIn("PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED", refusal)

    def test_a_scale_that_renders_reduced_is_refused(self) -> None:
        self.assertEqual(self.refusals([self.full("amaze", scale=s) for s in (1, 1.0)]), [None, None], "1.0 is the number the schema's const 1 accepts")
        cases = [2, 4, 8, 2.0, "1", 1.5, None, True, [1]]
        for scale, refusal in zip(cases, self.refusals([self.full("amaze", scale=s) for s in cases])):
            with self.subTest(scale=scale):
                self.assertIsNotNone(refusal)
                self.assertIn("generatorArgs.playbackDebayer needs scaleFactor 1", refusal)

    def test_r3_an_accepted_scale_other_than_1_is_refused(self) -> None:
        """Adversary A6: acceptedEffectiveScale {"cpu": 2} beside scaleFactor 1 reached the lease, and no run could then pass."""
        bad = [{"cpu": 2}, {"cuda": 2}, {"cpu": 1, "cuda": 16}, {"cpu": 0}, {"cpu": -1}, {"cpu": "1"}, {"cpu": True}, {"cpu": 2.0}, {"cpu": 1.5}, {"cpu": None}, {"cpu": [1]}, {"CPU": 2}]
        for accepted, refusal in zip(bad, self.refusals([dict(self.full("bilinear"), acceptedEffectiveScale=a) for a in bad])):
            with self.subTest(accepted=accepted):
                self.assertIsNotNone(refusal)
                self.assertIn("acceptedEffectiveScale", refusal)
        self.assertEqual(self.refusals([dict(self.full("bilinear"), acceptedEffectiveScale={"cpu": one}) for one in (1, 1.0)]), [None, None])

    def test_r3_a_debayer_leg_spells_its_backends_one_way(self) -> None:
        bad = [("CPU",), ("Cuda",), ("cuda", "CPU"), (f"c{SHY}pu",), ("gl",), (), "cpu", None, (1,)]
        for backends, refusal in zip(bad, self.refusals([self.full("amaze", b) for b in bad])):
            with self.subTest(backends=backends):
                self.assertIsNotNone(refusal)

    def test_r3_every_entry_point_canonicalises_the_backend_before_it_is_used(self) -> None:
        """Adversary A7 on 3770689d and A5 on 96300b01: ValidateSet accepts -Backend CPU, and c<soft hyphen>pu, and keeps the spelling. The first use of $Backend in each script that
        takes one is the same guard; it is run here behind the script's own ValidateSet, so what comes out is cuda, cpu or a refusal."""
        takers = sorted(p.name for p in DV.glob("*.ps1") if re.search(r"ValidateSet\('cuda', 'cpu'\)\]\[string\]\$Backend", p.read_text(encoding="utf-8")))
        self.assertEqual(takers, ["Invoke-VenueChain.ps1", "Invoke-VenueLeaseBatch.ps1", "Invoke-VenueLeg.ps1"])
        guards = set()
        for name in takers:
            text = lf((DV / name).read_text(encoding="utf-8"))
            body = text[text.index("$ErrorActionPreference = 'Stop'"):]
            code = "\n".join(l for l in body.splitlines() if not l.lstrip().startswith("#"))
            start = code.index("$Backend") - 4
            self.assertTrue(code[start:].startswith("if ($Backend) {\n"), (name, code[start:start + 200]))
            guards.add(code[start:code.index("\n}\n", start) + 3])
        self.assertEqual(len(guards), 1, guards)
        typed = ["cpu", "CPU", "Cuda", f"c{SHY}pu", f"{SHY}cuda", "cu\u200bda", ""]
        proc, out = run_pwsh_json("function Get-Canonical { param([ValidateSet('cuda', 'cpu')][string]$Backend = '')\n" + guards.pop() + "\n$Backend }\n"
                                  "ConvertTo-Json -Compress -InputObject @($env:DVE_TYPED | ConvertFrom-Json | ForEach-Object { $t = $_\n"
                                  "  try { if ($t) { Get-Canonical -Backend $t } else { [string](Get-Canonical) } } catch { 'REFUSED' } })", DVE_TYPED=json.dumps(typed))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(out, ["cpu", "cpu", "cuda", "REFUSED", "REFUSED", "REFUSED", ""])

    def test_r3_a_plan_and_the_preflight_refuse_a_backend_that_only_looks_like_one(self) -> None:
        batch = (DV / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("if ($be -notmatch '\\A(?:cuda|cpu)\\z') { Stop-PlanRefused 'BAD_BACKEND'", batch)
        spec = json.dumps(dict(self.full("amaze"), card="unit", playSeconds=25, clipId="M16-1243"))
        proc, out = run_pwsh_json(f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -DisableNameChecking\n$bytes = [Text.Encoding]::UTF8.GetBytes($env:DVE_SPEC)\n"
                                  "ConvertTo-Json -Compress -InputObject @($env:DVE_TYPED | ConvertFrom-Json | ForEach-Object {\n"
                                  "  [string](Get-VenueLegSpecRefusal -Bytes $bytes -Path 'unit.json' -Backend $_ -PlannedLegType playback).code })",
                                  DVE_SPEC=spec, DVE_TYPED=json.dumps(["cpu", f"c{SHY}pu"]))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(out[0], "")
        self.assertNotEqual(out[1], "", "a soft hyphen in the backend must not pass the preflight")

    def test_r3_the_strict_reader_refuses_a_repeated_member(self) -> None:
        """Adversary A9: ConvertFrom-Json keeps the last of two members, so null then "amaze" read as amaze on the direct leg."""
        good = json.dumps(self.full("amaze"))
        one = f'"{KEY}": "amaze"'
        self.assertEqual(good.count(one), 1)
        texts = [good, good.replace(one, f'"{KEY}": null, {one}'), good.replace(one, f'"playback\\u0044ebayer": "bilinear", {one}'), good.replace(one, f'"PLAYBACKDEBAYER": "bilinear", {one}'),
                 good.replace('"legId"', '"generatorArgs": {}, "legId"'), "[" + good + "]", "", "{"]
        proc, out = run_pwsh_json("ConvertTo-Json -InputObject @($env:DVE_TEXTS | ConvertFrom-Json | ForEach-Object { [ordered]@{ r = (Get-DvLegSpecTextRefusal -SpecText $_) } }) -Compress",
                                  DVE_TEXTS=json.dumps(texts))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual([row["r"] is None for row in out], [True] + [False] * 7, out)

    def test_the_batch_preflight_refuses_the_same_spec_before_a_lease(self) -> None:
        for value, code in (("AMaZE", "LEG_SPEC_INVALID"), ("amaze", "")):
            with self.subTest(value=value), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "spec.json"
                spec = dict(self.full(value), card="unit", playSeconds=25, clipId="M16-1243")
                path.write_text(json.dumps(spec), encoding="utf-8")
                proc, out = run_pwsh_json(f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -DisableNameChecking\n"
                                          "Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes($env:DVE_SPEC)) -Path 'unit.json' -Backend cpu -PlannedLegType playback"
                                          " | Select-Object code, reason | ConvertTo-Json -Compress", DVE_SPEC=str(path))
                self.assertIsNotNone(out, proc.stdout + proc.stderr)
                self.assertEqual(out["code"], code, out)


@requires_windows_pwsh
class PlaybackDebayerGeneratorTests(unittest.TestCase):
    """The generator adds exactly `-PlaybackDebayer <value> ` to the one smoke command; without it (or empty) the job is the same job, byte for byte."""

    CPU = ["-Backend", "cpu", "-ScaleFactor", "1"]
    CUDA = ["-Backend", "cuda", "-ScaleFactor", "1"]
    UNPACED = ["-Unpaced", "-SwapInterval", "0"]
    GOOD = {"cpu": (CPU, None), "cpu-empty": (CPU, ""), "cpu-bilinear": (CPU, "bilinear"), "cpu-amaze": (CPU, "amaze"), "cuda": (CUDA, None), "cuda-amaze": (CUDA, "amaze"),
            "cpu-unpaced": ([*CPU, *UNPACED], None), "cpu-unpaced-bilinear": ([*CPU, *UNPACED], "bilinear"), "cpu-unpaced-amaze": ([*CPU, *UNPACED], "amaze"),
            "cuda-unpaced": ([*CUDA, *UNPACED], None), "cuda-unpaced-amaze": ([*CUDA, *UNPACED], "amaze")}
    BAD = {"case": (CPU, "AMaZE"), "case-2": (CPU, "Bilinear"), "auto": (CPU, "auto"), "soft-hyphen": (CPU, f"ama{SHY}ze"), "cuda-bilinear": (CUDA, "bilinear")}

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="debayer-gen-")
        cls.tmp = Path(cls._tmp.name)
        head = git("rev-parse", "HEAD")
        repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(repo)], check=True)
        subprocess.run(["git", "-C", str(repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(repo), "checkout", "-q", head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        cls.out, commands, keys = {}, [], []
        for key, (shape, value) in {**cls.GOOD, **cls.BAD}.items():
            cls.out[key] = cls.tmp / f"{key}.job.ps1"
            keys.append(key)
            commands.append(["-File", str(GENERATOR), "-SourceCommit", head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0], "-FixtureSha256", "cd" * 32,
                             "-RepoRoot", str(repo), "-OutFile", str(cls.out[key]), *shape, *([] if value is None else ["-PlaybackDebayer", value])])
        cls.proc = dict(zip(keys, run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_bytes().decode("utf-8")

    def test_each_value_reaches_the_one_smoke_command_and_changes_nothing_else(self) -> None:
        for key, (_shape, value) in self.GOOD.items():
            if not value:
                continue
            with self.subTest(job=key):
                text, plain = self.job(key), self.job(key.rsplit("-", 1)[0])
                self.assertEqual(text.count("-PlaybackDebayer"), 1)
                line = next(l for l in text.splitlines() if "-PlaybackDebayer" in l)
                self.assertRegex(line, r'^\s*\$cmd = "& ')
                self.assertIn(f"{SMOKE_ANCHOR}-PlaybackDebayer {value} ", line)
                self.assertEqual("-DropFrameMode off" in line, "unpaced" in key, "an unpaced job turns drop-frame off, a paced one does not")
                self.assertEqual(text.replace(f"-PlaybackDebayer {value} ", ""), plain, "the switch is the only difference")

    def test_an_absent_or_empty_value_is_the_same_job_byte_for_byte(self) -> None:
        self.assertEqual(self.job("cpu-empty"), self.job("cpu"))
        for key in ("cpu", "cuda", "cpu-unpaced", "cuda-unpaced"):
            self.assertNotIn("PlaybackDebayer", self.job(key), key)

    def test_a_bad_value_or_pair_writes_no_job(self) -> None:
        for key in self.BAD:
            with self.subTest(refused=key):
                self.assertNotEqual(self.proc[key].returncode, 0)
                self.assertFalse(self.out[key].exists())
                self.assertIn("PlaybackDebayer", self.proc[key].stdout + self.proc[key].stderr)
        self.assertIn("DUAL_VENUE_PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED", self.proc["cuda-bilinear"].stdout + self.proc["cuda-bilinear"].stderr)


def cases() -> dict[str, tuple[dict, str, str | None]]:
    """name -> (spec, run log, the typed reason; None = honoured). Shared by the pure reader, the runner and the validator tests."""
    ok, cpu, cuda = [policy()], session_records(), session_records("cuda")
    bil = [policy(request="bilinear", effective="bilinear")]
    amaze = spec_for("amaze")
    out: dict[str, tuple[dict, str, str | None]] = {
        "cpu amaze": (amaze, run_log(ok, cpu), None),
        "cpu bilinear": (spec_for("bilinear"), run_log(bil, session_records(engine="0")), None),
        "cuda amaze": (spec_for("amaze", "cuda"), run_log(ok, cuda), None),
        "log prefix and location": (amaze, run_log([policy(prefix="[2026-12-10T13:43:46.772Z] [INFO] [0x27ed8] ") + " (C:/build (x)/MainWindow.cpp:11694)"], cpu), None),
        "another session is not read": (amaze, run_log(ok, cpu, extra=list(session_records(session=4, engine="0", cpu_reduced="9", cpu_frames="0").values())), None),
        "policy line missing": (amaze, run_log([], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_MISSING"),
        "no log": (amaze, "", "PLAYBACK_DEBAYER_POLICY_LINE_MISSING"),
        "policy line twice": (amaze, run_log([policy(), policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "conflicting policy lines": (amaze, run_log([policy(effective="bilinear"), policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field missing": (amaze, run_log([policy().replace(" playback_debayer_effective=amaze", "")], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field twice": (amaze, run_log([policy() + " playback_debayer_effective=bilinear"], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field twice, other case": (amaze, run_log([policy() + " Playback_Debayer_Forced=0"], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy line cut short": (amaze, run_log([policy().split(" playback_processing_request", 1)[0]], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy text inside another record": (amaze, run_log(["run_metadata note " + policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "not forced": (amaze, run_log([policy(forced="0")], cpu), "PLAYBACK_DEBAYER_NOT_FORCED"),
        "forced is not a bit": (amaze, run_log([policy(forced="2")], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "another request": (amaze, run_log([policy(request="auto")], cpu), "PLAYBACK_DEBAYER_REQUEST_MISMATCH"),
        "another effective": (amaze, run_log([policy(effective="bilinear")], cpu), "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "effective is the cached variant": (amaze, run_log([policy(effective="amaze-cached")], cpu), "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "effective is the receipt's": (spec_for("bilinear"), run_log([policy(request="bilinear", effective="receipt")], session_records(engine="0")),
                                       "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "no measured session": (amaze, "\n".join([*ok, *cpu.values()]) + "\n", "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"),
        "the engine switched": (amaze, run_log(ok, session_records(engine="0")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "the engine switched, bilinear": (spec_for("bilinear"), run_log(bil, session_records(engine="1")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "the engine was never reported": (amaze, run_log(ok, session_records(engine="-1")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "cpu reduced recon": (amaze, run_log(ok, session_records(cpu_reduced="1")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "gpu reduced recon": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", gpu_reduced="900")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "reduced recon consumed": (amaze, run_log(ok, session_records(reuse_reduced="899")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "prep proxy": (amaze, run_log(ok, session_records(prep_reduced="1")), "PLAYBACK_DEBAYER_PROXY"),
        "rendered at half scale": (amaze, run_log(ok, cpu, scale_active="2"), "PLAYBACK_DEBAYER_PROXY"),
        "cuda leg fell back to the cpu": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", cpu_frames="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg on the preview route": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", preview="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg read back for a cpu debayer": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", readback="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg with no gpu frame": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", texture="0")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cpu leg with a gpu frame": (amaze, run_log(ok, session_records(texture="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cpu leg with no cpu frame": (amaze, run_log(ok, session_records(cpu_frames="0")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda bilinear": (spec_for("bilinear", "cuda"), run_log(bil, session_records("cuda", engine="0")), "PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED"),
        "a value the spec may not name": (spec_for("AMaZE"), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
        "a null value": (spec_for(None), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
        "a list holding a good value": (spec_for(["amaze"]), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
    }
    for name in cpu:   # each record absent, doubled, or with its number unreadable
        without = {k: v for k, v in cpu.items() if k != name}
        out[f"{name} record missing"] = (amaze, run_log(ok, without), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
        out[f"{name} record of another session only"] = (amaze, run_log(ok, {**without, name: session_records(session=4)[name]}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
        out[f"{name} record twice"] = (amaze, run_log(ok, cpu, extra=[cpu[name].replace("=0", "=7", 1)]), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["engine field missing"] = (amaze, run_log(ok, {**cpu, "engine": cpu["engine"].replace(" debayer_engine_mode_last=1", "")}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["engine field twice"] = (amaze, run_log(ok, {**cpu, "engine": cpu["engine"] + " debayer_engine_mode_last=0"}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["route count is no number"] = (amaze, run_log(ok, session_records(cpu_frames="na")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["a negative count hides a positive one"] = (amaze, run_log(ok, session_records(preview="1", readback="-1")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["prep count is no number"] = (amaze, run_log(ok, session_records(prep_reduced="na")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["scale is not reported"] = (amaze, run_log(ok, cpu).replace(" scale_active_last=1", ""), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    return out


def r3_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r3: the adversary's exact inputs on 3770689d (A1 to A5), each with a close variant. All of them but the ones marked None read HONOURED there."""
    ok, cpu = [policy()], session_records()
    bil = [policy(request="bilinear", effective="bilinear")]
    amaze, bilinear, cuda = spec_for("amaze"), spec_for("bilinear"), spec_for("amaze", "cuda")
    engine, route, unreadable = "PLAYBACK_DEBAYER_ENGINE_MISMATCH", "PLAYBACK_DEBAYER_ROUTE_MISMATCH", "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
    good = run_log(ok, cpu)
    two_plays = "\n".join(["playback_smoke.measured_session id=4", *session_records(session=4, engine="0").values(),
                           f"playback_smoke.summary session=4 presented_frames=900 scale_active_last=2 run_nonce={'ab' * 16}"]) + "\n"
    summary = good.splitlines()[-1]
    return {
        "A1 one Bilinear frame in an AMaZE leg": (amaze, run_log(ok, session_records(bilinear="1")), engine),
        "A1 the old fixture, every frame Bilinear and AMaZE last": (amaze, run_log(ok, session_records(bilinear="900")), engine),
        "A1 one frame of another engine in a Bilinear leg": (bilinear, run_log(bil, session_records(engine="0", bilinear="899")), engine),
        "A1 a Bilinear frame in a CUDA leg": (cuda, run_log(ok, session_records("cuda", bilinear="1")), engine),
        "A1 the AVX2 path was missing on one frame": (amaze, run_log(ok, session_records(available="899")), unreadable),
        "A1 the AVX2 path was never there": (amaze, run_log(ok, session_records(available="0")), unreadable),
        "A1 CUDA, one frame from another presenter": (cuda, run_log(ok, session_records("cuda", splits=(("window", "898"),))), engine),
        # 17 of the 21 real CUDA scale-1 logs come from builds that end the record at any_slip_avg_amaze_handoff_ms (the fixture); later builds append these fields
        "A1 CUDA, a later build's longer presenter record": (cuda, run_log(ok, {k: v + (" amaze_route=slot amaze_route_inline=0 amaze_route_slot=899 amaze_route_bridge=0 amaze_route_gl_compute=0"
                                                                                       if k == "split window" else "") for k, v in session_records("cuda").items()}), None),
        "A1 CUDA, no presenter count": (cuda, run_log(ok, session_records("cuda", splits=())), unreadable),
        "A1 CUDA, both present paths": (cuda, run_log(ok, session_records("cuda", splits=(("window", "499"), ("viewport", "399")))), None),
        "A1 CUDA, both present paths, one frame short": (cuda, run_log(ok, session_records("cuda", splits=(("window", "499"), ("viewport", "398")))), engine),
        "A2 one of 900 frames": (amaze, run_log(ok, session_records(cpu_frames="1")), route),
        "A2 more frames than were presented": (amaze, run_log(ok, session_records(cpu_frames="999999999")), route),
        "A2 one frame short": (amaze, run_log(ok, session_records(cpu_frames="899")), route),
        "A2 one frame over": (amaze, run_log(ok, session_records(cpu_frames="901")), route),
        "A2 CUDA one frame short": (cuda, run_log(ok, session_records("cuda", texture="899")), route),
        "A2 the detail record names other frames": (amaze, run_log(ok, session_records(detail_frames="899")), unreadable),
        "A2 the prep record names other frames": (amaze, run_log(ok, session_records(prep_frames="901")), unreadable),
        "A2 nothing was presented": (amaze, run_log(ok, session_records(cpu_frames="0", prep_frames="0", detail_frames="0", available="0"), presented="0"), unreadable),
        "A3 session=4 session=3": (amaze, good + "playback_smoke.debayer_detail_summary session=4 session=3 frames=900 debayer_engine_mode_last=0\n", unreadable),
        "A3 an upper-case record": (amaze, good + "PLAYBACK_SMOKE.DEBAYER_DETAIL_SUMMARY session=3 frames=900 debayer_engine_mode_last=0\n", unreadable),
        "A3 a second session field": (amaze, run_log(ok, {**cpu, "engine": cpu["engine"] + " session=4"}), unreadable),
        "A3 an upper-case session field": (amaze, run_log(ok, {**cpu, "engine": cpu["engine"] + " SESSION=4"}), unreadable),
        "A4 a field in the bracket prefix": (amaze, run_log(ok, {**cpu, "route": "[ cpu_frames=900 ] " + cpu["route"].replace(" cpu_frames=900", "")}), unreadable),
        "A4 a policy line cut at its equals sign": (amaze, run_log([policy().split("playback_processing_request=")[0] + "playback_processing_request="], cpu),
                                                    "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "A4 a policy line cut one field later": (amaze, run_log([policy().split(" playback_processing_selected=")[0]], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "A5 a second measured session": (amaze, good + two_plays, unreadable),
        "A5 the same measured session twice": (amaze, good + "playback_smoke.measured_session id=3\n", unreadable),
        "A5 an earlier summary at scale 2": (amaze, good.replace(summary, summary.replace("scale_active_last=1", "scale_active_last=2") + "\n" + summary), unreadable),
        "A5 the CPU recon record repeated byte for byte": (amaze, run_log(ok, cpu, extra=[cpu["cpu_recon"]]), unreadable),
        "A5 the summary repeated byte for byte": (amaze, good + summary + "\n", unreadable),
        "a log that ends inside its last line": (amaze, good[:-1], unreadable),
        "a whole record of another session": (amaze, good + session_records(session=4, engine="0")["engine"] + "\n", None),
        "a cut record of another session": (amaze, good + "playback_smoke.debayer_detail_summary session=4 frames=900\n", unreadable),
    }


def r3b_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r3, second pass: the adversary's inputs on 96300b01 (its A1 to A4 and A8), with their variants."""
    ok, cpu, amaze, cuda = [policy()], session_records(), spec_for("amaze"), spec_for("amaze", "cuda")
    unreadable, no_policy, proxy = "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE", "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE", "PLAYBACK_DEBAYER_PROXY"
    good, one = run_log(ok, cpu), [1] * 900
    swap = lambda name, old, new: run_log(ok, {**cpu, name: cpu[name].replace(old, new)})
    other = session_records(session=4)
    located = lambda name, path: run_log(ok, {**cpu, name: f"{cpu[name]} ({path}/MainWindow.cpp:39856)"})
    out: dict[str, tuple[dict, str, str | None]] = {
        "A1 a second event on the policy line": (amaze, run_log([policy() + " event=gui_smoke.visual_state"], cpu), no_policy),
        "A1 the same event twice": (amaze, run_log([policy() + " event=gui_smoke.playback_policy"], cpu), no_policy),
        "A1 a GPU recon record of three fields": (amaze, run_log(ok, {**cpu, "gpu_recon": "playback_smoke.gpu_dualiso_recon_scale_summary session=3 reduced_recon_frames=0 retained_outstanding=banana"}), unreadable),
        "A1 a GPU recon record of three fields, a count at its end": (amaze, run_log(ok, {**cpu, "gpu_recon": "playback_smoke.gpu_dualiso_recon_scale_summary session=3 reduced_recon_frames=0 retained_outstanding=0"}), unreadable),
        "A1 retained_outstanding is no count": (amaze, swap("gpu_recon", "retained_outstanding=1", "retained_outstanding=banana"), unreadable),
        "A1 retained_outstanding is unknown": (amaze, swap("gpu_recon", "retained_outstanding=1", "retained_outstanding=unknown"), None),
        "A1 a negative full_recon_frames": (amaze, swap("gpu_recon", "full_recon_frames=0", "full_recon_frames=-1"), unreadable),
        "A1 a negative count no rule reads": (amaze, swap("prep", "fused8_frames=900", "fused8_frames=-900"), unreadable),
        "A1 a negative count in the presenter record": (cuda, run_log(ok, {k: v.replace(" frames=899 ", " frames=899 tail_frames=-1 ") for k, v in session_records("cuda").items()}), unreadable),
        "A2 another session's cut detail record": (amaze, good + "playback_smoke.debayer_detail_summary session=4 debayer_basic_u16_avx2_used_frames=1\n", unreadable),
        "A2 another session's cut route record": (amaze, good + "playback_smoke.gpu_summary session=4 gpu_texture_no_readback_frames=0\n", unreadable),
        "A2 another session's unreadable count": (amaze, good + other["engine"].replace(" frames=900 ", " frames=oops ") + "\n", unreadable),
        "A2 another session's cut presenter record": (cuda, run_log(ok, session_records("cuda"), extra=["playback_smoke.texture_present_split session=4 any_slip_avg_amaze_handoff_ms=0.000"]), unreadable),
        "A2 another session's cut frame record": (amaze, good + "playback_smoke.frame session=4 processed16_measured=0\n", unreadable),
        "A3 an equals sign in the policy line's location": (amaze, run_log([policy() + " (C:/build=1/MainWindow.cpp:11694)"], cpu), None),
        "A4 every present at full scale": (amaze, run_log(ok, cpu, extra=frame_records(one)), None),
        "A4 every present at full scale, and another play at half": (amaze, run_log(ok, cpu, extra=frame_records(one) + frame_records([2, 2], session=4)), None),
        "A4 the first present at half scale": (amaze, run_log(ok, cpu, extra=frame_records([2] + one[1:])), proxy),
        "A4 a middle present at quarter scale": (amaze, run_log(ok, cpu, extra=frame_records(one[:450] + [4] + one[451:])), proxy),
        "A4 CUDA, the first present at half scale": (cuda, run_log(ok, session_records("cuda"), extra=frame_records([2] + one[1:])), proxy),
        "A4 one record at half scale and no other": (amaze, run_log(ok, cpu, extra=frame_records([2])), unreadable),
        "A4 one present without its record": (amaze, run_log(ok, cpu, extra=frame_records(one)[1:]), unreadable),
        "A4 a present with two records": (amaze, run_log(ok, cpu, extra=frame_records(one) + frame_records([2])), unreadable),
        "A4 a present past the last one": (amaze, run_log(ok, cpu, extra=frame_records(one + [1])[1:]), unreadable),
        "A4 a present whose scale is unreadable": (amaze, run_log(ok, cpu, extra=[frame_records([1])[0].replace("scale_active=1", "scale_active=na"), *frame_records(one)[1:]]), unreadable),
        "A8 CUDA on a host without AVX2": (cuda, run_log(ok, session_records("cuda", available="0")), None),
        "A8 CUDA, AVX2 there on some frames": (cuda, run_log(ok, session_records("cuda", available="450")), None),
        "A8 CUDA, more AVX2 frames than presents": (cuda, run_log(ok, session_records("cuda", available="901")), unreadable),
        "A8 CUDA without AVX2, one frame from another presenter": (cuda, run_log(ok, session_records("cuda", available="0", splits=(("window", "898"),))), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
    }
    for name in cpu:
        out[f"A3 an equals sign in the location of {name}"] = (amaze, located(name, "C:/build=1"), None)
        out[f"A3 the location of {name} names one of its own keys"] = (amaze, located(name, "C:/x " + cpu[name].split(" ")[2]), unreadable)
    return out


def oracle(rng: random.Random) -> tuple[dict, str, str | None]:
    """One generated leg and the answer its log must give, worked out from the facts it was built from (whole numbers), never by reading the log."""
    backend, want = rng.choice((("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")))
    n = rng.choice((1, 2, 900, 123456789))
    near = lambda v: v if rng.random() < 0.93 else rng.choice((0, 1, max(0, v - 1), v + 1, 999999999))
    want_mode = int(want == "amaze")
    mode = near(want_mode)
    texture_all = n if backend == "cuda" else 0
    f = {"cpu_frames": near(n - texture_all), "texture": near(texture_all), "preview": near(0), "readback": near(0), "cpu_reduced": near(0), "gpu_reduced": near(0), "reuse_reduced": near(0),
         "prep_reduced": near(0), "available": near(n), "bilinear": near(0 if want_mode else n), "prep_frames": near(n), "detail_frames": near(n)}
    scale, drawn = near(1), near(n)
    first = rng.randint(1, drawn) if drawn else 0
    splits = [p for p in (("window", first), ("viewport", drawn - first)) if p[1] > 0]
    policy_text = policy(request=want, effective=want)
    scales = [near(1) for _ in range(n)] if n < 3 and rng.random() < 0.6 else []
    records = session_records(backend, engine=str(mode), splits=tuple((p, str(c - 1)) for p, c in splits), **{k: str(v) for k, v in f.items()})
    lines = run_log([policy_text], records, scale_active=str(scale), presented=str(n), extra=frame_records(scales)).splitlines()
    spec = spec_for(want, backend)
    if rng.random() < 0.3:
        at = rng.randrange(len(lines))
        kind = "gone" if rng.random() < 0.3 else rng.choice(sorted(DAMAGE))
        is_policy, is_split = "playback_policy" in lines[at], "texture_present_split" in lines[at]
        lines_before = lines[at]
        lines[at:at + 1] = DAMAGE[kind](lines[at])
        if is_policy:
            return spec, "\n".join(lines) + "\n", "PLAYBACK_DEBAYER_POLICY_LINE_" + ("MISSING" if kind == "gone" else "UNREADABLE")
        if "playback_smoke.frame " in lines_before and kind == "gone" and n == 1:
            scales = []   # no frame record at all is a job that switched the frame log off
        elif not is_split:
            return spec, "\n".join(lines) + "\n", "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
        if is_split:
            splits = [] if kind != "gone" else [s for s in splits if f"path={s[0]} " in "\n".join(lines)]
    log = "\n".join(lines) + "\n"
    if f["prep_frames"] != n or f["detail_frames"] != n:
        return spec, log, "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
    if f["preview"] + f["readback"] or (f["cpu_frames"], f["texture"]) != (n - texture_all, texture_all):
        return spec, log, "PLAYBACK_DEBAYER_ROUTE_MISMATCH"
    if f["cpu_reduced"] or f["gpu_reduced"] or f["reuse_reduced"]:
        return spec, log, "PLAYBACK_DEBAYER_REDUCED_RECON"
    if f["prep_reduced"] or scale != 1 or any(s != 1 for s in scales):
        return spec, log, "PLAYBACK_DEBAYER_PROXY"
    if f["available"] > n or (backend == "cpu" and f["available"] != n):
        return spec, log, "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
    if mode != want_mode or f["bilinear"] != (0 if want_mode else n):
        return spec, log, "PLAYBACK_DEBAYER_ENGINE_MISMATCH"
    if backend == "cuda":
        if not splits:
            return spec, log, "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
        if sum(c for _, c in splits) != n:
            return spec, log, "PLAYBACK_DEBAYER_ENGINE_MISMATCH"
    return spec, log, None


@requires_windows_pwsh
class PlaybackDebayerEvidenceTests(unittest.TestCase):
    """Get-DvPlaybackDebayerEvidence, pure."""

    def test_every_case_gives_its_own_typed_answer(self) -> None:
        table = cases()
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend ([string]$_.spec.backends[0])", [(spec, log) for spec, log, _ in table.values()])
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(len(out), len(table))
        for (name, (spec, _log, reason)), v in zip(table.items(), out):
            with self.subTest(case=name):
                self.assertIs(v["named"], True)
                self.assertEqual((v["verdict"], v["blocks"], v["reasonCode"]), ("HONOURED", False, None) if reason is None else ("NOT_HONOURED", True, reason), v)
                if reason is None:
                    self.assertEqual((v["requested"], v["forced"], v["effective"]), (spec["generatorArgs"][KEY], 1, spec["generatorArgs"][KEY]))
                else:
                    self.assertTrue(v["reason"].startswith(reason + ": "), v)

    def answers(self, table: list[tuple[dict, str]]) -> list[dict]:
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend ([string]$_.spec.backends[0])", table)
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(len(out), len(table))
        return out

    def test_r3_every_adversary_input_and_its_variant(self) -> None:
        table = {**r3_cases(), **{"second pass, " + name: row for name, row in r3b_cases().items()}}
        for (name, (_spec, _log, reason)), v in zip(table.items(), self.answers([row[:2] for row in table.values()])):
            with self.subTest(case=name):
                self.assertEqual((v["verdict"], v["reasonCode"]), ("HONOURED", None) if reason is None else ("NOT_HONOURED", reason), v)

    def test_r3_every_kind_of_damage_to_every_required_record_refuses(self) -> None:
        rows: list[tuple[str, dict, str, bool]] = []
        two = session_records(cpu_frames="2", prep_frames="2", detail_frames="2", available="2")
        heavy = (spec_for("amaze"), run_log([policy()], two, extra=frame_records([1, 1]), presented="2"), None)
        for name, (spec, log, _) in {**{n: cases()[n] for n in ("cpu amaze", "cpu bilinear", "cuda amaze")}, "cpu amaze, heavy": heavy}.items():
            lines = log.splitlines()
            rows.append((name + ", undamaged", spec, log, True))
            for i, line in enumerate(lines):
                for kind, damage in DAMAGE.items():
                    new = damage(line)
                    self.assertNotEqual(new, [line], f"{kind} did not change {line}")
                    rows.append((f"{name}, {marker_of(line)}, {kind}", spec, "\n".join([*lines[:i], *new, *lines[i + 1:]]) + "\n", False))
        self.assertEqual(len(rows), 4 + len(DAMAGE) * (9 + 9 + 10 + 11))
        for (label, _spec, _log, honoured), v in zip(rows, self.answers([row[1:3] for row in rows])):
            with self.subTest(case=label):
                self.assertEqual(v["verdict"], "HONOURED" if honoured else "NOT_HONOURED", v)
                self.assertIs(v["blocks"], not honoured)

    def test_r3_generated_logs_agree_with_an_exact_oracle(self) -> None:
        rng = random.Random(1163)
        rows = [oracle(rng) for _ in range(600)]
        reasons = {reason for _, _, reason in rows}
        self.assertEqual(reasons, {None, *("PLAYBACK_DEBAYER_" + r for r in ("POLICY_LINE_MISSING", "POLICY_LINE_UNREADABLE", "EVIDENCE_UNREADABLE", "ROUTE_MISMATCH", "REDUCED_RECON",
                                                                             "PROXY", "ENGINE_MISMATCH"))}, "the generator must reach every answer")
        for i, ((spec, log, reason), v) in enumerate(zip(rows, self.answers([row[:2] for row in rows]))):
            with self.subTest(row=i):
                self.assertEqual((v["verdict"], v["reasonCode"]), ("HONOURED", None) if reason is None else ("NOT_HONOURED", reason), f"{v}\n{spec}\n{log}")

    def test_the_block_reports_what_the_log_said(self) -> None:
        table = cases()
        names = ["not forced", "another effective", "the engine switched", "cpu reduced recon"]
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend cpu", [table[n][:2] for n in names])
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual([(v["forced"], v["effective"], v["engineMode"], v["reducedFrames"]) for v in out],
                         [(0, "amaze", None, None), (1, "bilinear", None, None), (1, "amaze", 0, 0), (1, "amaze", None, 1)])

    def test_a_leg_without_the_key_never_blocks(self) -> None:
        for spec in ({}, {"generatorArgs": {"unpaced": True}}):
            proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend cpu", [(spec, ""), (spec, run_log([policy(forced="0", effective="bilinear")], {}))])
            self.assertIsNotNone(out, proc.stdout + proc.stderr)
            for v in out:
                self.assertEqual((v["named"], v["verdict"], v["blocks"]), (False, "NOT_REQUESTED", False), v)


# what each refusal needs to be seen end to end in a receipt: one case per typed reason (a spec the leg refuses up front has no receipt)
RECEIPT_CASES = ("policy line missing", "policy line twice", "not forced", "another request", "another effective", "engine record missing", "cpu leg with a gpu frame",
                 "cpu reduced recon", "prep proxy", "the engine switched", "A1 one Bilinear frame in an AMaZE leg", "A2 one of 900 frames", "A3 an upper-case record")
FULL_SCALE = {"scale_request_last": 1, "scale_active_last": 1}
CPU_SUMMARY = {"gpuFramesTotal": 0, "cpuFrames": 900, "backend": "cpu"}
UNPACED_LINE = "playback_smoke.pace_unpaced session=3 active=1 drop_frame=0 run_nonce=n1"


def log_lines(log: str) -> list[str]:
    """A case's records without the session marker and summary the harness writes itself."""
    return [l for l in log.splitlines() if l and not l.startswith(("playback_smoke.measured_session", "playback_smoke.summary "))]


@requires_windows_pwsh
class PlaybackDebayerRunnerTests(EvidenceFactory, unittest.TestCase):
    """Invoke-VenueLeg end to end against a stub generator and a stub um-run (offline test mode: no venue is reached)."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(STUB_GENERATOR.replace("param(", "param($PlaybackDebayer,[switch]$Unpaced,$SwapInterval,", 1), encoding="utf-8")

    def leg(self, value: object, lines: list[str], backend: str = "cpu", extra: list[str] | None = None, swap: tuple[str, str] | None = None,
            **args: object) -> tuple[subprocess.CompletedProcess, dict | None, list[str]]:
        self.write_artifacts(extra_log_lines=lines, line=FULL_SCALE, summary=dict(CPU_SUMMARY) if backend == "cpu" else None)
        path = self.write_spec(scale=1, generator_args={**({} if value is None else {KEY: value}), **args})
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["backends"] = [backend]
        text = json.dumps(spec)
        if swap is not None:
            self.assertEqual(text.count(swap[0]), 1)
            text = text.replace(*swap)
        path.write_text(text, encoding="utf-8")
        return self.run_leg("ultra-magnus", path, extra=extra)

    def test_r3_an_upper_case_backend_argument_is_the_same_leg(self) -> None:
        for typed, backend, value in (("CPU", "cpu", "bilinear"), ("CUDA", "cuda", "amaze")):
            with self.subTest(typed=typed):
                _, receipt, _ = self.leg(value, log_lines(cases()[f"{backend} {value}"][1]), backend, extra=["-Backend", typed])
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                self.assertEqual((receipt["subject"]["backend"], receipt["playbackDebayer"]["verdict"]), (backend, "HONOURED"))

    def test_r3_a_soft_hyphen_in_the_backend_argument_generates_nothing(self) -> None:
        proc, receipt, submitted = self.leg("amaze", log_lines(cases()["cpu amaze"][1]), extra=["-Backend", f"c{SHY}pu"])
        self.assertNotEqual(proc.returncode, 0)
        self.assertIsNone(receipt)
        self.assertEqual((self.generator_calls(), submitted), ([], []))

    def test_r3_a_scale_written_1_0_is_scale_1(self) -> None:
        _, receipt, _ = self.leg("amaze", log_lines(cases()["cpu amaze"][1]), swap=('"scaleFactor": 1', '"scaleFactor": 1.0'))
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual((receipt["playbackDebayer"]["verdict"], receipt["scale"]["requestedScale"]), ("HONOURED", 1))

    def test_r3_a_repeated_key_generates_and_submits_nothing(self) -> None:
        one = f'"{KEY}": "amaze"'
        for first in (f'"{KEY}": null', '"playback\\u0044ebayer": "bilinear"'):
            with self.subTest(first=first):
                proc, receipt, submitted = self.leg("amaze", [], swap=(one, f"{first}, {one}"))
                self.assertNotEqual(proc.returncode, 0)
                said = " ".join((proc.stdout + proc.stderr).replace("|", " ").split())
                self.assertIn("DVE_LEG_SPEC_INVALID the leg spec repeats a JSON member", said)
                self.assertIsNone(receipt)
                self.assertEqual((self.generator_calls(), submitted), ([], []))

    def test_each_supported_pair_reaches_the_generator_and_passes_paced_and_unpaced(self) -> None:
        for backend, value in (("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")):
            log = cases()[f"{backend} {value}"][1]
            for args, extra in (({}, []), ({"unpaced": True, "swapInterval": 0}, [UNPACED_LINE])):
                with self.subTest(backend=backend, value=value, unpaced=bool(args)):
                    _, receipt, _ = self.leg(value, [*log_lines(log), *extra], backend, **args)
                    self.assertIn(f"PlaybackDebayer={value}", self.generator_calls()[-1].split(";"))
                    self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                    self.assertEqual(receipt["playbackDebayer"], {"requested": value, "forced": 1, "effective": value, "engineMode": int(value == "amaze"),
                                                                  "reducedFrames": 0, "verdict": "HONOURED", "reasonCode": None})

    def test_each_mismatch_is_invalid_with_its_typed_reason(self) -> None:
        table = {**cases(), **r3_cases()}
        for name in RECEIPT_CASES:
            _spec, log, reason = table[name]
            with self.subTest(case=name):
                _, receipt, _ = self.leg("amaze", log_lines(log))
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(f"PLAYBACK_DEBAYER_NOT_HONOURED: {reason}: ", receipt["outcomeDetail"])
                self.assertEqual((receipt["playbackDebayer"]["verdict"], receipt["playbackDebayer"]["reasonCode"]), ("NOT_HONOURED", reason))

    def test_a_bad_value_or_pair_generates_and_submits_nothing(self) -> None:
        for value, backend, needle in (("AMaZE", "cpu", 'must be "bilinear" or "amaze"'), ("", "cpu", 'must be "bilinear" or "amaze"'), (1, "cpu", 'must be "bilinear" or "amaze"'),
                                       ("bilinear", "cuda", "PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED")):
            with self.subTest(value=value, backend=backend):
                proc, receipt, submitted = self.leg(value, [], backend)
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn("DVE_LEG_SPEC_INVALID", proc.stdout + proc.stderr)
                self.assertIn(needle, " ".join((proc.stdout + proc.stderr).replace("|", " ").split()))
                self.assertIsNone(receipt)
                self.assertEqual((self.generator_calls(), submitted), ([], []))

    def test_a_leg_without_the_key_asks_for_nothing_and_carries_no_block(self) -> None:
        _, receipt, _ = self.leg(None, [])
        self.assertNotIn("PlaybackDebayer", self.generator_calls()[-1])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertNotIn("playbackDebayer", receipt)


@requires_windows_pwsh
class PlaybackDebayerReceiptTests(EvidenceFactory, unittest.TestCase):
    """Test-DvReceiptValid re-derives the block from the hashed run log and the committed spec, so a receipt cannot claim a debayer its log does not show."""

    BLOCK = {"requested": "amaze", "forced": 1, "effective": "amaze", "engineMode": 1, "reducedFrames": 0, "verdict": "HONOURED", "reasonCode": None}

    def setUp(self) -> None:
        self.make_harness()

    def production(self, value: str | None, log: str, block: dict | None, swap: tuple[str, str] | None = None):
        path = self.write_spec(scale=1, generator_args=None if value is None else {KEY: value})
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["backends"] = ["cpu"]
        text = json.dumps(spec)
        if swap is not None:
            self.assertEqual(text.count(swap[0]), 1)
            text = text.replace(*swap)
        path.write_text(text, encoding="utf-8")
        repo = self.prod_repo(spec=path)
        name = "pd-" + hashlib.sha1(json.dumps([value, log, block, swap]).encode()).hexdigest()[:8]
        ev = self.evidence(name, backend="cpu", extra_log_lines=log_lines(log), line=FULL_SCALE)
        receipt = self.receipt_for(repo, ev, backend="cpu")
        if block is not None:
            receipt["playbackDebayer"] = dict(block)
        return repo, receipt

    def test_a_receipt_that_re_derives_is_advisory(self) -> None:
        repo, receipt = self.production("amaze", cases()["cpu amaze"][1], self.BLOCK)
        self.assertAdvisory(receipt, repo)

    def test_a_pass_whose_log_shows_a_mismatch_is_invalid(self) -> None:
        for name in ("not forced", "another effective", "cpu reduced recon", "the engine switched", "A1 one Bilinear frame in an AMaZE leg", "A2 one of 900 frames"):
            with self.subTest(case=name):
                _spec, log, reason = {**cases(), **r3_cases()}[name]
                repo, receipt = self.production("amaze", log, self.BLOCK)
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_HONOURED: {reason}: ", status="INVALID")

    def test_a_block_that_misstates_the_log_is_invalid(self) -> None:
        log = cases()["cpu amaze"][1]
        for field, lie in (("requested", "bilinear"), ("forced", 0), ("effective", "bilinear"), ("engineMode", 0), ("reducedFrames", 5), ("verdict", "NOT_HONOURED"),
                           ("reasonCode", "PLAYBACK_DEBAYER_PROXY")):
            with self.subTest(field=field):
                repo, receipt = self.production("amaze", log, dict(self.BLOCK, **{field: lie}))
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE: playbackDebayer.{field}", status="INVALID")

    def test_r3_a_block_is_compared_ordinally_by_name_and_type(self) -> None:
        """Adversary A8: "ama<soft hyphen>ze" equalled "amaze", and an absent reasonCode equalled an explicit null."""
        log = cases()["cpu amaze"][1]
        for field, lie in (("effective", f"ama{SHY}ze"), ("requested", f"amaze{SHY}"), ("verdict", "honoured"), ("reasonCode", ""), ("forced", True), ("forced", "1"), ("engineMode", 1.5)):
            with self.subTest(field=field, lie=repr(lie)):
                repo, receipt = self.production("amaze", log, dict(self.BLOCK, **{field: lie}))
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE: playbackDebayer.{field}", status="INVALID")
        for field in ("reasonCode", "effective"):
            with self.subTest(absent=field):
                repo, receipt = self.production("amaze", log, {k: v for k, v in self.BLOCK.items() if k != field})
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE: playbackDebayer.{field}", status="INVALID")

    def test_r3_a_committed_spec_that_repeats_a_key_is_no_leg(self) -> None:
        one = f'"{KEY}": "amaze"'
        repo, receipt = self.production("amaze", cases()["cpu amaze"][1], self.BLOCK, swap=(one, f'"{KEY}": null, {one}'))
        self.assertNotValid(receipt, repo, "LEG_SPEC_NOT_COMMITTED: the leg spec repeats a JSON member", status="INVALID")

    def text_reasons(self, repo, texts: list[str]) -> list[tuple[str, str]]:
        """Test-DvReceiptValid as its readers call it, with the receipt's own text: (status, reasons) for each text."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "texts.json"
            path.write_text(json.dumps(texts), encoding="utf-8")
            proc, out = run_pwsh_json("ConvertTo-Json -Compress -InputObject @(Get-Content -Raw -LiteralPath $env:DVE_TEXTS | ConvertFrom-Json | ForEach-Object {\n"
                                      "  $v = Test-DvReceiptValid -Receipt ($_ | ConvertFrom-Json) -RepoRoot $env:DVE_REPO -ReceiptText $_\n"
                                      "  [ordered]@{ status = $v.status; reasons = ($v.reasons -join ' | ') } })", DVE_TEXTS=str(path), DVE_REPO=str(repo.root))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        return [(row["status"], row["reasons"]) for row in out]

    def test_r3_a_receipt_text_that_repeats_the_block_or_a_member_is_invalid(self) -> None:
        """Second pass A6: ConvertFrom-Json keeps the last of two members, so a receipt that says bilinear and then amaze read as amaze."""
        repo, receipt = self.production("amaze", cases()["cpu amaze"][1], self.BLOCK)
        text = json.dumps(receipt)
        effective, block = '"effective": "amaze"', '"playbackDebayer": {'
        self.assertEqual((text.count(effective), text.count(block)), (1, 1))
        lie = json.dumps(dict(self.BLOCK, effective="bilinear"))
        got = self.text_reasons(repo, [text, text.replace(effective, f'"effective": "bilinear", {effective}'), text.replace(effective, f'"\\u0065ffective": "bilinear", {effective}'),
                                       text.replace(effective, f"{effective}, {effective}"), text.replace(block, f'"playbackDebayer": {lie}, {block}'),
                                       text.replace(block, f'"playbackDebayer": null, {block}')])
        self.assertEqual(got[0][0], "ADVISORY", got[0])
        for status, reasons in got[1:]:
            with self.subTest(reasons=reasons):
                self.assertEqual(status, "INVALID")
                self.assertIn("PLAYBACK_DEBAYER_DUPLICATE_MEMBER", reasons)

    def test_r3_a_committed_spec_the_runner_refuses_is_no_leg(self) -> None:
        """Second pass A7: scaleFactor 2 with an accepted scale of 1 derived DECLARED_CLAMP and stayed ADVISORY."""
        repo, receipt = self.production("amaze", cases()["cpu amaze"][1], self.BLOCK, swap=('"scaleFactor": 1', '"acceptedEffectiveScale": {"cpu": 1}, "scaleFactor": 2'))
        receipt["scale"] = dict(receipt["scale"], requestedScale=2, effectiveScale=1, acceptedEffectiveScale=1)
        reasons = self.assertNotValid(receipt, repo, "LEG_SPEC_INVALID: the committed leg spec is one the runner refuses: generatorArgs.playbackDebayer needs scaleFactor 1", status="INVALID")
        self.assertEqual([r.split(":")[0] for r in reasons], ["LEG_SPEC_INVALID", "VENUE_ANCHOR_ABSENT"], "the spec is the only fault")

    def test_a_missing_block_is_incomplete_and_an_uninvited_one_is_invalid(self) -> None:
        log = cases()["cpu amaze"][1]
        repo, receipt = self.production("amaze", log, None)
        self.assertNotValid(receipt, repo, "the receipt carries no playbackDebayer block", status="INCOMPLETE")
        repo, receipt = self.production(None, "", None)
        self.assertAdvisory(receipt, repo)
        repo, receipt = self.production(None, log, self.BLOCK)
        self.assertNotValid(receipt, repo, "PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE", status="INVALID")


if __name__ == "__main__":
    unittest.main()
