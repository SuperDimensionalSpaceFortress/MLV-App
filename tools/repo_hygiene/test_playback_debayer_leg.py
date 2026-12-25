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


PARTS = ("context", "setup", "setup_lut", "setup_blur", "amaze_kernel", "amaze_handoff", "amaze_wall", "recon_wall", "paint", "swap", "post", "wall", "host_gap", "tail_window",
         "draw_total", "release")
# One whole record as the app prints it, from a real scale-1 venue log (numbers only); AppFormatTests holds each field list to the app source.
SUMMARY = ('playback_smoke.summary session=3 reason=play-stop elapsed_ms=30000.000 presented_frames=900 presented_fps=15.496 timeline_delta=599 timeline_delta_abs=599 timeline_fps=18.790'
           ' skipped_or_unpresented_frames=105 first_present_ms=119.933 avg_present_interval_ms=64.405 max_present_interval_ms=121.128 avg_render_total_ms=52.718 max_render_total_ms=69.881'
           ' avg_render_work_ms=9.701 avg_queue_wait_ms=43.016 avg_llrawproc_ms=0.000 avg_processed8_ms=na avg_draw_total_ms=66.541 max_draw_total_ms=118.600 worker_threads_start=16'
           ' worker_threads_last=16 worker_thread_cap_active_last=1 openmp_threads_last=16 openmp_thread_cap_active_last=1 scale_request_start=1 scale_request_last=1 scale_active_last=1'
           ' quality_mode=4 start_position=0 current_position=599 first_presented_frame=0 last_presented_frame=597 start_serial=6 prep_stale_drops=0 prep_generation_drops=0 prep_replaced_before=0'
           ' prep_replaced_after=0 still_drawing=1 pending_advance=1 preroll_requested=0 play_to_first_valid=1 play_to_first_ms=118.237 frame_telemetry=1 gui_fps_status_text="Playback: 13 fps"'
           ' gui_fps_status_value=13.000 avg_playback_prep_pre_enqueue_ms=0.022 avg_playback_prep_worker_queue_ms=1.753 avg_playback_prep_worker_build_ms=41.922 avg_playback_prep_worker_total_ms=41.928'
           ' avg_playback_prep_result_queue_ms=9.445 avg_playback_prep_total_before_finish_ms=63.879 playback_prep_inline_present_frames=0 auto_target_fps=30 auto_reason_last=warmup_hq auto_avg_ms=0.000'
           ' auto_budget_ms=33.333 auto_sample_count=0 auto_avg_fps_equivalent=0.000 auto_budget_fps_equivalent=30.000 auto_headroom_capability_last=0 auto_validated_no_readback_capability_observed=0'
           ' auto_validated_no_readback_capability_demoted_last=0 present_nothing_drops=0 gpu_texture_route_scale_clamp_active=0 gpu_texture_route_scale_clamp_requested_scale=0'
           ' screensaver_blocked_count=0 wrapped=0 total_frames=937 clip_seconds=39.081 wrap_count=0 jump_to_first_count=0 restart_count=0 source_advanced=600 required_source_frames=600'
           ' native_fps=23.976 pace_fps=23.976 fps_override=0 source_start_frame=0 run_nonce=' + "ab" * 16)
FRAME = ('playback_smoke.frame session=3 index=1 elapsed_ms=40.000 interval_ms=40.000 display_frame=0 position=0 serial=6 scale_request=1 scale_active=1 worker_threads=16 worker_thread_cap_active=1'
         ' openmp_threads=16 openmp_thread_cap_active=1 render_total_ms=52.718 render_work_ms=9.701 queue_wait_ms=43.016 llrawproc_ms=0.000 processed8_ms=na draw_total_ms=66.541 still_drawing=0'
         ' pending_advance=0 queued_playback_drops=0 present_ui_signal_latency_ms=0.100 present_draw_present_ms=0.200 present_overlays_scopes_ms=0.000 present_render_slot_release_ms=0.000'
         ' present_pacing_ms=0.000 processed16_setup_ms=na processed16_core_math_ms=na processed16_local_tone_ms=na processed16_threading_overhead_ms=na processed8_setup_ms=na'
         ' processed8_core_math_ms=na processed8_local_tone_ms=na processed8_threading_overhead_ms=na ' + " ".join(f"gpu_playback_recon_async_h2d_{k}=0" for k in (
             "env_enabled", "available", "accepted", "used", "exact_match", "submitted_while_prior_run_active", "ready_before_run")) +
         ' gpu_playback_recon_async_h2d_host_staging_ms=0.000 gpu_playback_recon_async_h2d_upload_ms=0.000 gpu_playback_recon_async_h2d_upload_wait_ms=0.000 ' +
         " ".join(f"prep_region_{k}_ms=0.000" for k in ("setup", "gpu", "image", "present", "finish", "total", "unattributed")) + ' processed8_measured=0 processed16_measured=0')
LATER_PREP = " avg_playback_prep_pointwise_team_skew_ms=0.512"   # appended by the CPU-S1-PREP-POINTWISE-LEVER-1 builds (5 real logs); not in this tree's app


def meta(build: str) -> str:
    """The run log's first line, which names the build that wrote it."""
    return f'[2026-12-10T08:43:44.929Z] [INFO] [0x24298] run_metadata={{"app_version":"1.16.0.0","build_sha":"{build}","command_line":["MLVApp.exe"]}}'


ENDS_BEFORE_ROUTE, ENDS_AT_BRIDGE, TEAM_SKEW = "be1fc05ef9e865cc0c24fc4520e922397c4ee26e", "874cbd2d747a5dd1f63431a8233481c067c65e87", "ffe282612b94891fdcc4dc6c534fbaebbae0ddbc"


def put(line: str, **fields: object) -> str:
    """The same record with these fields given other values; each one must be there exactly once."""
    for key, value in fields.items():
        line, n = re.subn(rf'(?<= ){key}=("[^"]*"|\S+)', lambda _: f"{key}={value}", line)
        assert n == 1, (key, n)
    return line


def session_records(backend: str = "cpu", engine: str = "1", session: int = 3, cpu_reduced: str = "0", gpu_reduced: str = "0", reuse_reduced: str = "0",
                    prep_reduced: str = "0", cpu_frames: str | None = None, preview: str = "0", readback: str = "0", texture: str | None = None, bilinear: str | None = None,
                    available: str | None = None, prep_frames: str | None = None, detail_frames: str | None = None, splits: tuple[tuple[str, str], ...] | None = None, n: int = 900,
                    prepared: int | None = None) -> dict[str, str]:
    """The measured session's own records after its summary, whole and in the order the app writes them, keyed by what each one proves. `bilinear` is debayer_basic_u16_avx2_used_frames: the
    frames presented while Bilinear was the selected engine, so all of them on a Bilinear leg and none on an AMaZE one. `splits` (cuda by default) is what the AMaZE presenter drew per path,
    the path's first present left out. `prepared` is cpu_route_frames."""
    cpu = backend == "cpu"
    own = lambda value, default: str(default) if value is None else value
    prepared = (n if cpu else 0) if prepared is None else prepared
    counts = lambda name: f"{name}:{prepared}" if prepared else "none"
    recon = f"scale_unsupported:{n}" if cpu else "none"
    full = max(0, n - int(cpu_reduced)) if cpu_reduced.isdigit() else n
    ms = lambda prefix, value: " ".join(f"{prefix}{part}_ms={value}" for part in PARTS)
    records = {
        "route": (f"playback_smoke.gpu_summary session={session} cpu_frames={own(cpu_frames, n if cpu else 0)} gpu_preview_frames={preview} gpu_recon_readback_frames={readback}"
                  f" gpu_texture_readback_frames=0 gpu_texture_no_readback_frames={own(texture, 0 if cpu else n)}")}
    for path, frames in (splits if splits is not None else () if cpu else (("window", str(n - 1)),)):
        records[f"split {path}"] = (f"playback_smoke.texture_present_split session={session} path={path} frames={frames} painted={frames} tail_window_known={frames} recon_in_flight=0 pct_sampled=0"
                                    f" first_wall_ms=9.432 median_draw_total_ms=2.953 {ms('avg_', '1.156')} {ms('p95_', '1.428')} slip_events=0 slip_recon_in_flight=0 {ms('slip_avg_', '0.000')}"
                                    " any_slip_events=0 any_slip_avg_draw_total_ms=0.000 any_slip_avg_amaze_kernel_ms=0.000 any_slip_avg_amaze_handoff_ms=0.000"
                                    f" amaze_route={'inline' if frames == '0' else 'slot'} amaze_route_inline=0 amaze_route_slot={frames} amaze_route_slot_fallback=0 amaze_route_warm_reuse=0"
                                    " amaze_route_bridge=0 amaze_route_gl_compute=0")
    records.update({
        "cpu_recon": (f"playback_smoke.cpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={cpu_reduced} full_recon_frames={full} recon_scale_last=1"
                      ' avg_fullres_fixes_ms=0.000 avg_downsample_ms=0.000 fallback_reason_last="debayered16 reduced recon: preview scale is not 2 or 4"'
                      " notch_frames=0 avg_notch_ms=0.000"),
        "gpu_recon": (f"playback_smoke.gpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={gpu_reduced} full_recon_frames=0 recon_scale_last=0"
                      ' session_scale=1 session_reason="preview scale 1 (full resolution)" fallback_reason_last="" clip_dims_busy_refusals=0 retained_outstanding=1'),
        "prep": (f"playback_smoke.prep_summary session={session} frames={own(prep_frames, n)} cpu_route_frames={prepared} " + " ".join(f"avg_playback_prep_{k}_ms=1.905" for k in (
                     "worker_build", "alloc", "reduce", "sh_expand", "pointwise", "chroma", "sharpen", "median", "rgb16to8", "downscale", "post", "span_build")) +
                 f" span_coverage=0.998 fused8_frames=0 reduced_frames={prep_reduced} playback_prep_reduced_factor={int(prepared > 0)}"
                 f" playback_prep_reduced_refusal_reason={'scale_1' if prepared else 'unset'} refusal_counts={counts('scale_1')} playback_prep_downscale_branch={'fast' if prepared else 'unset'}"
                 f" downscale_branch_counts={counts('fast')} playback_prep_stage_mask={2 if prepared else -1} playback_prep_pointwise_fast_frames={prepared} playback_prep_pointwise_fast=1.000"
                 " playback_prep_pointwise_omp_threads=16.000 playback_prep_pointwise_omp_threads_last=16"
                 f" playback_prep_pointwise_fast_refusal={'none' if prepared else 'unset'} pointwise_fast_refusal_counts={counts('none')} " + " ".join(f"avg_playback_prep_region_{k}_ms=0.025" for k in (
                     "setup", "image", "present", "finish", "total", "unattributed", "image_from_image", "image_viewport")) +
                 f" avg_playback_prep_handoff_ms=0.123 handoff_borrowed_rgb16_frames={prepared} handoff_owned_rgb16_bytes=0 handoff_borrowed_rgb16_mutated_frames=0 " +
                 " ".join(f"avg_playback_prep_region_image_{k}_ms=0.005" for k in ("magenta", "hash", "set_pixmap", "release"))),
        "reuse": (f"playback_smoke.debayered16_recon_reuse_summary session={session} scope=presented_frames debayered16_recon_consumed_frames={n if cpu else 0}"
                  ' debayered16_own_recon_frames=0 avg_recon_worker_llrawproc_ms=12.500 avg_render_llrawproc_ms=0.100 debayered16_fallback_reason_last="" refused_acquisition_failed=0'
                  " refused_gpu_playback_recon=0 refused_settings_changed_during_recon=0 refused_settings_changed_since_recon=0"
                  f" reduced_consumed_frames={reuse_reduced} honour_scale_refusal_last={'scale_unsupported' if cpu else 'unset'} honour_scale_refusal_counts={recon}"),
        "engine": (f"playback_smoke.debayer_detail_summary session={session} frames={own(detail_frames, n)} avg_debayered_frame_ms=1.528 avg_debayer_exclusive_ms=1.400 avg_debayer_wb_prepare_ms=0.000"
                   f" avg_debayer_ca_ms=0.000 avg_debayer_kernel_ms=1.300 avg_debayer_wb_undo_ms=0.000 avg_debayer_pipeline_other_ms=0.128 debayer_engine_mode_last={engine}"
                   f" debayer_basic_u16_avx2_available_frames={own(available, n)} debayer_basic_u16_avx2_used_frames={own(bilinear, n if engine == '0' else 0)}"),
    })
    return records


def frame_records(scales: list[int], session: int = 3) -> list[str]:
    """The per-present records of a HEAVY leg (the app's frame log is on): one per presented frame, index 1 to n."""
    return [put(FRAME, session=session, index=i, elapsed_ms=f"{i * 40}.000", display_frame=i - 1, position=i - 1, serial=i, scale_active=scale) for i, scale in enumerate(scales, 1)]


def spec_for(value: object, backend: str = "cpu", scale: int = 1, **args: object) -> dict:
    """A leg whose app logs no frame records (LIGHT, as the six comparison legs); HEAVY below is the same leg with one per present."""
    return {"backends": [backend], "scaleFactor": scale, "generatorArgs": {KEY: value, "telemetryArm": "LIGHT", **args}}


def run_log(policy_lines: list[str], records: dict[str, str], scale_active: str = "1", extra: list[str] | None = None, presented: str = "900", frames: list[str] | None = None) -> str:
    """The records in the order the app writes them; `extra` comes after the measured session's own."""
    return "\n".join([*policy_lines, "playback_smoke.measured_session id=3", *(frames or []), put(SUMMARY, presented_frames=presented, scale_active_last=scale_active),
                      *records.values(), *(extra or [])]) + "\n"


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

    def test_r4_a_member_the_contract_reads_is_spelled_exactly(self) -> None:
        """Adversary A6 on 45d0200b: the shipped leg with the key written PlaybackDebayer ran as a debayer leg, and nothing but PowerShell read it as one."""
        leg = json.loads((DV / "legs" / "m16-1243-debayer-cpu-amaze-paced-fullscreen-s1.json").read_text(encoding="utf-8"))
        text = json.dumps(dict(leg, acceptedEffectiveScale={"cpu": 1}))
        names = (KEY, "generatorArgs", "scaleFactor", "acceptedEffectiveScale", "backends", "telemetryArm")
        bad = [json.loads(text.replace(f'"{name}"', f'"{other}"')) for name in names for other in (name[0].upper() + name[1:], name.upper())] + [json.loads(text.replace(f'"{KEY}"', f'"play{SHY}backDebayer"'))]
        for spec, refusal in zip(bad, self.refusals(bad)):
            with self.subTest(members=sorted(set(spec) | set(spec.get("generatorArgs", {})))):
                self.assertIsNotNone(refusal)
                self.assertIn("spells each member as the schema does", refusal)
        self.assertEqual(self.refusals([json.loads(text), leg]), [None, None])
        plain = {k: v for k, v in leg.items() if k != "generatorArgs"}
        self.assertEqual(self.refusals([dict(plain, generatorArgs={"TelemetryArm": "light"}), dict(plain, GeneratorArgs={"UNPACED": True})]), [None, None], "a leg without the key is judged as before")
        proc, out = run_pwsh_json(f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -DisableNameChecking\n"
                                  "ConvertTo-Json -Compress -InputObject @($env:DVE_TEXTS | ConvertFrom-Json | ForEach-Object {\n"
                                  "  [string](Get-VenueLegSpecRefusal -Bytes ([Text.Encoding]::UTF8.GetBytes($_)) -Path 'unit.json' -Backend cpu -PlannedLegType speed).code })",
                                  DVE_TEXTS=json.dumps([json.dumps(leg), json.dumps(leg).replace(f'"{KEY}"', '"PlaybackDebayer"')]))
        self.assertEqual(out, ["", "LEG_SPEC_INVALID"], proc.stdout + proc.stderr)

    def test_r4_the_backends_and_accepted_scales_have_the_schemas_shape(self) -> None:
        """The pass on 52afea8f, A9: a backend listed twice and an accepted scale for no backend passed the preflight; the schema refuses both."""
        good = dict(self.full("amaze"), acceptedEffectiveScale={"cpu": 1})
        bad = [dict(good, backends=["cpu", "cpu"]), dict(good, backends=["cuda", "cpu", "cuda"]), dict(good, acceptedEffectiveScale={"CPU": 1}), dict(good, acceptedEffectiveScale={"other": 1})]
        for spec, refusal in zip(bad, self.refusals(bad)):
            with self.subTest(spec=spec):
                self.assertIsNotNone(refusal)
        self.assertEqual(self.refusals([good, dict(good, backends=["cuda", "cpu"])]), [None, None])

    def test_r4_a_telemetry_arm_nobody_can_check_is_refused(self) -> None:
        bad = ["light", "Heavy", "", None, True, 1, ["LIGHT"], f"LI{SHY}GHT"]
        specs = [dict(self.full("amaze"), generatorArgs={KEY: "amaze", "telemetryArm": arm}) for arm in [*bad, "LIGHT", "HEAVY"]]
        got = self.refusals(specs)
        for arm, refusal in zip(bad, got):
            with self.subTest(arm=repr(arm)):
                self.assertIsNotNone(refusal)
                self.assertIn("telemetryArm", refusal)
        self.assertEqual(got[-2:], [None, None])

    def test_r4_a_refused_backend_is_the_typed_usage_exit(self) -> None:
        """Adversary A7 on 45d0200b: both runners threw, so a bad -Backend ended in exit 1 instead of the usage exit 2 every other bad argument has."""
        with tempfile.TemporaryDirectory() as tmp:
            common = ["-LegSpec", str(DV / "legs" / "m16-1243-debayer-cpu-amaze-paced-fullscreen-s1.json"), "-Backend", f"c{SHY}pu", "-SourceCommit", "a" * 40, "-BuildManifestSha256", "b" * 64, "-Venue", "bachelor"]
            runs = {name: ["-File", str(DV / name), *common, "-RunDir", str(Path(tmp) / name)] for name in ("Invoke-VenueChain.ps1", "Invoke-VenueLeaseBatch.ps1")}
            for (name, _), proc, usage in zip(runs.items(), run_pwsh_many(list(runs.values())), ("CHAIN_USAGE", "BATCH_USAGE")):
                with self.subTest(script=name):
                    self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                    self.assertIn(f"{usage} DVE_BACKEND_INVALID", proc.stderr)
                    self.assertFalse((Path(tmp) / name).exists(), "nothing ran")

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
            guard = code[start:code.index("\n}\n", start) + 3]
            # r4 (A7): the refusal itself is the script's own: a typed usage exit where the script has one, a throw in the leg, which has none
            refuse = "throw" if name == "Invoke-VenueLeg.ps1" else "Stop-Usage"
            self.assertEqual(guard.count(f'{{ {refuse} "DVE_BACKEND_INVALID '), 1, (name, guard))
            guards.add(guard.replace(f"{{ {refuse} ", "{ throw "))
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
    BAD = {"case": (CPU, "AMaZE"), "case-2": (CPU, "Bilinear"), "auto": (CPU, "auto"), "soft-hyphen": (CPU, f"ama{SHY}ze"), "cuda-bilinear": (CUDA, "bilinear"),
           "soft-hyphen-backend-bilinear": (["-Backend", f"c{SHY}pu", "-ScaleFactor", "1"], "bilinear"), "soft-hyphen-backend-amaze": (["-Backend", f"c{SHY}pu", "-ScaleFactor", "1"], "amaze")}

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
    two_plays = "\n".join(["playback_smoke.measured_session id=4", put(SUMMARY, session=4, scale_active_last=2), *session_records(session=4, engine="0").values()]) + "\n"
    summary = next(l for l in good.splitlines() if l.startswith("playback_smoke.summary "))
    return {
        "A1 one Bilinear frame in an AMaZE leg": (amaze, run_log(ok, session_records(bilinear="1")), engine),
        "A1 the old fixture, every frame Bilinear and AMaZE last": (amaze, run_log(ok, session_records(bilinear="900")), engine),
        "A1 one frame of another engine in a Bilinear leg": (bilinear, run_log(bil, session_records(engine="0", bilinear="899")), engine),
        "A1 a Bilinear frame in a CUDA leg": (cuda, run_log(ok, session_records("cuda", bilinear="1")), engine),
        "A1 the AVX2 path was missing on one frame": (amaze, run_log(ok, session_records(available="899")), unreadable),
        "A1 the AVX2 path was never there": (amaze, run_log(ok, session_records(available="0")), unreadable),
        "A1 CUDA, one frame from another presenter": (cuda, run_log(ok, session_records("cuda", splits=(("window", "898"),))), engine),
        # 17 of the 21 real CUDA scale-1 logs come from builds that end the record at any_slip_avg_amaze_handoff_ms, 4 from builds that end it at amaze_route_bridge; this tree's app writes the fixture
        "A1 CUDA, an older build's presenter record": (cuda, run_log([meta(ENDS_BEFORE_ROUTE), *ok], {k: v.split(" amaze_route=")[0] for k, v in session_records("cuda").items()}), None),
        "A1 CUDA, a build before the GL compute count": (cuda, run_log([meta(ENDS_AT_BRIDGE), *ok], {k: v.split(" amaze_route_gl_compute=")[0] for k, v in session_records("cuda").items()}), None),
        "A1 a build with the later prep field": (amaze, run_log([meta(TEAM_SKEW), *ok], {k: v + (LATER_PREP if k == "prep" else "") for k, v in cpu.items()}), None),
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
    heavy, heavy_cuda = spec_for("amaze", telemetryArm="HEAVY"), spec_for("amaze", "cuda", telemetryArm="HEAVY")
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
        "A1 a negative count no rule reads": (amaze, swap("prep", "fused8_frames=0", "fused8_frames=-900"), unreadable),
        "A1 a negative count in the presenter record": (cuda, run_log(ok, {k: v.replace(" frames=899 ", " frames=899 tail_frames=-1 ") for k, v in session_records("cuda").items()}), unreadable),
        "A2 another session's cut detail record": (amaze, good + "playback_smoke.debayer_detail_summary session=4 debayer_basic_u16_avx2_used_frames=1\n", unreadable),
        "A2 another session's cut route record": (amaze, good + "playback_smoke.gpu_summary session=4 gpu_texture_no_readback_frames=0\n", unreadable),
        "A2 another session's unreadable count": (amaze, good + other["engine"].replace(" frames=900 ", " frames=oops ") + "\n", unreadable),
        "A2 another session's cut presenter record": (cuda, run_log(ok, session_records("cuda"), extra=["playback_smoke.texture_present_split session=4 any_slip_avg_amaze_handoff_ms=0.000"]), unreadable),
        "A2 another session's cut frame record": (amaze, good + "playback_smoke.frame session=4 processed16_measured=0\n", unreadable),
        "A3 an equals sign in the policy line's location": (amaze, run_log([policy() + " (C:/build=1/MainWindow.cpp:11694)"], cpu), None),
        "A4 every present at full scale": (heavy, run_log(ok, cpu, frames=frame_records(one)), None),
        "A4 every present at full scale, and another play at half": (heavy, run_log(ok, cpu, frames=frame_records(one), extra=frame_records([2, 2], session=4)), None),
        "A4 the first present at half scale": (heavy, run_log(ok, cpu, frames=frame_records([2] + one[1:])), proxy),
        "A4 a middle present at quarter scale": (heavy, run_log(ok, cpu, frames=frame_records(one[:450] + [4] + one[451:])), proxy),
        "A4 CUDA, the first present at half scale": (heavy_cuda, run_log(ok, session_records("cuda"), frames=frame_records([2] + one[1:])), proxy),
        "A4 one record at half scale and no other": (heavy, run_log(ok, cpu, frames=frame_records([2])), unreadable),
        "A4 one present without its record": (heavy, run_log(ok, cpu, frames=frame_records(one)[1:]), unreadable),
        "A4 a present with two records": (heavy, run_log(ok, cpu, frames=frame_records(one) + frame_records([2])), unreadable),
        "A4 a present past the last one": (heavy, run_log(ok, cpu, frames=frame_records(one + [1])[1:]), unreadable),
        "A4 a present whose scale is unreadable": (heavy, run_log(ok, cpu, frames=[frame_records([1])[0].replace("scale_active=1", "scale_active=na"), *frame_records(one)[1:]]), unreadable),
        "A8 CUDA on a host without AVX2": (cuda, run_log(ok, session_records("cuda", available="0")), None),
        "A8 CUDA, AVX2 there on some frames": (cuda, run_log(ok, session_records("cuda", available="450")), None),
        "A8 CUDA, more AVX2 frames than presents": (cuda, run_log(ok, session_records("cuda", available="901")), unreadable),
        "A8 CUDA without AVX2, one frame from another presenter": (cuda, run_log(ok, session_records("cuda", available="0", splits=(("window", "898"),))), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
    }
    for name in cpu:
        out[f"A3 an equals sign in the location of {name}"] = (amaze, located(name, "C:/build=1"), None)
        out[f"A3 the location of {name} names one of its own keys"] = (amaze, located(name, "C:/x " + cpu[name].split(" ")[2]), unreadable)
    return out


def r4_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r4: the adversary's inputs on 45d0200b (its A1 to A5) with the variants it names, then close ones. All but the ones marked None and "not a base hole" read HONOURED there."""
    ok, cpu, gpu = [policy()], session_records(), session_records("cuda")
    amaze, cuda, heavy = spec_for("amaze"), spec_for("amaze", "cuda"), spec_for("amaze", telemetryArm="HEAVY")
    default = {"backends": ["cpu"], "scaleFactor": 1, "generatorArgs": {KEY: "amaze"}}
    unreadable, no_policy, proxy, route, order = ("PLAYBACK_DEBAYER_" + r for r in (
        "EVIDENCE_UNREADABLE", "POLICY_LINE_UNREADABLE", "PROXY", "ROUTE_MISMATCH", "EVIDENCE_OUT_OF_ORDER"))
    short = "playback_smoke.texture_present_split session=3 path=window frames=899{} any_slip_avg_amaze_handoff_ms=0.000"
    one, summary = [1] * 900, SUMMARY
    with_ = lambda name, **fields: run_log(ok, {**cpu, name: put(cpu[name], **fields)})
    says = lambda **fields: run_log(ok, cpu).replace(summary, put(summary, **fields))
    split = lambda **fields: run_log(ok, {**gpu, "split window": put(gpu["split window"], **fields)})
    lines = run_log(ok, cpu).splitlines()
    first, rest = lines[0], lines[1:]
    after = lambda i: "\n".join([*rest[:i], first, *rest[i:]]) + "\n"
    rows = frame_records(one)
    return {
        "A1 a presenter record of four fields": (cuda, run_log(ok, {**gpu, "split window": short.format("")}), unreadable),
        "A1 a presenter record with painted=-1": (cuda, run_log(ok, {**gpu, "split window": short.format(" painted=-1")}), unreadable),
        "A1 another session's debayer record with an unreadable time": (amaze, run_log(ok, cpu, extra=[put(session_records(session=4)["engine"], avg_debayered_frame_ms="oops")]), unreadable),
        "A1 a policy value that is no bit": (amaze, run_log([put(policy(), drop_frame_forced=9)], cpu), no_policy),
        "A1 a policy value of no known mode": (amaze, run_log([put(policy(), gpu_amaze_debayer_request="metal")], cpu), no_policy),
        "A2 HEAVY without a frame record": (heavy, run_log(ok, cpu), unreadable),
        "A2 no arm named, without a frame record": (default, run_log(ok, cpu), unreadable),
        "A2 no arm named, every frame record": (default, run_log(ok, cpu, frames=rows), None),
        "A2 LIGHT with every frame record": (amaze, run_log(ok, cpu, frames=rows), unreadable),
        "A3 cpu_route_frames above presented": (amaze, with_("prep", cpu_route_frames=901), route),
        "A3 cpu_route_frames below presented": (amaze, with_("prep", cpu_route_frames=899), route),
        "A3 a leg outside the counted CPU route": (amaze, run_log(ok, session_records(prepared=0)), None),
        "A3 cpu_route_frames on a CUDA leg": (cuda, run_log(ok, session_records("cuda", prepared=900)), route),
        "A3 a reduced factor of 2": (amaze, with_("prep", playback_prep_reduced_factor=2), proxy),
        "A3 a session scale of 2": (amaze, with_("gpu_recon", session_scale=2), proxy),
        "A3 a CPU recon scale of 2": (amaze, with_("cpu_recon", recon_scale_last=2), proxy),
        "A3 a GPU recon scale of 4": (amaze, with_("gpu_recon", recon_scale_last=4), proxy),
        "A3 a scale request of 2 at the start": (amaze, says(scale_request_start=2), proxy),
        "A3 a scale request of 2 at the end": (amaze, says(scale_request_last=2), proxy),
        "A3 the texture route's scale clamp": (amaze, says(gpu_texture_route_scale_clamp_active=1), proxy),
        "A3 the texture route's requested clamp": (amaze, says(gpu_texture_route_scale_clamp_requested_scale=2), proxy),
        "A3 a source that was already reduced": (amaze, with_("prep", refusal_counts="scale_1:899,source_already_reduced:1"), proxy),
        "A3 a reduced scale the recon honoured": (amaze, with_("reuse", honour_scale_refusal_counts="admitted:900"), proxy),
        "A3 a frame record that asked for half scale": (heavy, run_log(ok, cpu, frames=[put(rows[0], scale_request=2), *rows[1:]]), proxy),
        "A3 a mixed presenter route": (cuda, split(amaze_route="mixed", amaze_route_slot=898, amaze_route_inline=1), None),
        "A4 a CUDA presenter record in a CPU run": (amaze, run_log(ok, {"route": cpu["route"], "split window": gpu["split window"], **cpu}), route),
        "A4 the same at the end of the log": (amaze, run_log(ok, cpu, extra=[gpu["split window"]]), order),
        "A4 GPU recon frames in a CPU run": (amaze, with_("gpu_recon", full_recon_frames=900), route),
        "A4 a CPU frame record with a GPU recon": (heavy, run_log(ok, cpu, frames=[put(rows[0], gpu_playback_recon_async_h2d_used=1), *rows[1:]]), route),
        "A4 a presenter on OpenGL compute": (cuda, split(amaze_route="gl_compute", amaze_route_slot=0, amaze_route_gl_compute=899), route),
        "A5 the policy line after the measured session": (amaze, after(1), order),
        "A5 the policy line after the summary": (amaze, after(2), order),
        "A5 the policy line at the end": (amaze, after(len(rest)), order),
        "A5 the policy line after the frame records": (heavy, "\n".join([rest[0], *rows, first, *rest[1:]]) + "\n", order),
        "A5 frame records after the summary": (heavy, run_log(ok, cpu, extra=rows), order),
        "A5 frame records before the session is named": (heavy, "\n".join([first, *rows[:2], rest[0], *rows[2:], *rest[1:]]) + "\n", None),
    }


def r4b_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r4, the pass on 52afea8f: its A1 to A5 (each read HONOURED there) with close variants. Its A6 is not a fault: see the location cases of r3b."""
    ok, cpu, gpu = [policy()], session_records(), session_records("cuda")
    amaze, cuda, heavy = spec_for("amaze"), spec_for("amaze", "cuda"), spec_for("amaze", telemetryArm="HEAVY")
    unreadable, order, proxy = ("PLAYBACK_DEBAYER_" + r for r in ("EVIDENCE_UNREADABLE", "EVIDENCE_OUT_OF_ORDER", "PROXY"))
    with_ = lambda name, **fields: run_log(ok, {**cpu, name: put(cpu[name], **fields)})
    on_gpu = lambda name, **fields: run_log(ok, {**gpu, name: put(gpu[name], **fields)})
    gl = put(gpu["split window"], amaze_route="gl_compute", amaze_route_slot=0, amaze_route_gl_compute=899)
    cut = lambda at, first=(), line=gl: run_log([*first, *ok], {**gpu, "split window": line.split(at)[0]})
    lines = run_log(ok, cpu).splitlines()
    foreign = [put(SUMMARY, session=4), session_records(session=4)["engine"], frame_records([1], session=4)[0]]
    rows = frame_records([1] * 900)
    out = {
        "A1 a presenter record cut before its route fields": (cuda, cut(" amaze_route="), unreadable),
        "A1 the same, on a CUDA route": (cuda, cut(" amaze_route=", line=gpu["split window"]), unreadable),
        "A1 a presenter record cut before its GL compute count": (cuda, cut(" amaze_route_gl_compute=", line=gpu["split window"]), unreadable),
        "A1 the same from a build no list names": (cuda, cut(" amaze_route=", [meta("12" * 20)]), unreadable),
        "A1 an ENDS_AT_BRIDGE build cut before its route fields": (cuda, cut(" amaze_route=", [meta(ENDS_AT_BRIDGE)]), unreadable),
        "A1 an older build with a newer build's record": (cuda, run_log([meta(ENDS_BEFORE_ROUTE), *ok], gpu), unreadable),
        "A1 a build named after the first line": (cuda, cut(" amaze_route=").replace("\n", "\n" + meta(ENDS_BEFORE_ROUTE) + "\n", 1), unreadable),
        "A1 a TEAM_SKEW build without its last field": (amaze, run_log([meta(TEAM_SKEW), *ok], cpu), unreadable),
        "A1 the later prep field from this tree's app": (amaze, run_log(ok, {**cpu, "prep": cpu["prep"] + LATER_PREP}), unreadable),
        "A1 a named build of this tree's form": (cuda, run_log([meta("12" * 20), *ok], gpu), None),
        "A2 the same record after the measured session's last": (amaze, "\n".join([*lines, foreign[0]]) + "\n", None),
        "A2 the same record before the measured session": (amaze, "\n".join([lines[0], foreign[0], *lines[1:]]) + "\n", None),
        "A3 two different reasons": (amaze, with_("prep", refusal_counts="other:1,scale_1:899"), None),
        "A4 a GPU recon scale without a recon": (cuda, on_gpu("gpu_recon", recon_scale_last=1), proxy),
        "A4 refused frames that did": (amaze, with_("reuse", debayered16_recon_consumed_frames=898, debayered16_own_recon_frames=2, refused_gpu_playback_recon=1, refused_acquisition_failed=1), None),
        "A5 frame records without frame telemetry": (heavy, run_log(ok, cpu, frames=rows).replace(" frame_telemetry=1 ", " frame_telemetry=0 "), unreadable),
    }
    for i in range(2, len(lines)):
        for record in foreign:
            out[f"A2 another session's {marker_of(record)} before line {i + 1}"] = (amaze, "\n".join([*lines[:i], record, *lines[i:]]) + "\n", order)
    return out


def r5_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r5, the pass on 8e6f81e2: its A1 to A5 (each read HONOURED there) with close variants."""
    ok, cpu, gpu = [policy()], session_records(), session_records("cuda")
    amaze, cuda = spec_for("amaze"), spec_for("amaze", "cuda")
    unreadable, order = ("PLAYBACK_DEBAYER_" + r for r in ("EVIDENCE_UNREADABLE", "EVIDENCE_OUT_OF_ORDER"))
    gl = put(gpu["split window"], amaze_route="gl_compute", amaze_route_slot=0, amaze_route_gl_compute=899)
    header = meta(ENDS_BEFORE_ROUTE).split(',"command_line"')[0]
    cut_record = {**gpu, "split window": gl.split(" amaze_route=")[0]}
    lines = run_log(ok, cpu).splitlines()
    bad_frames = "playback_smoke.summary_bad_frames session={} bad_frames_skipped=0 bad_frames_known=1"
    out = {
        "A1 a cut header naming an older build, then the real one": (cuda, run_log([header, meta("12" * 20), *ok], cut_record), unreadable),
        "A1 a header with text after it": (cuda, run_log([meta(ENDS_BEFORE_ROUTE) + " more", *ok], cut_record), unreadable),
        "A2 the measured session's own unlisted record inside it": (amaze, "\n".join([*lines[:2], bad_frames.format(3), *lines[2:]]) + "\n", None),
        "A2 another session's unlisted record after the last": (amaze, "\n".join([*lines, bad_frames.format(4)]) + "\n", None),
        "A2 another session's unlisted record before the first": (amaze, "\n".join([lines[0], bad_frames.format(4), *lines[1:]]) + "\n", None),
        "A3 a LIGHT leg without frame telemetry": (amaze, run_log(ok, cpu).replace(" frame_telemetry=1 ", " frame_telemetry=0 "), unreadable),
    }
    for i in range(2, len(lines)):
        for name, record in (("bad frames", bad_frames.format(4)), ("bad frames in capitals", bad_frames.format(4).upper().replace("SESSION=", "session=")), ("an unknown record", "playback_smoke.later_record session=4 x=1")):
            out[f"A2 another session's {name} before line {i + 1}"] = (amaze, "\n".join([*lines[:i], record, *lines[i:]]) + "\n", order)
    return out


HONOUR_NAMES = ("admitted", "kill_switch", "not_playing", "not_cpu_preview_route", "gpu_preview_route", "gpu_debayer", "gpu_recon_texture_route", "unsupported_debayer", "scale_unsupported",
                "prep_would_not_reduce")   # debayered16HonourScaleRefusalName, in the order debayered16HonourScaleRefusal decides


def engine_trace(records: dict[str, str], **counts: int) -> dict[str, str]:
    """The records of a session whose debayered-16 frames were counted under these names (the app's joinCounts prints a sorted map, and "none" for no frame at all)."""
    counts = {k: v for k, v in counts.items() if v}
    text = ",".join(f"{k}:{counts[k]}" for k in sorted(counts)) or "none"
    return {**records, "reuse": put(records["reuse"], honour_scale_refusal_counts=text, honour_scale_refusal_last=max(counts, default="unset"), debayered16_recon_consumed_frames=sum(counts.values()))}


def r6_cases() -> dict[str, tuple[dict, str, str | None]]:
    """r6: A1 of the pass on 61c68fd3 (it read HONOURED there) with every other name the app can count, and the CPU AMaZE frames the debayered-16 route never saw."""
    ok, cpu, bil = [policy()], session_records(), [policy(request="bilinear", effective="bilinear")]
    amaze, engine, unreadable = spec_for("amaze"), "PLAYBACK_DEBAYER_ENGINE_MISMATCH", "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"
    out: dict[str, tuple[dict, str, str | None]] = {
        "A1 one frame of another engine in an AMaZE leg": (amaze, run_log(ok, engine_trace(cpu, scale_unsupported=899, unsupported_debayer=1)), engine),
        "A1 every frame but the last of another engine": (amaze, run_log(ok, engine_trace(cpu, scale_unsupported=1, unsupported_debayer=899)), engine),
        "A1 one frame of another engine in a Bilinear leg": (spec_for("bilinear"), run_log(bil, engine_trace(session_records(engine="0"), scale_unsupported=899, unsupported_debayer=1)), engine),
        "an AMaZE leg on the processed-8 route": (amaze, run_log(ok, engine_trace(session_records(prepared=0))), unreadable),
        "an AMaZE leg with one processed-8 frame": (amaze, run_log(ok, engine_trace(cpu, scale_unsupported=899)), unreadable),
        "a Bilinear leg on the processed-8 route": (spec_for("bilinear"), run_log(bil, engine_trace(session_records(engine="0", prepared=0))), None),
    }
    for name in HONOUR_NAMES:
        if name not in ("scale_unsupported", "unsupported_debayer"):
            out[f"A1 one frame counted as {name}"] = (amaze, run_log(ok, engine_trace(cpu, **{"scale_unsupported": 899, name: 1})), "PLAYBACK_DEBAYER_PROXY" if name == "admitted" else unreadable)
    return out


def oracle(rng: random.Random) -> tuple[dict, str, str | None]:
    """One generated leg and the answer its log must give, worked out from the facts it was built from (whole numbers), never by reading the log."""
    backend, want = rng.choice((("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")))
    cpu = backend == "cpu"
    n = rng.choice((1, 2, 900, 123456789))
    near = lambda v: v if rng.random() < 0.95 else rng.choice((0, 1, max(0, v - 1), v + 1, 999999999))
    want_mode = int(want == "amaze")
    mode = near(want_mode)
    texture_all = 0 if cpu else n
    f = {"cpu_frames": near(n - texture_all), "texture": near(texture_all), "preview": near(0), "readback": near(0), "cpu_reduced": near(0), "gpu_reduced": near(0), "reuse_reduced": near(0),
         "prep_reduced": near(0), "available": near(n), "bilinear": near(0 if want_mode else n), "prep_frames": near(n), "detail_frames": near(n)}
    prepared = near(rng.choice((0, n)) if cpu else 0)
    scale, drawn = near(1), near(0 if cpu else n)
    first = rng.randint(1, drawn) if drawn else 0
    splits = [p for p in (("window", first), ("viewport", drawn - first)) if p[1] > 0]
    arm = rng.choice(("HEAVY", "LIGHT")) if n < 3 else "LIGHT"
    scales = [near(1) for _ in range(n)] if (arm == "HEAVY") == (rng.random() < 0.93) and n < 3 else []
    records = session_records(backend, engine=str(mode), splits=tuple((p, str(c - 1)) for p, c in splits), n=n, prepared=prepared, **{k: str(v) for k, v in f.items()})
    build = []
    if rng.random() < 0.5:   # a build whose presenter record ends before its route fields
        records, build = {k: v.split(" amaze_route=")[0] for k, v in records.items()}, [meta(ENDS_BEFORE_ROUTE)]
    odd = rng.choice((None,) * 12 + ("factor", "session scale"))   # one more fact that names a reduced scale
    seen = near(n) if cpu and rng.random() < 0.5 else n   # the frames the debayered-16 route saw, and how many of them ran an engine that is neither 0 nor 1
    others = min(seen, rng.choice((1, n))) if cpu and rng.random() < 0.08 else 0
    if cpu:
        records = engine_trace(records, scale_unsupported=seen - others, unsupported_debayer=others)
    if odd == "factor":
        records["prep"] = put(records["prep"], playback_prep_reduced_factor=2)
    elif odd == "session scale":
        records["gpu_recon"] = put(records["gpu_recon"], session_scale=4)
    lines = run_log([policy(request=want, effective=want)], records, scale_active=str(scale), presented=str(n), frames=frame_records(scales)).splitlines()
    spec = spec_for(want, backend, telemetryArm=arm)
    whole_log = lambda: "\n".join([*build, *lines]) + "\n"
    swapped, answer = False, lambda reason: (spec, whole_log(), reason and "PLAYBACK_DEBAYER_" + reason)
    if rng.random() < 0.3:
        at = rng.randrange(len(lines))
        hit = lines[at]
        if rng.random() < 0.25:
            pair = rng.sample([i for i, l in enumerate(lines) if not l.startswith("playback_smoke.frame ")], 2)
            lines[pair[0]], lines[pair[1]] = lines[pair[1]], lines[pair[0]]
            swapped = True
        else:
            kind = "gone" if rng.random() < 0.3 else rng.choice(sorted(DAMAGE))
            lines[at:at + 1] = DAMAGE[kind](hit)
            if "playback_policy" in hit:
                return answer("POLICY_LINE_" + ("MISSING" if kind == "gone" else "UNREADABLE"))
            if "texture_present_split" not in hit or kind != "gone":
                return answer("EVIDENCE_UNREADABLE")
            splits = [s for s in splits if f"path={s[0]} " in "\n".join(lines)]
    if f["prep_frames"] != n or f["detail_frames"] != n or len(scales) != (n if arm == "HEAVY" else 0):
        return answer("EVIDENCE_UNREADABLE")
    if swapped:
        return answer("EVIDENCE_OUT_OF_ORDER")
    if f["preview"] + f["readback"] or (f["cpu_frames"], f["texture"]) != (n - texture_all, texture_all) or prepared not in ((0, n) if cpu else (0,)) or (cpu and splits):
        return answer("ROUTE_MISMATCH")
    if f["cpu_reduced"] or f["gpu_reduced"] or f["reuse_reduced"]:
        return answer("REDUCED_RECON")
    if f["prep_reduced"] or scale != 1 or any(s != 1 for s in scales) or odd in ("factor", "session scale"):
        return answer("PROXY")
    if f["available"] > n or (cpu and f["available"] != n):
        return answer("EVIDENCE_UNREADABLE")
    if mode != want_mode or f["bilinear"] != (0 if want_mode else n) or others:
        return answer("ENGINE_MISMATCH")
    if cpu and want_mode and seen != n:
        return answer("EVIDENCE_UNREADABLE")
    if not cpu:
        if not splits:
            return answer("EVIDENCE_UNREADABLE")
        if sum(c for _, c in splits) != n:
            return answer("ENGINE_MISMATCH")
    return answer(None)


# ---- the app source, read for the record formats (never a list kept here) ----
RECORD_KEYS = {"policy": "policy", "measured_session": "measured_session", "frame": "frame", "summary": "summary", "gpu_summary": "route", "split": "split window", "cpu_recon": "cpu_recon",
               "gpu_recon": "gpu_recon", "prep": "prep", "reuse": "reuse", "detail": "engine"}   # the module's record kind -> the fixture's


def app_literal(source: str, start: str) -> str:
    """The C++ string literal, with the ones glued to it, that starts with `start`."""
    at = source.index(f'"{start}')
    parts = []
    while (m := re.compile(r'\s*"((?:[^"\\]|\\.)*)"').match(source, at)):
        parts.append(m.group(1).replace('\\"', '"'))
        at = m.end()
    return "".join(parts)


def app_fields() -> dict[str, list[tuple[str, str]]]:
    """record kind -> its ordered (field, value format) list, out of the app's own format strings."""
    main = (ROOT / "platform" / "qt" / "MainWindow.cpp").read_text(encoding="utf-8", errors="replace")
    header = (ROOT / "platform" / "qt" / "PlaybackTexturePresentSplit.h").read_text(encoding="utf-8")
    texts = {"policy": app_literal(main, "playback_debayer_forced=%1"), "measured_session": app_literal(main, "playback_smoke.measured_session id="),
             "frame": app_literal(main, "playback_smoke.frame session=") + app_literal(main, " processed8_measured=%1"), "summary": app_literal(main, "playback_smoke.summary session="),
             "gpu_summary": app_literal(main, "playback_smoke.gpu_summary session="), "cpu_recon": app_literal(main, "playback_smoke.cpu_dualiso_recon_scale_summary session="),
             "gpu_recon": app_literal(main, "playback_smoke.gpu_dualiso_recon_scale_summary session="),
             "prep": app_literal(main, "playback_smoke.prep_summary session=") + app_literal(main, " avg_playback_prep_handoff_ms=%1"),
             "reuse": app_literal(main, "playback_smoke.debayered16_recon_reuse_summary session="), "detail": app_literal(main, "playback_smoke.debayer_detail_summary session=")}
    out = {kind: re.findall(r'(?:^| )([A-Za-z0-9_]+)=("%\d+"|%\d+|\S+)', text) for kind, text in texts.items()}
    part = dict(re.findall(r'case Part::(\w+): return "(\w+)";', header))
    body = header[header.index("inline std::string formatLine("):]
    body = body[:body.index("return out;")]
    split = []
    for m in re.finditer(r'out \+= " (?P<text>\w+)=";|appendInt\( out, "(?P<int>\w+)"|" (?P<ms>\w+)=%\.3f"|appendMs\( out, "(?P<prefix>\w+)", (?:static_cast<Part>\( i \)|Part::(?P<part>\w+))', body):
        if m["prefix"]:
            split += [(f"{m['prefix']}{name}_ms", "%") for name in ([part[m["part"]]] if m["part"] else part.values())]
        else:
            split.append((m["text"] or m["int"] or m["ms"], "%"))
    out["split"] = split
    return out


def fields_of(line: str) -> list[str]:
    """A record's ` key=value` fields, in order."""
    return re.findall(r' [A-Za-z0-9_]+=(?:"[^"]*"|\S+)', line.replace("interaction_trace event=gui_smoke.playback_policy", "interaction_trace"))


@requires_windows_pwsh
class PlaybackDebayerRecordTests(unittest.TestCase):
    """r4: the strict record reader. Every row is made from the app's own field lists, so a new field is covered without a new test."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.app = app_fields()
        proc, cls.table = run_pwsh_json("& (Get-Module DualVenueRunner) { ConvertTo-Json -Compress -Depth 4 -InputObject @($script:DvDebayerRecords.Keys | ForEach-Object { $r = $script:DvDebayerRecords[$_]\n"
                                        "  [ordered]@{ kind = $_; marker = $r.marker; fields = $r.fields; later = @($r['later'] | Where-Object { $_ }) } }) }")
        assert cls.table is not None, proc.stdout + proc.stderr
        two = dict(n=2)
        cls.logs = {"cpu": (spec_for("amaze"), run_log([policy()], session_records(**two), presented="2").splitlines()),
                    "cuda": (spec_for("amaze", "cuda"), run_log([policy()], session_records("cuda", splits=(("window", "0"), ("viewport", "0")), **two), presented="2").splitlines()),
                    "heavy": (spec_for("amaze", telemetryArm="HEAVY"), run_log([policy()], session_records(**two), presented="2", frames=frame_records([1, 1])).splitlines())}

    def verdicts(self, rows: list[tuple[str, dict, list[str], bool]]) -> None:
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend ([string]$_.spec.backends[0])", [(spec, "\n".join(lines) + "\n") for _, spec, lines, _ in rows])
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(len(out), len(rows))
        for (label, _spec, _lines, honoured), v in zip(rows, out):
            with self.subTest(case=label):
                self.assertEqual(v["verdict"], "HONOURED" if honoured else "NOT_HONOURED", v)
                if not honoured:
                    self.assertTrue(v["reason"].startswith(v["reasonCode"] + ": "), v)

    def each_record(self) -> list[tuple[str, dict, list[str], int]]:
        """One line of every record kind, in a log that reads HONOURED: (kind, spec, log lines, the line's index)."""
        out = []
        for row in self.table:
            spec, lines = self.logs[{"split": "cuda", "frame": "heavy"}.get(row["kind"], "cpu")]
            out.append((row["kind"], spec, lines, next(i for i, l in enumerate(lines) if marker_of(l) == row["marker"])))
        return out

    def test_r4_every_record_kind_has_exactly_the_fields_the_app_prints_in_its_order(self) -> None:
        self.assertEqual({row["kind"] for row in self.table}, set(self.app))
        self.assertEqual({k: len(v) for k, v in self.app.items()}, {"policy": 13, "measured_session": 1, "frame": 54, "summary": 80, "gpu_summary": 6, "split": 70, "cpu_recon": 9, "gpu_recon": 9,
                                                                   "prep": 46, "reuse": 14, "detail": 12}, "the app source was read whole")
        for row in self.table:
            with self.subTest(kind=row["kind"]):
                shapes = [f.split(":", 1) for f in row["fields"].split(" ")]
                later = [f.split(":", 1)[0] for group in row["later"] for f in group.split(" ")]
                names = [name for name, _ in shapes] + (later if row["kind"] == "split" else [])
                self.assertEqual(names, [name for name, _ in self.app[row["kind"]]])
                if row["kind"] == "prep":
                    self.assertEqual(later, fields_names(LATER_PREP))
                for (name, shape), (_, written) in zip(shapes, self.app[row["kind"]]):
                    self.assertEqual(shape == "q", written.startswith('"'), name)
                    if not written.startswith(("%", '"')):
                        self.assertEqual(shape, written, name)

    def test_r4_the_fixture_logs_read_honoured_and_hold_every_field(self) -> None:
        self.verdicts([(name, spec, lines, True) for name, (spec, lines) in self.logs.items()])
        for kind, _spec, lines, at in self.each_record():
            self.assertEqual(fields_names(lines[at]), [name for name, _ in self.app[kind]], kind)

    def test_r4_a_record_without_any_one_field_refuses(self) -> None:
        rows = [(f"{kind} without{field}", spec, [*lines[:at], lines[at].replace(field, "", 1), *lines[at + 1:]], False)
                for kind, spec, lines, at in self.each_record() for field in fields_of(lines[at])]
        self.assertEqual(len(rows), sum(map(len, self.app.values())))
        self.verdicts(rows)

    def test_r4_a_record_with_any_one_field_twice_refuses(self) -> None:
        rows = [(f"{kind} with{field} twice, {where}", spec, [*lines[:at], new, *lines[at + 1:]], False) for kind, spec, lines, at in self.each_record() for field in fields_of(lines[at])
                for where, new in (("side by side", lines[at].replace(field, field * 2, 1)), ("at the end", lines[at] + field))]
        self.assertEqual(len(rows), 2 * sum(map(len, self.app.values())))
        self.verdicts(rows)

    def test_r4_a_record_with_two_fields_or_one_value_out_of_place_refuses(self) -> None:
        rows = []
        for kind, spec, lines, at in self.each_record():
            fields = fields_of(lines[at])
            for a, b in zip(fields, fields[1:]):
                rows.append((f"{kind}:{b} before{a}", spec, [*lines[:at], lines[at].replace(a + b, b + a, 1), *lines[at + 1:]], False))
            for field in fields:
                rows.append((f"{kind}:{field} unreadable", spec, [*lines[:at], lines[at].replace(field, field.split("=")[0] + "=?", 1), *lines[at + 1:]], False))
        self.verdicts(rows)

    def test_r4_two_records_in_each_others_place_refuse(self) -> None:
        rows = []
        for name, (spec, lines) in self.logs.items():
            for i in range(len(lines)):
                for j in range(i + 1, len(lines)):
                    new = list(lines)
                    new[i], new[j] = new[j], new[i]
                    # the app can log its first frame record just before it names the session
                    rows.append((f"{name}: {marker_of(lines[i])} <-> {marker_of(lines[j])}", spec, new, (marker_of(lines[i]), marker_of(lines[j]), j - i) == ("playback_smoke.measured_session", "playback_smoke.frame", 1)))
        self.assertEqual(sum(row[3] for row in rows), 1)
        self.verdicts(rows)


def fields_names(line: str) -> list[str]:
    return [f.strip().split("=", 1)[0] for f in fields_of(line)]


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
        table = {**r3_cases(), **{"second pass, " + name: row for name, row in r3b_cases().items()}, **{"r4, " + name: row for name, row in r4_cases().items()},
                 **{"r4 second pass, " + name: row for name, row in r4b_cases().items()}, **{"r5, " + name: row for name, row in r5_cases().items()},
                 **{"r6, " + name: row for name, row in r6_cases().items()}}
        for (name, (_spec, _log, reason)), v in zip(table.items(), self.answers([row[:2] for row in table.values()])):
            with self.subTest(case=name):
                self.assertEqual((v["verdict"], v["reasonCode"]), ("HONOURED", None) if reason is None else ("NOT_HONOURED", reason), v)

    def test_r6_the_app_names_another_engine_just_before_scale_1(self) -> None:
        """"scale_unsupported" says that a frame's engine was 0 or 1 only while the app decides the engine first: the names and their order, out of the app's own source."""
        source = (ROOT / "platform" / "qt" / "Debayered16ReconReusePolicy.h").read_text(encoding="utf-8")
        said = dict(re.findall(r'case Debayered16HonourScaleRefusal::(\w+): return "(\w+)";', source))
        body = source.split("inline Debayered16HonourScaleRefusal debayered16HonourScaleRefusal(", 1)[1].split("\n}", 1)[0]
        decided = [said[name] for name in re.findall(r"return Debayered16HonourScaleRefusal::(\w+);", body)]
        self.assertEqual(decided, [*HONOUR_NAMES[1:], "admitted"])
        self.assertIn("if( in.debayerType != 0 && in.debayerType != 1 ) return Debayered16HonourScaleRefusal::UnsupportedDebayer;", body)

    def test_r5_a_build_is_named_only_by_a_header_line_a_json_reader_accepts(self) -> None:
        """Differential: every cut of an older build's header line, in front of that build's records, against Python's JSON reader."""
        gpu = session_records("cuda")
        older = {k: v.split(" amaze_route=")[0] for k, v in gpu.items()}
        header = meta(ENDS_BEFORE_ROUTE)
        rows, want = [], []
        for n in range(header.index("run_metadata="), len(header) + 1):
            line = header[:n]
            try:
                named = json.loads(line.split("run_metadata=", 1)[1])["build_sha"] == ENDS_BEFORE_ROUTE
            except (ValueError, KeyError, IndexError):
                named = False
            rows.append((spec_for("amaze", "cuda"), run_log([line, policy()], older)))
            want.append("HONOURED" if named else "NOT_HONOURED")
        self.assertEqual(want.count("HONOURED"), 1, "only the whole line names its build")
        self.assertEqual([v["verdict"] for v in self.answers(rows)], want)

    def test_r5_a_wide_count_is_read_only_within_64_bits(self) -> None:
        """Differential: the app's quint64 fields against Python's exact integers, around the limit and at random."""
        rng = random.Random(1163)
        top = 2 ** 64 - 1
        values = [0, 1, top - 1, top, top + 1, 10 ** 19, 10 ** 20 - 1] + [rng.randrange(10 ** 19, 10 ** 20) for _ in range(40)] + [rng.randrange(0, 2 ** 64) for _ in range(20)]
        ok, cpu = [policy()], session_records()
        rows = []
        for value in values:
            rows.append((spec_for("amaze"), run_log(ok, {**cpu, "prep": put(cpu["prep"], handoff_owned_rgb16_bytes=value)})))
            rows.append((spec_for("amaze"), run_log(ok, {**cpu, "gpu_recon": put(cpu["gpu_recon"], retained_outstanding=value)})))
        want = [verdict for value in values for verdict in ["HONOURED" if value <= top else "NOT_HONOURED"] * 2]
        self.assertEqual([v["verdict"] for v in self.answers(rows)], want)

    def test_r3_every_kind_of_damage_to_every_required_record_refuses(self) -> None:
        rows: list[tuple[str, dict, str, bool]] = []
        heavy = (spec_for("amaze", telemetryArm="HEAVY"), run_log([policy()], session_records(n=2), frames=frame_records([1, 1]), presented="2"), None)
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
                                                                             "PROXY", "ENGINE_MISMATCH", "EVIDENCE_OUT_OF_ORDER"))}, "the generator must reach every answer")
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
                 "cpu reduced recon", "prep proxy", "the engine switched", "A1 one Bilinear frame in an AMaZE leg", "A2 one of 900 frames", "A3 an upper-case record",
                 "A1 a policy value that is no bit", "A3 cpu_route_frames above presented", "A3 a reduced factor of 2", "A4 a CUDA presenter record in a CPU run",
                 "A1 one frame of another engine in an AMaZE leg", "an AMaZE leg with one processed-8 frame")
FULL_SCALE = {"scale_request_last": 1, "scale_active_last": 1}
CPU_SUMMARY = {"gpuFramesTotal": 0, "cpuFrames": 900, "backend": "cpu"}
UNPACED_LINE = "playback_smoke.pace_unpaced session=3 active=1 drop_frame=0 run_nonce=n1"


def log_lines(log: str) -> list[str]:
    """A case's records without the session marker and summary the harness writes itself (WholeRecordLog puts them in the app's order)."""
    return [l for l in log.splitlines() if l and not l.startswith(("playback_smoke.measured_session", "playback_smoke.summary "))]


class WholeRecordLog:
    """The harness log as the app writes it: each playback_smoke.summary the harness abbreviates is a whole record with the harness's values, and the debayer records stand in the app's order."""

    ORDER = ("gui_smoke.playback_policy", "playback_smoke.measured_session", "playback_smoke.frame", "playback_smoke.summary", "playback_smoke.gpu_summary", "playback_smoke.texture_present_split",
             "playback_smoke.cpu_dualiso_recon_scale_summary", "playback_smoke.gpu_dualiso_recon_scale_summary", "playback_smoke.prep_summary", "playback_smoke.debayered16_recon_reuse_summary",
             "playback_smoke.debayer_detail_summary")

    def run_log_lines(self, lines: list[str]) -> list[str]:
        def whole(line: str) -> str:
            if not line.startswith("playback_smoke.summary "):
                return line
            return put(SUMMARY, **dict(re.findall(r" (\w+)=(\S+)", line)))

        def rank(line: str) -> int:
            if line.startswith("playback_smoke.summary session=1 "):
                return 0   # the harness's earlier play
            return next((i for i, marker in enumerate(self.ORDER) if marker + " " in line.lower()), 0)
        return sorted(map(whole, lines), key=rank)


@requires_windows_pwsh
class PlaybackDebayerRunnerTests(WholeRecordLog, EvidenceFactory, unittest.TestCase):
    """Invoke-VenueLeg end to end against a stub generator and a stub um-run (offline test mode: no venue is reached)."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(STUB_GENERATOR.replace("param(", "param($PlaybackDebayer,[switch]$Unpaced,$SwapInterval,", 1), encoding="utf-8")

    def leg(self, value: object, lines: list[str], backend: str = "cpu", extra: list[str] | None = None, swap: tuple[str, str] | None = None,
            **args: object) -> tuple[subprocess.CompletedProcess, dict | None, list[str]]:
        self.write_artifacts(extra_log_lines=lines, line=FULL_SCALE, summary=dict(CPU_SUMMARY) if backend == "cpu" else None)
        path = self.write_spec(scale=1, generator_args={**({} if value is None else {KEY: value, "telemetryArm": "LIGHT"}), **args})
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
        table = {**cases(), **r3_cases(), **r4_cases(), **r6_cases()}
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
class PlaybackDebayerReceiptTests(WholeRecordLog, EvidenceFactory, unittest.TestCase):
    """Test-DvReceiptValid re-derives the block from the hashed run log and the committed spec, so a receipt cannot claim a debayer its log does not show."""

    BLOCK = {"requested": "amaze", "forced": 1, "effective": "amaze", "engineMode": 1, "reducedFrames": 0, "verdict": "HONOURED", "reasonCode": None}

    def setUp(self) -> None:
        self.make_harness()

    def production(self, value: str | None, log: str, block: dict | None, swap: tuple[str, str] | None = None):
        path = self.write_spec(scale=1, generator_args=None if value is None else {KEY: value, "telemetryArm": "LIGHT"})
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

    def test_r4_a_committed_spec_with_the_key_inside_an_array_is_no_leg(self) -> None:
        """The pass on 52afea8f, A8: generatorArgs written as a list held the key where no reader looked, so the validator read a leg that names no debayer."""
        for wrap in ("[%s]", '[{"unpaced": true}, [%s]]'):
            with self.subTest(wrap=wrap):
                args = json.dumps({KEY: "amaze", "telemetryArm": "LIGHT"})
                repo, receipt = self.production("amaze", cases()["cpu amaze"][1], None, swap=(f'"generatorArgs": {args}', '"generatorArgs": ' + wrap % args))
                self.assertNotValid(receipt, repo, "LEG_SPEC_INVALID: the committed leg spec is one the runner refuses: generatorArgs must be a single JSON object", status="INVALID")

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
